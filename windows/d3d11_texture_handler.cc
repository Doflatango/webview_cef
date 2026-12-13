#include "d3d11_texture_handler.h"

#ifdef _WIN32

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>

namespace {

using Microsoft::WRL::ComPtr;

std::mutex g_shared_device_mutex;
std::shared_ptr<D3D11SharedDevice> g_shared_device;
std::atomic<uint64_t> g_device_generation{0};

void LogD3D11Error(const std::string& msg) {
    const std::string full = "[webview_cef][D3D11] " + msg + "\n";
    std::cerr << full;
    ::OutputDebugStringA(full.c_str());
}

class D3D11GpuTextureHandler final : public TextureHandler {
public:
    static std::shared_ptr<D3D11GpuTextureHandler> Create() {
        if (!D3D11SharedDevice::GetOrCreate()) {
            return nullptr;
        }

        auto handler = std::shared_ptr<D3D11GpuTextureHandler>(new D3D11GpuTextureHandler());
        for (int i = 0; i < kSlotCount; ++i) {
            handler->slots_[i].release_token = {handler.get(), i};
            handler->slots_[i].descriptor.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
            handler->slots_[i].descriptor.release_context = &handler->slots_[i].release_token;
            handler->slots_[i].descriptor.release_callback = &D3D11GpuTextureHandler::ReleaseSlotCallback;
        }

        std::weak_ptr<D3D11GpuTextureHandler> weak_self = handler;
        handler->texture_ = std::make_unique<flutter::TextureVariant>(
            flutter::GpuSurfaceTexture(
                kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle,
                [weak_self](size_t width, size_t height) -> const FlutterDesktopGpuSurfaceDescriptor* {
                    auto self = weak_self.lock();
                    if (!self) {
                        return nullptr;
                    }
                    return self->ObtainDescriptor(width, height);
                }));

        if (auto* registrar = TextureHandler::texture_registrar()) {
            handler->texture_id_ = registrar->RegisterTexture(handler->texture_.get());
        }
        return handler;
    }

    ~D3D11GpuTextureHandler() override {
        DisableBenchmark();
        std::lock_guard<std::mutex> lock(state_mutex_);
        disposed_ = true;
        displayed_index_ = -1;
        ready_queue_count_ = 0;
        texture_.reset();
    }

    int64_t texture_id() const override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return texture_id_;
    }

    TextureBackend backend() const override {
        return TextureBackend::kD3D11GpuSurface;
    }

    bool OnAcceleratedPaint(CefRenderHandler::PaintElementType type,
                            const CefRenderHandler::RectList& /*dirty_rects*/,
                            const CefAcceleratedPaintInfo& info) override {
        if (type != PET_VIEW) {
            return true;
        }
        if (!info.shared_texture_handle) {
            return false;
        }

        DXGI_FORMAT dxgi_format = DXGI_FORMAT_UNKNOWN;
        FlutterDesktopPixelFormat flutter_format = kFlutterDesktopPixelFormatNone;
        switch (info.format) {
            case CEF_COLOR_TYPE_BGRA_8888:
                dxgi_format = DXGI_FORMAT_B8G8R8A8_UNORM;
                flutter_format = kFlutterDesktopPixelFormatBGRA8888;
                break;
            case CEF_COLOR_TYPE_RGBA_8888:
                dxgi_format = DXGI_FORMAT_R8G8B8A8_UNORM;
                flutter_format = kFlutterDesktopPixelFormatRGBA8888;
                break;
            default:
                return false;
        }

        if (consecutive_failures_ >= kMaxConsecutiveFailures) {
            return false;
        }

        auto shared_device = D3D11SharedDevice::GetOrCreate();
        if (!shared_device) {
            RecordFailure("D3D11SharedDevice unavailable.");
            return false;
        }

        const bool bench = IsBenchmarkActive();
        std::chrono::steady_clock::time_point t0{};
        std::chrono::steady_clock::time_point t1{};
        if (bench) {
            t0 = std::chrono::steady_clock::now();
        }

        int write_index = -1;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (bench) {
                t1 = std::chrono::steady_clock::now();
            }
            if (disposed_ || texture_id_ < 0) {
                return true;
            }
            for (int i = 0; i < kSlotCount; ++i) {
                if (i != displayed_index_ &&
                    !IsSlotInQueueLocked(i) &&
                    slots_[i].flutter_in_use_count == 0) {
                    write_index = i;
                    break;
                }
            }
            if (write_index < 0 && ready_queue_count_ >= kMaxReadyQueue) {
                const int oldest = ready_queue_[0];
                if (oldest >= 0 &&
                    oldest != displayed_index_ &&
                    slots_[oldest].flutter_in_use_count == 0) {
                    ready_queue_[0] = ready_queue_[1];
                    ready_queue_count_ = kMaxReadyQueue - 1;
                    write_index = oldest;
                }
            }
        }

