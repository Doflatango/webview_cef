#include "texture_handler.h"

#include <algorithm>
#include <cmath>

namespace {

double ElapsedMs(std::chrono::steady_clock::time_point start,
                 std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

}  // namespace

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
            if (self->benchmark_active_.load(std::memory_order_relaxed)) {
                self->consume_start_ = std::chrono::steady_clock::now();
                self->has_consume_start_ = true;
            } else {
                self->has_consume_start_ = false;
            }
            // Unlocked in ReleasePixelBufferCallback after upload.
            return self->pixel_buffer_.get();
        })
    );
    if (TextureHandler::texture_registrar_) {
        handler->texture_id_ = TextureHandler::texture_registrar_->RegisterTexture(handler->m_texture_.get());
    }
    return handler;
}

// static
void TextureHandler::ReleasePixelBufferCallback(void* opaque) {
    auto* self = reinterpret_cast<TextureHandler*>(opaque);
    if (!self) {
        return;
    }

    const bool record = self->has_consume_start_;
    const auto start = self->consume_start_;
    self->has_consume_start_ = false;

    // Unlock buffer_mutex_ immediately before taking benchmark_mutex_.
    self->buffer_mutex_.unlock();

    if (record && self->benchmark_active_.load(std::memory_order_relaxed)) {
        const auto end = std::chrono::steady_clock::now();
        const double hold_ms = ElapsedMs(start, end);
        std::lock_guard<std::mutex> bench_lock(self->benchmark_mutex_);
        if (self->benchmark_active_.load(std::memory_order_relaxed)) {
            self->benchmark_consume_count_++;
            self->benchmark_upload_hold_ms_.push_back(hold_ms);
            int32_t sec = static_cast<int32_t>(std::floor(ElapsedMs(self->benchmark_start_, end) / 1000.0));
            if (sec < 0) sec = 0;
            auto& bucket = self->GetOrCreateBucketLocked(sec);
            bucket.consume_count++;
            bucket.upload_hold_sum_ms += hold_ms;
            bucket.upload_hold_count++;
        }
    }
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

TextureHandler::TextureHandler() = default;

TextureHandler::~TextureHandler() {
    benchmark_active_.store(false, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    disposed_ = true;
    pixel_buffer_.reset();
    backing_pixel_buffer_.clear();
    m_texture_.reset();
}

void TextureHandler::Dispose() {
    benchmark_active_.store(false, std::memory_order_relaxed);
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
    out.backend = "cpu_pixel_buffer";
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

void TextureHandler::onPaintCallback(const void* buffer, int32_t width, int32_t height) {
    if (!buffer || width <= 0 || height <= 0) {
        return;
    }

    const bool bench = benchmark_active_.load(std::memory_order_relaxed);
    std::chrono::steady_clock::time_point t0{};
    std::chrono::steady_clock::time_point t1{};
    std::chrono::steady_clock::time_point t2{};
    if (bench) {
        t0 = std::chrono::steady_clock::now();
    }

    int64_t tid = -1;
    {
        const std::lock_guard<std::mutex> lock(buffer_mutex_);
        if (bench) {
            t1 = std::chrono::steady_clock::now();
        }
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
                pixel_buffer_->release_context = this;
                pixel_buffer_->release_callback = &TextureHandler::ReleasePixelBufferCallback;
            }
            backing_pixel_buffer_.resize(required_size);
            pixel_buffer_->width = static_cast<size_t>(width);
            pixel_buffer_->height = static_cast<size_t>(height);
            pixel_buffer_->buffer = backing_pixel_buffer_.data();
        }

        TextureHandler::SwapBufferFromBgraToRgba(backing_pixel_buffer_.data(), buffer, width, height);
        tid = texture_id_;
        if (bench) {
            t2 = std::chrono::steady_clock::now();
        }
    }

    if (bench) {
        const double lock_wait_ms = ElapsedMs(t0, t1);
        const double copy_ms = ElapsedMs(t1, t2);
        const double total_ms = ElapsedMs(t0, t2);
        std::lock_guard<std::mutex> bench_lock(benchmark_mutex_);
        if (benchmark_active_.load(std::memory_order_relaxed)) {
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
