#ifndef WEBVIEW_CEF_WINDOWS_D3D11_TEXTURE_HANDLER_H_
#define WEBVIEW_CEF_WINDOWS_D3D11_TEXTURE_HANDLER_H_
#pragma once

#ifdef _WIN32

#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <mutex>

#include "texture_handler.h"

class D3D11SharedDevice {
public:
    // Probes and initializes the global D3D11 device (including ID3D11Device1
    // and legacy DXGI shared handle support). Returns true if hardware D3D11
    // shared texture path is supported on this machine.
    static bool IsAvailable();

    // Returns the global shared D3D11 device, creating it on first use.
    static std::shared_ptr<D3D11SharedDevice> GetOrCreate();

    // Recreates the global shared D3D11 device after DXGI_ERROR_DEVICE_REMOVED.
    static std::shared_ptr<D3D11SharedDevice> Recreate();

    ~D3D11SharedDevice() = default;

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11Device1* device1() const { return device1_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    std::mutex& context_mutex() { return context_mutex_; }
    uint64_t generation() const { return generation_; }

    bool IsDeviceRemoved() const;

    // Must be called while holding context_mutex_.
    // Uses D3D11_QUERY_EVENT to guarantee all GPU reads from CEF's shared
    // source texture have completed before OnAcceleratedPaint returns.
    bool WaitForCompletionLocked();

private:
    explicit D3D11SharedDevice(uint64_t generation) : generation_(generation) {}
    bool Initialize();

    uint64_t generation_ = 0;
    std::mutex context_mutex_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11Query> completion_query_;
};

// Creates a D3D11GpuTextureHandler backed by flutter::GpuSurfaceTexture
// (kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle), or nullptr if unavailable.
std::shared_ptr<TextureHandler> CreateD3D11GpuTextureHandler();

#endif  // _WIN32

#endif  // WEBVIEW_CEF_WINDOWS_D3D11_TEXTURE_HANDLER_H_