        if (write_index < 0) {
            // All non-ready slots are transiently held by Flutter; drop this frame safely.
            return true;
        }

        // Open CEF's NT shared texture handle (reopened every callback, never cached).
        ComPtr<ID3D11Texture2D> source;
        HRESULT hr = shared_device->device1()->OpenSharedResource1(
            info.shared_texture_handle, IID_PPV_ARGS(&source));
        if (FAILED(hr) || !source) {
            if (shared_device->IsDeviceRemoved()) {
                D3D11SharedDevice::Recreate();
            }
            RecordFailure("OpenSharedResource1 failed (hr=" + std::to_string(hr) + ").");
            return false;
        }

        D3D11_TEXTURE2D_DESC src_desc = {};
        source->GetDesc(&src_desc);

        const auto& coded = info.extra.coded_size;
        const CefRect visible = info.extra.visible_rect;
        if (coded.width <= 0 || coded.height <= 0 ||
            static_cast<UINT>(coded.width) > src_desc.Width ||
            static_cast<UINT>(coded.height) > src_desc.Height ||
            visible.IsEmpty() ||
            visible.x < 0 || visible.y < 0 ||
            visible.x + visible.width > coded.width ||
            visible.y + visible.height > coded.height ||
            src_desc.Format != dxgi_format ||
            src_desc.SampleDesc.Count != 1 ||
            src_desc.ArraySize != 1 ||
            src_desc.MipLevels != 1) {
            return false;
        }

        GpuSlot& slot = slots_[write_index];
        if (!EnsureSlotTexture(slot,
                               shared_device.get(),
                               static_cast<UINT>(visible.width),
                               static_cast<UINT>(visible.height),
                               dxgi_format,
                               flutter_format)) {
            if (shared_device->IsDeviceRemoved()) {
                D3D11SharedDevice::Recreate();
            }
            RecordFailure("Failed to create legacy DXGI shared target texture.");
            return false;
        }

        const D3D11_BOX box = {
            static_cast<UINT>(visible.x),
            static_cast<UINT>(visible.y),
            0,
            static_cast<UINT>(visible.x + visible.width),
            static_cast<UINT>(visible.y + visible.height),
            1
        };

        bool copy_ok = false;
        {
            std::lock_guard<std::mutex> ctx_lock(shared_device->context_mutex());
            shared_device->context()->CopySubresourceRegion(
                slot.texture.Get(), 0, 0, 0, 0,
                source.Get(), 0, &box);
            copy_ok = shared_device->WaitForCompletionLocked();
        }
        source.Reset();

        if (!copy_ok) {
            if (shared_device->IsDeviceRemoved()) {
                D3D11SharedDevice::Recreate();
            }
            RecordFailure("D3D11 CopySubresourceRegion / event query failed.");
            return false;
        }

        consecutive_failures_ = 0;
        slot.valid = true;

        int64_t tid = -1;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!disposed_ && texture_id_ >= 0) {
                if (ready_queue_count_ >= kMaxReadyQueue) {
                    // Keep presentation latency bounded by dropping the oldest queued frame.
                    ready_queue_[0] = ready_queue_[1];
                    ready_queue_count_ = kMaxReadyQueue - 1;
                }
                ready_queue_[ready_queue_count_++] = write_index;
                tid = texture_id_;
            }
        }

        if (bench) {
            RecordPaintBenchmark(visible.width, visible.height, t0, t1, std::chrono::steady_clock::now());
        }

        if (tid >= 0) {
            if (auto* registrar = TextureHandler::texture_registrar()) {
                registrar->MarkTextureFrameAvailable(tid);
            }
        }
        return true;
    }

    void Dispose() override {
        DisableBenchmark();
        int64_t id_to_unregister = -1;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (disposed_) {
                return;
            }
            disposed_ = true;
            id_to_unregister = texture_id_;
            texture_id_ = -1;
        }

        if (id_to_unregister >= 0) {
            if (auto* registrar = TextureHandler::texture_registrar()) {
                auto self = shared_from_this();
                registrar->UnregisterTexture(
                    id_to_unregister,
                    [self]() mutable {
                        self.reset();
                    });
            }
        }
    }

