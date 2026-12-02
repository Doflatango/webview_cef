#include "texture_handler.h"

#ifdef _WIN32
#include "../windows/d3d11_texture_handler.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#include <tmmintrin.h>
#elif defined(__SSSE3__)
#include <tmmintrin.h>
#endif

namespace {

double ElapsedMs(std::chrono::steady_clock::time_point start,
                 std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

void ConvertBgraToRgbaRowScalar(uint8_t* dst, const uint8_t* src, size_t pixel_count) {
    auto* dst32 = reinterpret_cast<uint32_t*>(dst);
    const auto* src32 = reinterpret_cast<const uint32_t*>(src);
    for (size_t i = 0; i < pixel_count; ++i) {
        const uint32_t bgra = src32[i];
        // BGRA in little-endian = 0xAARRGGBB -> RGBA = 0xAABBGGRR.
        dst32[i] = ((bgra & 0x00ff0000u) >> 16)
                 | (bgra & 0xff00ff00u)
                 | ((bgra & 0x000000ffu) << 16);
    }
}

#if (defined(_MSC_VER) && defined(_M_X64)) || defined(__SSSE3__)
bool DetectSsse3() {
#if defined(_MSC_VER) && defined(_M_X64)
    int cpu_info[4] = {0, 0, 0, 0};
    __cpuid(cpu_info, 1);
    return (cpu_info[2] & (1 << 9)) != 0;
#else
    return true;
#endif
}

void ConvertBgraToRgbaRowSsse3(uint8_t* dst, const uint8_t* src, size_t pixel_count) {
    const __m128i mask = _mm_setr_epi8(
        2, 1, 0, 3,   6, 5, 4, 7,
        10, 9, 8, 11, 14, 13, 12, 15);
    size_t i = 0;
    for (; i + 16 <= pixel_count; i += 16) {
        const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 4));
        const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (i + 4) * 4));
        const __m128i p2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (i + 8) * 4));
        const __m128i p3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (i + 12) * 4));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 4), _mm_shuffle_epi8(p0, mask));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (i + 4) * 4), _mm_shuffle_epi8(p1, mask));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (i + 8) * 4), _mm_shuffle_epi8(p2, mask));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (i + 12) * 4), _mm_shuffle_epi8(p3, mask));
    }
    for (; i + 4 <= pixel_count; i += 4) {
        const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 4));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 4), _mm_shuffle_epi8(p, mask));
    }
    if (i < pixel_count) {
        ConvertBgraToRgbaRowScalar(dst + i * 4, src + i * 4, pixel_count - i);
    }
}
#endif

void ConvertBgraToRgbaRow(uint8_t* dst, const uint8_t* src, size_t pixel_count) {
#if (defined(_MSC_VER) && defined(_M_X64)) || defined(__SSSE3__)
    static const bool kHasSsse3 = DetectSsse3();
    if (kHasSsse3) {
        ConvertBgraToRgbaRowSsse3(dst, src, pixel_count);
        return;
    }
#endif
    ConvertBgraToRgbaRowScalar(dst, src, pixel_count);
}

class PixelBufferTextureHandler final : public TextureHandler {
public:
    static std::shared_ptr<PixelBufferTextureHandler> Create() {
        auto handler = std::shared_ptr<PixelBufferTextureHandler>(new PixelBufferTextureHandler());
        handler->flutter_buffer_.release_context = handler.get();
        handler->flutter_buffer_.release_callback = &PixelBufferTextureHandler::ReleasePixelBufferCallback;

        std::weak_ptr<PixelBufferTextureHandler> weak_self = handler;
        handler->texture_ = std::make_unique<flutter::TextureVariant>(
            flutter::PixelBufferTexture([weak_self](size_t width, size_t height) -> const FlutterDesktopPixelBuffer* {
                auto self = weak_self.lock();
                if (!self) {
                    return nullptr;
                }
                return self->CopyPixelBuffer(width, height);
            })
        );

        if (auto* registrar = TextureHandler::texture_registrar()) {
            handler->texture_id_ = registrar->RegisterTexture(handler->texture_.get());
        }
        return handler;
    }

