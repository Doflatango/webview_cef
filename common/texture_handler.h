#ifndef WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
#define WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
#pragma once

#include <flutter/plugin_registrar_windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct RenderBenchmarkMetrics {
    std::string backend = "cpu_pixel_buffer";
    double duration_ms = 0.0;
    int32_t width = 0;
    int32_t height = 0;
    int64_t paint_count = 0;
    int64_t consume_count = 0;
    int64_t dropped_frames = 0;
    double paint_fps = 0.0;
    double consume_fps = 0.0;

    std::vector<double> lock_wait_ms;
    std::vector<double> paint_copy_ms;
    std::vector<double> paint_total_ms;
    std::vector<double> upload_hold_ms;

    struct SecondBucket {
        int32_t second_index = 0;
        int64_t paint_count = 0;
        int64_t consume_count = 0;
        double lock_wait_sum_ms = 0.0;
        double paint_copy_sum_ms = 0.0;
        double paint_total_sum_ms = 0.0;
        double upload_hold_sum_ms = 0.0;
        int64_t upload_hold_count = 0;
    };
    std::vector<SecondBucket> per_second;
};

class TextureHandler : public std::enable_shared_from_this<TextureHandler> {
private:
    int64_t texture_id_ = -1;
    std::unique_ptr<FlutterDesktopPixelBuffer> pixel_buffer_;
    std::vector<uint8_t> backing_pixel_buffer_;
    std::mutex buffer_mutex_;
    bool disposed_ = false;
    std::unique_ptr<flutter::TextureVariant> m_texture_;

    std::atomic<bool> benchmark_active_{false};
    std::mutex benchmark_mutex_;
    std::chrono::steady_clock::time_point benchmark_start_{};
    std::chrono::steady_clock::time_point consume_start_{};
    bool has_consume_start_ = false;
    int32_t benchmark_width_ = 0;
    int32_t benchmark_height_ = 0;
    int64_t benchmark_paint_count_ = 0;
    int64_t benchmark_consume_count_ = 0;
    std::vector<double> benchmark_lock_wait_ms_;
    std::vector<double> benchmark_paint_copy_ms_;
    std::vector<double> benchmark_paint_total_ms_;
    std::vector<double> benchmark_upload_hold_ms_;
    std::vector<RenderBenchmarkMetrics::SecondBucket> benchmark_buckets_;

    static flutter::TextureRegistrar* texture_registrar_;
    static void SwapBufferFromBgraToRgba(void* _dest, const void* _src, int width, int height);
    static void ReleasePixelBufferCallback(void* opaque);
    RenderBenchmarkMetrics::SecondBucket& GetOrCreateBucketLocked(int32_t sec_index);

    TextureHandler();

public:
    static std::shared_ptr<TextureHandler> Create();
    ~TextureHandler();

    int64_t texture_id() const { return texture_id_; }

    void onPaintCallback(const void* buffer, int32_t width, int32_t height);
    void Dispose();

    void StartBenchmark();
    RenderBenchmarkMetrics StopBenchmark();

    static void InitTextureRegistrar(flutter::TextureRegistrar* registrar);
};

#endif  // WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