private:
    static constexpr int kSlotCount = 4;
    static constexpr int kMaxReadyQueue = 2;
    static constexpr int kMaxConsecutiveFailures = 3;

    struct SlotReleaseToken {
        D3D11GpuTextureHandler* owner = nullptr;
        int slot_index = -1;
    };

    struct GpuSlot {
        ComPtr<ID3D11Texture2D> texture;
        HANDLE shared_handle = nullptr;
        UINT width = 0;
        UINT height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint64_t device_generation = 0;
        bool valid = false;
        int flutter_in_use_count = 0;
        std::chrono::steady_clock::time_point consume_start{};
        bool has_consume_start = false;
        FlutterDesktopGpuSurfaceDescriptor descriptor{};
        SlotReleaseToken release_token{};
    };

    D3D11GpuTextureHandler() = default;

    void RecordFailure(const std::string& reason) {
        consecutive_failures_++;
        if (consecutive_failures_ <= kMaxConsecutiveFailures) {
            LogD3D11Error(reason + " (failure " +
                          std::to_string(consecutive_failures_) + "/" +
                          std::to_string(kMaxConsecutiveFailures) + ")");
        }
    }

    bool EnsureSlotTexture(GpuSlot& slot,
                           D3D11SharedDevice* shared_device,
                           UINT width,
                           UINT height,
                           DXGI_FORMAT dxgi_format,
                           FlutterDesktopPixelFormat flutter_format) {
        if (slot.texture &&
            slot.shared_handle &&
            slot.width == width &&
            slot.height == height &&
            slot.format == dxgi_format &&
            slot.device_generation == shared_device->generation()) {
            return true;
        }

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = dxgi_format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        // Flutter ANGLE expects a Legacy DXGI shared handle (NOT NTHANDLE / KEYEDMUTEX).
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

        ComPtr<ID3D11Texture2D> new_texture;
        HRESULT hr = shared_device->device()->CreateTexture2D(&desc, nullptr, &new_texture);
        if (FAILED(hr) || !new_texture) {
            return false;
        }

        ComPtr<IDXGIResource> dxgi_resource;
        hr = new_texture.As(&dxgi_resource);
        if (FAILED(hr) || !dxgi_resource) {
            return false;
        }

        HANDLE new_handle = nullptr;
        hr = dxgi_resource->GetSharedHandle(&new_handle);
        if (FAILED(hr) || !new_handle) {
            return false;
        }

        slot.texture = std::move(new_texture);
        slot.shared_handle = new_handle;
        slot.width = width;
        slot.height = height;
        slot.format = dxgi_format;
        slot.device_generation = shared_device->generation();

        auto& d = slot.descriptor;
        d.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
        d.handle = slot.shared_handle;
        d.width = static_cast<size_t>(width);
        d.height = static_cast<size_t>(height);
        d.visible_width = static_cast<size_t>(width);
        d.visible_height = static_cast<size_t>(height);
        d.format = flutter_format;
        return true;
    }

    bool IsSlotInQueueLocked(int idx) const {
        for (int i = 0; i < ready_queue_count_; ++i) {
            if (ready_queue_[i] == idx) {
                return true;
            }
        }
        return false;
    }

    const FlutterDesktopGpuSurfaceDescriptor* ObtainDescriptor(size_t /*width*/, size_t /*height*/) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (disposed_) {
            return nullptr;
        }
        if (ready_queue_count_ > 0) {
            displayed_index_ = ready_queue_[0];
            if (ready_queue_count_ == 2) {
                ready_queue_[0] = ready_queue_[1];
                ready_queue_count_ = 1;
            } else {
                ready_queue_count_ = 0;
            }
        }
        if (displayed_index_ < 0 || !slots_[displayed_index_].valid) {
            return nullptr;
        }
        GpuSlot& slot = slots_[displayed_index_];
        slot.flutter_in_use_count++;
        if (IsBenchmarkActive()) {
            slot.consume_start = std::chrono::steady_clock::now();
            slot.has_consume_start = true;
        } else {
            slot.has_consume_start = false;
        }
        return &slot.descriptor;
    }

    static void ReleaseSlotCallback(void* opaque) {
        auto* token = static_cast<SlotReleaseToken*>(opaque);
        if (!token || !token->owner) {
            return;
        }
        auto* owner = token->owner;
        const int idx = token->slot_index;

        bool record = false;
        std::chrono::steady_clock::time_point start{};
        int64_t tid_to_resignal = -1;
        {
            std::lock_guard<std::mutex> lock(owner->state_mutex_);
            if (idx >= 0 && idx < kSlotCount) {
                GpuSlot& slot = owner->slots_[idx];
                if (slot.flutter_in_use_count > 0) {
                    slot.flutter_in_use_count--;
                }
                record = slot.has_consume_start;
                start = slot.consume_start;
                slot.has_consume_start = false;
            }
            if (!owner->disposed_ && owner->ready_queue_count_ > 0 && owner->texture_id_ >= 0) {
                tid_to_resignal = owner->texture_id_;
            }
        }

        if (tid_to_resignal >= 0) {
            if (auto* registrar = TextureHandler::texture_registrar()) {
                registrar->MarkTextureFrameAvailable(tid_to_resignal);
            }
        }

        if (record && owner->IsBenchmarkActive()) {
            owner->RecordConsumeBenchmark(start, std::chrono::steady_clock::now());
        }
    }

    mutable std::mutex state_mutex_;
    GpuSlot slots_[kSlotCount];
    int displayed_index_ = -1;
    int ready_queue_[kMaxReadyQueue] = {-1, -1};
    int ready_queue_count_ = 0;
    bool disposed_ = false;
    int64_t texture_id_ = -1;
    int consecutive_failures_ = 0;
    std::unique_ptr<flutter::TextureVariant> texture_;
};

}  // namespace

