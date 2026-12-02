#ifndef WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
#define WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
#pragma once

#include "include/cef_render_handler.h"
#include <flutter/plugin_registrar_windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

enum class TextureBackend {
    kCpuPixelBuffer,
    kD3D11GpuSurface,
};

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
public:
    virtual ~TextureHandler() = default;

    virtual int64_t texture_id() const = 0;
    virtual TextureBackend backend() const = 0;

    // CPU path callback (called on CEF UI thread).
    virtual void OnPaint(CefRenderHandler::PaintElementType type,
                         const CefRenderHandler::RectList& dirty_rects,
                         const void* buffer,
                         int32_t width,
                         int32_t height) {}

    // GPU path callback (called on CEF UI thread; returns false on device loss/fallback).
    virtual bool OnAcceleratedPaint(CefRenderHandler::PaintElementType type,
                                    const CefRenderHandler::RectList& dirty_rects,
                                    const CefAcceleratedPaintInfo& info) {
        return false;
    }

    virtual void Dispose() = 0;

    void StartBenchmark();
    RenderBenchmarkMetrics StopBenchmark();

    static void InitTextureRegistrar(flutter::TextureRegistrar* registrar);
    static flutter::TextureRegistrar* texture_registrar();

    // Factory method: Phase 1 always returns PixelBufferTextureHandler;
    // Phase 2 returns D3D11GpuTextureHandler when prefer_gpu == true and D3D11 is available.
    static std::shared_ptr<TextureHandler> Create(bool prefer_gpu = false);

protected:
    bool IsBenchmarkActive() const {
        return benchmark_active_.load(std::memory_order_relaxed);
    }
    void DisableBenchmark() {
        benchmark_active_.store(false, std::memory_order_relaxed);
    }
    void RecordPaintBenchmark(int32_t width,
                              int32_t height,
                              std::chrono::steady_clock::time_point t0,
                              std::chrono::steady_clock::time_point t1,
                              std::chrono::steady_clock::time_point t2);
    void RecordConsumeBenchmark(std::chrono::steady_clock::time_point start,
                                std::chrono::steady_clock::time_point end);

private:
    RenderBenchmarkMetrics::SecondBucket& GetOrCreateBucketLocked(int32_t sec_index);

    std::atomic<bool> benchmark_active_{false};
    std::mutex benchmark_mutex_;
    std::chrono::steady_clock::time_point benchmark_start_{};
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
};

#endif  // WEBVIEW_CEF_WINDOWS_TEXTURE_HANDLER
