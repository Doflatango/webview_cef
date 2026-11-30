#ifndef WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
#define WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
#pragma once

#include <flutter/plugin_registrar_windows.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

class TextureHandler : public std::enable_shared_from_this<TextureHandler> {
private:
    int64_t texture_id_ = -1;
    std::unique_ptr<FlutterDesktopPixelBuffer> pixel_buffer_;
    std::vector<uint8_t> backing_pixel_buffer_;
    std::mutex buffer_mutex_;
    bool disposed_ = false;
    std::unique_ptr<flutter::TextureVariant> m_texture_;

    static flutter::TextureRegistrar* texture_registrar_;
    static void SwapBufferFromBgraToRgba(void* _dest, const void* _src, int width, int height);

    TextureHandler();

public:
    static std::shared_ptr<TextureHandler> Create();
    ~TextureHandler();

    int64_t texture_id() const { return texture_id_; }

    void onPaintCallback(const void* buffer, int32_t width, int32_t height);
    void Dispose();

    static void InitTextureRegistrar(flutter::TextureRegistrar* registrar);
};

#endif  // WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