// static
bool D3D11SharedDevice::IsAvailable() {
    return GetOrCreate() != nullptr;
}

// static
std::shared_ptr<D3D11SharedDevice> D3D11SharedDevice::GetOrCreate() {
    std::lock_guard<std::mutex> lock(g_shared_device_mutex);
    if (g_shared_device && !g_shared_device->IsDeviceRemoved()) {
        return g_shared_device;
    }
    auto dev = std::shared_ptr<D3D11SharedDevice>(
        new D3D11SharedDevice(++g_device_generation));
    if (!dev->Initialize()) {
        g_shared_device.reset();
        return nullptr;
    }
    g_shared_device = std::move(dev);
    return g_shared_device;
}

// static
std::shared_ptr<D3D11SharedDevice> D3D11SharedDevice::Recreate() {
    std::lock_guard<std::mutex> lock(g_shared_device_mutex);
    auto dev = std::shared_ptr<D3D11SharedDevice>(
        new D3D11SharedDevice(++g_device_generation));
    if (!dev->Initialize()) {
        g_shared_device.reset();
        return nullptr;
    }
    g_shared_device = std::move(dev);
    return g_shared_device;
}

bool D3D11SharedDevice::Initialize() {
    constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    HRESULT hr = ::D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        kFeatureLevels,
        ARRAYSIZE(kFeatureLevels),
        D3D11_SDK_VERSION,
        &device_,
        nullptr,
        &context_);
    if (FAILED(hr) || !device_ || !context_) {
        LogD3D11Error("D3D11CreateDevice failed (hr=" + std::to_string(hr) + ").");
        return false;
    }

    hr = device_.As(&device1_);
    if (FAILED(hr) || !device1_) {
        LogD3D11Error("QueryInterface ID3D11Device1 failed (hr=" + std::to_string(hr) + ").");
        return false;
    }

    D3D11_QUERY_DESC query_desc = {};
    query_desc.Query = D3D11_QUERY_EVENT;
    hr = device_->CreateQuery(&query_desc, &completion_query_);
    if (FAILED(hr) || !completion_query_) {
        LogD3D11Error("CreateQuery(D3D11_QUERY_EVENT) failed (hr=" + std::to_string(hr) + ").");
        return false;
    }

    // Probe 1x1 legacy DXGI shared BGRA8 texture capability.
    D3D11_TEXTURE2D_DESC probe_desc = {};
    probe_desc.Width = 1;
    probe_desc.Height = 1;
    probe_desc.MipLevels = 1;
    probe_desc.ArraySize = 1;
    probe_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    probe_desc.SampleDesc.Count = 1;
    probe_desc.Usage = D3D11_USAGE_DEFAULT;
    probe_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    probe_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    ComPtr<ID3D11Texture2D> probe_tex;
    hr = device_->CreateTexture2D(&probe_desc, nullptr, &probe_tex);
    if (FAILED(hr) || !probe_tex) {
        LogD3D11Error("1x1 shared texture probe failed (hr=" + std::to_string(hr) + ").");
        return false;
    }

    ComPtr<IDXGIResource> dxgi_res;
    hr = probe_tex.As(&dxgi_res);
    HANDLE probe_handle = nullptr;
    if (FAILED(hr) || !dxgi_res || FAILED(dxgi_res->GetSharedHandle(&probe_handle)) || !probe_handle) {
        LogD3D11Error("IDXGIResource::GetSharedHandle probe failed.");
        return false;
    }

    return true;
}

bool D3D11SharedDevice::IsDeviceRemoved() const {
    return !device_ || FAILED(device_->GetDeviceRemovedReason());
}

bool D3D11SharedDevice::WaitForCompletionLocked() {
    if (!completion_query_ || !context_ || !device_) {
        return false;
    }
    context_->End(completion_query_.Get());
    context_->Flush();
    HRESULT hr = S_FALSE;
    while ((hr = context_->GetData(completion_query_.Get(), nullptr, 0,
                                   D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
        if (FAILED(device_->GetDeviceRemovedReason())) {
            return false;
        }
        ::SwitchToThread();
    }
    return hr == S_OK;
}

std::shared_ptr<TextureHandler> CreateD3D11GpuTextureHandler() {
    return D3D11GpuTextureHandler::Create();
}

#endif  // _WIN32