    ~PixelBufferTextureHandler() override {
        DisableBenchmark();
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        disposed_ = true;
        valid_ = false;
        pixels_.clear();
        texture_.reset();
    }

    int64_t texture_id() const override {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        return texture_id_;
    }

    TextureBackend backend() const override {
        return TextureBackend::kCpuPixelBuffer;
    }

    void OnPaint(CefRenderHandler::PaintElementType type,
                 const CefRenderHandler::RectList& dirty_rects,
                 const void* buffer,
                 int32_t width,
                 int32_t height) override {
        if (type != PET_VIEW || !buffer || width <= 0 || height <= 0) {
            return;
        }

        const bool bench = IsBenchmarkActive();
        std::chrono::steady_clock::time_point t0{};
        std::chrono::steady_clock::time_point t1{};
        std::chrono::steady_clock::time_point t2{};
        if (bench) {
            t0 = std::chrono::steady_clock::now();
        }

        int64_t tid = -1;
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            if (bench) {
                t1 = std::chrono::steady_clock::now();
            }
            if (disposed_ || texture_id_ < 0) {
                return;
            }

            const size_t required_size = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
            bool full_copy = !valid_ ||
                             width_ != width ||
                             height_ != height ||
                             pixels_.size() != required_size ||
                             dirty_rects.empty();
            if (pixels_.size() != required_size) {
                pixels_.resize(required_size);
                full_copy = true;
            }
            width_ = width;
            height_ = height;

            std::vector<CefRect> clipped_rects;
            if (!full_copy) {
                clipped_rects.reserve(dirty_rects.size());
                int64_t dirty_area = 0;
                for (const auto& r : dirty_rects) {
                    const int x0 = std::max(0, r.x);
                    const int y0 = std::max(0, r.y);
                    const int x1 = std::min(width, r.x + r.width);
                    const int y1 = std::min(height, r.y + r.height);
                    if (x1 > x0 && y1 > y0) {
                        const int rw = x1 - x0;
                        const int rh = y1 - y0;
                        clipped_rects.emplace_back(x0, y0, rw, rh);
                        dirty_area += static_cast<int64_t>(rw) * static_cast<int64_t>(rh);
                    }
                }

                const int64_t total_area = static_cast<int64_t>(width) * static_cast<int64_t>(height);
                if (clipped_rects.size() > kMaxDirtyRects || dirty_area > total_area / 2) {
                    full_copy = true;
                }
            }

            const auto* src_bytes = static_cast<const uint8_t*>(buffer);
            uint8_t* dst_bytes = pixels_.data();
            if (full_copy) {
                ConvertBgraToRgbaRow(dst_bytes, src_bytes, static_cast<size_t>(width) * static_cast<size_t>(height));
            } else if (!clipped_rects.empty()) {
                const size_t stride = static_cast<size_t>(width) * 4;
                for (const auto& r : clipped_rects) {
                    const size_t x_offset = static_cast<size_t>(r.x) * 4;
                    const size_t row_pixels = static_cast<size_t>(r.width);
                    for (int y = r.y; y < r.y + r.height; ++y) {
                        const size_t offset = static_cast<size_t>(y) * stride + x_offset;
                        ConvertBgraToRgbaRow(dst_bytes + offset, src_bytes + offset, row_pixels);
                    }
                }
            }

            flutter_buffer_.buffer = pixels_.data();
            flutter_buffer_.width = static_cast<size_t>(width);
            flutter_buffer_.height = static_cast<size_t>(height);
            valid_ = true;
            tid = texture_id_;
            if (bench) {
                t2 = std::chrono::steady_clock::now();
            }
        }

        if (bench) {
            RecordPaintBenchmark(width, height, t0, t1, t2);
        }

