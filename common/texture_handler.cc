#include "texture_handler.h"

#include <algorithm>

// static
std::shared_ptr<TextureHandler> TextureHandler::Create() {
    auto handler = std::shared_ptr<TextureHandler>(new TextureHandler());
    std::weak_ptr<TextureHandler> weak_self = handler;

    handler->m_texture_ = std::make_unique<flutter::TextureVariant>(
        flutter::PixelBufferTexture([weak_self](size_t width, size_t height) -> const FlutterDesktopPixelBuffer* {
            auto self = weak_self.lock();
            if (!self) {
                return nullptr;
            }
            self->buffer_mutex_.lock();
            if (self->disposed_ || !self->pixel_buffer_ || self->backing_pixel_buffer_.empty()) {
                self->buffer_mutex_.unlock();
                return nullptr;
            }
            // Unlocked in FlutterDesktopPixelBuffer::release_callback after upload.
            return self->pixel_buffer_.get();
        })
    );
    if (TextureHandler::texture_registrar_) {
        handler->texture_id_ = TextureHandler::texture_registrar_->RegisterTexture(handler->m_texture_.get());
    }
    return handler;
}

TextureHandler::TextureHandler() = default;

TextureHandler::~TextureHandler() {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    disposed_ = true;
    pixel_buffer_.reset();
    backing_pixel_buffer_.clear();
    m_texture_.reset();
}

void TextureHandler::Dispose() {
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

    if (id_to_unregister >= 0 && TextureHandler::texture_registrar_) {
        // Keep this TextureHandler alive until Flutter finishes unregistering
        // the texture on the raster thread so CopyPixelBuffer / release_callback
        // can never access freed memory.
        auto self = shared_from_this();
        TextureHandler::texture_registrar_->UnregisterTexture(
            id_to_unregister,
            [self]() mutable {
                self.reset();
            });
    }
}

void TextureHandler::onPaintCallback(const void* buffer, int32_t width, int32_t height) {
    if (!buffer || width <= 0 || height <= 0) {
        return;
    }

    int64_t tid = -1;
    {
        const std::lock_guard<std::mutex> lock(buffer_mutex_);
        if (disposed_ || texture_id_ < 0) {
            return;
        }

        const size_t required_size = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        if (!pixel_buffer_ ||
            pixel_buffer_->width != static_cast<size_t>(width) ||
            pixel_buffer_->height != static_cast<size_t>(height) ||
            backing_pixel_buffer_.size() != required_size) {
            if (!pixel_buffer_) {
                pixel_buffer_ = std::make_unique<FlutterDesktopPixelBuffer>();
                pixel_buffer_->release_context = &buffer_mutex_;
                pixel_buffer_->release_callback = [](void* opaque) {
                    auto* mutex = reinterpret_cast<std::mutex*>(opaque);
                    // Gets locked just before CopyPixelBuffer returns.
                    mutex->unlock();
                };
            }
            backing_pixel_buffer_.resize(required_size);
            pixel_buffer_->width = static_cast<size_t>(width);
            pixel_buffer_->height = static_cast<size_t>(height);
            pixel_buffer_->buffer = backing_pixel_buffer_.data();
        }

        TextureHandler::SwapBufferFromBgraToRgba(backing_pixel_buffer_.data(), buffer, width, height);
        tid = texture_id_;
    }

    if (tid >= 0 && TextureHandler::texture_registrar_) {
        TextureHandler::texture_registrar_->MarkTextureFrameAvailable(tid);
    }
}

void TextureHandler::SwapBufferFromBgraToRgba(void* _dest, const void* _src, int width, int height) {
    uint32_t* dest = static_cast<uint32_t*>(_dest);
    const uint32_t* src = static_cast<const uint32_t*>(_src);
    const int length = width * height;
    for (int i = 0; i < length; i++) {
        const uint32_t bgra = src[i];
        // BGRA in little-endian = 0xAARRGGBB -> RGBA = 0xAABBGGRR.
        dest[i] = ((bgra & 0x00ff0000u) >> 16)
                | (bgra & 0xff00ff00u)
                | ((bgra & 0x000000ffu) << 16);
    }
}

flutter::TextureRegistrar* TextureHandler::texture_registrar_ = nullptr;
void TextureHandler::InitTextureRegistrar(flutter::TextureRegistrar* registrar) {
    TextureHandler::texture_registrar_ = registrar;
}