        // Notify Flutter outside of buffer_mutex_.
        if (tid >= 0) {
            if (auto* registrar = TextureHandler::texture_registrar()) {
                registrar->MarkTextureFrameAvailable(tid);
            }
        }
    }

    void Dispose() override {
        DisableBenchmark();
        int64_t id_to_unregister = -1;
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            if (disposed_) {
                return;
            }
            disposed_ = true;
            id_to_unregister = texture_id_;
            texture_id_ = -1;
        }

        if (id_to_unregister >= 0) {
            if (auto* registrar = TextureHandler::texture_registrar()) {
                // Keep this handler alive until Flutter finishes unregistering
                // the texture on the raster thread so CopyPixelBuffer /
                // ReleasePixelBufferCallback can never access freed memory.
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
    static constexpr size_t kMaxDirtyRects = 16;

    PixelBufferTextureHandler() = default;

    const FlutterDesktopPixelBuffer* CopyPixelBuffer(size_t /*width*/, size_t /*height*/) {
        buffer_mutex_.lock();
        if (disposed_ || !valid_ || pixels_.empty()) {
            buffer_mutex_.unlock();
            return nullptr;
        }
        if (IsBenchmarkActive()) {
            consume_start_ = std::chrono::steady_clock::now();
            has_consume_start_ = true;
        } else {
            has_consume_start_ = false;
        }
        // Unlocked in ReleasePixelBufferCallback after upload.
        return &flutter_buffer_;
    }

    static void ReleasePixelBufferCallback(void* opaque) {
        auto* owner = static_cast<PixelBufferTextureHandler*>(opaque);
        if (!owner) {
            return;
        }

        const bool record = owner->has_consume_start_;
        const auto start = owner->consume_start_;
        owner->has_consume_start_ = false;

        // Unlock buffer_mutex_ immediately before taking benchmark_mutex_.
        owner->buffer_mutex_.unlock();

        if (record && owner->IsBenchmarkActive()) {
            owner->RecordConsumeBenchmark(start, std::chrono::steady_clock::now());
        }
    }

    mutable std::mutex buffer_mutex_;
    std::vector<uint8_t> pixels_;
    int32_t width_ = 0;
    int32_t height_ = 0;
    bool valid_ = false;
    bool disposed_ = false;
    int64_t texture_id_ = -1;
    std::chrono::steady_clock::time_point consume_start_{};
    bool has_consume_start_ = false;
    FlutterDesktopPixelBuffer flutter_buffer_{};
    std::unique_ptr<flutter::TextureVariant> texture_;
};

}  // namespace

flutter::TextureRegistrar* TextureHandler::texture_registrar_ = nullptr;

void TextureHandler::InitTextureRegistrar(flutter::TextureRegistrar* registrar) {
    TextureHandler::texture_registrar_ = registrar;
}

flutter::TextureRegistrar* TextureHandler::texture_registrar() {
    return TextureHandler::texture_registrar_;
}

std::shared_ptr<TextureHandler> TextureHandler::Create(bool prefer_gpu) {
#ifdef _WIN32
    if (prefer_gpu) {
        if (auto gpu_handler = CreateD3D11GpuTextureHandler()) {
            return gpu_handler;
        }
    }
#else
    (void)prefer_gpu;
#endif
    return PixelBufferTextureHandler::Create();
}

RenderBenchmarkMetrics::SecondBucket& TextureHandler::GetOrCreateBucketLocked(int32_t sec_index) {
    if (sec_index < 0) {
        sec_index = 0;
    }
    // Cap buckets to prevent unbounded memory if benchmark is left running for hours.
    constexpr int32_t kMaxBuckets = 600;
    if (sec_index >= kMaxBuckets) {
        sec_index = kMaxBuckets - 1;
    }
    while (static_cast<int32_t>(benchmark_buckets_.size()) <= sec_index) {
        RenderBenchmarkMetrics::SecondBucket b;
        b.second_index = static_cast<int32_t>(benchmark_buckets_.size());
        benchmark_buckets_.push_back(b);
    }
    return benchmark_buckets_[static_cast<size_t>(sec_index)];
}

void TextureHandler::StartBenchmark() {
    std::lock_guard<std::mutex> lock(benchmark_mutex_);
    benchmark_start_ = std::chrono::steady_clock::now();
    benchmark_width_ = 0;
    benchmark_height_ = 0;
    benchmark_paint_count_ = 0;
    benchmark_consume_count_ = 0;
    benchmark_lock_wait_ms_.clear();
    benchmark_paint_copy_ms_.clear();
    benchmark_paint_total_ms_.clear();
    benchmark_upload_hold_ms_.clear();
    benchmark_buckets_.clear();

    benchmark_lock_wait_ms_.reserve(2048);
    benchmark_paint_copy_ms_.reserve(2048);
    benchmark_paint_total_ms_.reserve(2048);
    benchmark_upload_hold_ms_.reserve(2048);
    benchmark_buckets_.reserve(16);

    benchmark_active_.store(true, std::memory_order_release);
}

RenderBenchmarkMetrics TextureHandler::StopBenchmark() {
    const auto end = std::chrono::steady_clock::now();
    benchmark_active_.store(false, std::memory_order_release);

    RenderBenchmarkMetrics out;
    std::lock_guard<std::mutex> lock(benchmark_mutex_);
    out.backend = (backend() == TextureBackend::kD3D11GpuSurface)
                      ? "d3d11_gpu_surface"
                      : "cpu_pixel_buffer";
    out.duration_ms = std::max(0.0, ElapsedMs(benchmark_start_, end));
    out.width = benchmark_width_;
    out.height = benchmark_height_;
    out.paint_count = benchmark_paint_count_;
    out.consume_count = benchmark_consume_count_;
    out.dropped_frames = std::max<int64_t>(0, benchmark_paint_count_ - benchmark_consume_count_);
    if (out.duration_ms > 0.0) {
        const double duration_sec = out.duration_ms / 1000.0;
        out.paint_fps = static_cast<double>(out.paint_count) / duration_sec;
        out.consume_fps = static_cast<double>(out.consume_count) / duration_sec;
    }
    out.lock_wait_ms = std::move(benchmark_lock_wait_ms_);
    out.paint_copy_ms = std::move(benchmark_paint_copy_ms_);
    out.paint_total_ms = std::move(benchmark_paint_total_ms_);
    out.upload_hold_ms = std::move(benchmark_upload_hold_ms_);
    out.per_second = std::move(benchmark_buckets_);
    return out;
}

void TextureHandler::RecordPaintBenchmark(int32_t width,
                                          int32_t height,
                                          std::chrono::steady_clock::time_point t0,
                                          std::chrono::steady_clock::time_point t1,
                                          std::chrono::steady_clock::time_point t2) {
    const double lock_wait_ms = ElapsedMs(t0, t1);
    const double copy_ms = ElapsedMs(t1, t2);
    const double total_ms = ElapsedMs(t0, t2);

    std::lock_guard<std::mutex> bench_lock(benchmark_mutex_);
    if (!benchmark_active_.load(std::memory_order_relaxed)) {
        return;
    }
    benchmark_width_ = width;
    benchmark_height_ = height;
    benchmark_paint_count_++;
    benchmark_lock_wait_ms_.push_back(lock_wait_ms);
    benchmark_paint_copy_ms_.push_back(copy_ms);
    benchmark_paint_total_ms_.push_back(total_ms);

    int32_t sec = static_cast<int32_t>(std::floor(ElapsedMs(benchmark_start_, t2) / 1000.0));
    if (sec < 0) sec = 0;
    auto& bucket = GetOrCreateBucketLocked(sec);
    bucket.paint_count++;
    bucket.lock_wait_sum_ms += lock_wait_ms;
    bucket.paint_copy_sum_ms += copy_ms;
    bucket.paint_total_sum_ms += total_ms;
}

void TextureHandler::RecordConsumeBenchmark(std::chrono::steady_clock::time_point start,
                                            std::chrono::steady_clock::time_point end) {
    const double hold_ms = ElapsedMs(start, end);

    std::lock_guard<std::mutex> bench_lock(benchmark_mutex_);
    if (!benchmark_active_.load(std::memory_order_relaxed)) {
        return;
    }
    benchmark_consume_count_++;
    benchmark_upload_hold_ms_.push_back(hold_ms);

    int32_t sec = static_cast<int32_t>(std::floor(ElapsedMs(benchmark_start_, end) / 1000.0));
    if (sec < 0) sec = 0;
    auto& bucket = GetOrCreateBucketLocked(sec);
    bucket.consume_count++;
    bucket.upload_hold_sum_ms += hold_ms;
    bucket.upload_hold_count++;
}
