// Copyright (c) 2013 The Chromium Embedded Framework Authors. All rights
// reserved. Use of this source code is governed by a BSD-style license that
// can be found in the LICENSE file.

#include "webview_handler.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <iostream>
#include <numeric>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#ifdef _WIN32
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <dwmapi.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif
#include <flutter/event_stream_handler_functions.h>
#include <flutter/method_channel.h>
#include <flutter/method_result_functions.h>
#include <flutter/standard_method_codec.h>

#include "include/cef_app.h"
#include "include/cef_parser.h"
#include "include/cef_task.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_helpers.h"
#include "include/wrapper/cef_message_router.h"

#include "message.h"
#include "texture_handler.h"
#include "util.h"

namespace {

std::mutex g_focus_mutex;
CefRefPtr<WebviewHandler> g_current_focused_handler = nullptr;
bool g_host_window_active = true;

std::mutex g_platform_runner_mutex;
WebviewHandler::PlatformTaskRunner g_platform_task_runner = nullptr;

std::mutex g_global_cb_mutex;
std::function<void(WebviewHandler*)> g_ime_position_callback = nullptr;
std::function<void(WebviewHandler*)> g_focus_lost_callback = nullptr;

// Accessed strictly on the CEF UI thread (OnAfterCreated, DoClose, NotifyDisplayRefreshRateChanged).
std::vector<CefRefPtr<WebviewHandler>> g_active_handlers;

#ifdef _WIN32
std::mutex g_vsync_mutex;
std::condition_variable g_vsync_cv;
std::thread g_vsync_thread;
bool g_vsync_running = false;
int g_attached_gpu_views = 0;
std::atomic<int> g_vsync_fallback_fps{60};
std::atomic<bool> g_begin_frame_pending{false};
std::atomic<int64_t> g_last_vsync_ns{0};
std::atomic<int64_t> g_vsync_period_ns{16666667};
std::atomic<int64_t> g_begin_frame_phase_ns{8333333};

int64_t SteadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

int64_t QueryDwmVsyncPeriodNs(int fallback_fps) {
    DWM_TIMING_INFO timing = {};
    timing.cbSize = sizeof(timing);
    if (SUCCEEDED(::DwmGetCompositionTimingInfo(nullptr, &timing)) &&
        timing.qpcRefreshPeriod > 0) {
        LARGE_INTEGER freq = {};
        if (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            const double sec = static_cast<double>(timing.qpcRefreshPeriod) /
                               static_cast<double>(freq.QuadPart);
            const int64_t ns = static_cast<int64_t>(sec * 1e9);
            if (ns >= 4000000LL && ns <= 40000000LL) {
                return ns;
            }
        }
    }
    return 1000000000LL / std::clamp(fallback_fps, 30, 144);
}

void WaitHighResNs(HANDLE timer, int64_t delay_ns) {
    if (delay_ns <= 100000) {
        return;
    }
    if (timer) {
        LARGE_INTEGER due_time;
        // Relative time in 100ns units (negative = relative).
        due_time.QuadPart = -(delay_ns / 100);
        if (::SetWaitableTimer(timer, &due_time, 0, nullptr, nullptr, FALSE)) {
            ::WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    std::this_thread::sleep_for(std::chrono::nanoseconds(delay_ns));
}

void UpdateAttachedGpuViewCount(int delta) {
    bool should_notify = false;
    {
        std::lock_guard<std::mutex> lock(g_vsync_mutex);
        const int prev = g_attached_gpu_views;
        g_attached_gpu_views = std::max(0, g_attached_gpu_views + delta);
        should_notify = (prev == 0 && g_attached_gpu_views > 0);
    }
    if (should_notify) {
        g_vsync_cv.notify_one();
    }
}
#endif

constexpr uint32_t kColorUnderline = 0xFF000000;
constexpr uint32_t kColorBgColor = 0x00000000;

class ClosureCefTask : public CefTask {
public:
    explicit ClosureCefTask(std::function<void()> fn) : fn_(std::move(fn)) {}

    void Execute() override {
        if (fn_) fn_();
    }

private:
    std::function<void()> fn_;

    IMPLEMENT_REFCOUNTING(ClosureCefTask);
};

struct MouseClickArgs {
    int x = 0;
    int y = 0;
    CefBrowserHost::MouseButtonType button = CefBrowserHost::MouseButtonType::MBT_LEFT;
    int click_count = 1;
    uint32_t modifiers = EVENTFLAG_LEFT_MOUSE_BUTTON;
};

struct MouseMoveArgs {
    int x = 0;
    int y = 0;
    uint32_t modifiers = 0;
};

struct ScrollArgs {
    float x = 0.0f;
    float y = 0.0f;
    float dx = 0.0f;
    float dy = 0.0f;
    uint32_t modifiers = 0;
    bool is_precise = false;
    cef_wheel_event_phase_t phase = CEF_WHEEL_PHASE_NONE;
};

CefBrowserHost::MouseButtonType IntToMouseButton(int button) {
    switch (button) {
        case 1:
            return CefBrowserHost::MouseButtonType::MBT_RIGHT;
        case 2:
            return CefBrowserHost::MouseButtonType::MBT_MIDDLE;
        case 0:
        default:
            return CefBrowserHost::MouseButtonType::MBT_LEFT;
    }
}

std::optional<MouseClickArgs> GetMouseClickFromArgs(const flutter::EncodableValue* args) {
    const auto* list = std::get_if<flutter::EncodableList>(args);
    if (!list || list->size() < 2) {
        return std::nullopt;
    }
    const auto* x = std::get_if<int>(&(*list)[0]);
    const auto* y = std::get_if<int>(&(*list)[1]);
    if (!x || !y) {
        return std::nullopt;
    }
    MouseClickArgs result;
    result.x = *x;
    result.y = *y;
    if (list->size() >= 5) {
        const auto* btn = std::get_if<int>(&(*list)[2]);
        const auto* count = std::get_if<int>(&(*list)[3]);
        const auto* mods = std::get_if<int>(&(*list)[4]);
        if (btn) result.button = IntToMouseButton(*btn);
        if (count && *count > 0) result.click_count = *count;
        if (mods) result.modifiers = static_cast<uint32_t>(*mods);
    }
    return result;
}

std::optional<MouseMoveArgs> GetMouseMoveFromArgs(const flutter::EncodableValue* args, bool dragging) {
    const auto* list = std::get_if<flutter::EncodableList>(args);
    if (!list || list->size() < 2) {
        return std::nullopt;
    }
    const auto* x = std::get_if<int>(&(*list)[0]);
    const auto* y = std::get_if<int>(&(*list)[1]);
    if (!x || !y) {
        return std::nullopt;
    }
    MouseMoveArgs result;
    result.x = *x;
    result.y = *y;
    if (list->size() >= 3) {
        const auto* mods = std::get_if<int>(&(*list)[2]);
        if (mods) result.modifiers = static_cast<uint32_t>(*mods);
    } else if (dragging) {
        result.modifiers = EVENTFLAG_LEFT_MOUSE_BUTTON;
    }
    return result;
}

std::optional<float> ReadEncodableFloat(const flutter::EncodableValue& value) {
    if (const auto* d = std::get_if<double>(&value)) {
        return static_cast<float>(*d);
    }
    if (const auto* i32 = std::get_if<int32_t>(&value)) {
        return static_cast<float>(*i32);
    }
    if (const auto* i64 = std::get_if<int64_t>(&value)) {
        return static_cast<float>(*i64);
    }
    return std::nullopt;
}

cef_wheel_event_phase_t SanitizeWheelPhase(int raw_phase) {
    switch (raw_phase) {
        case CEF_WHEEL_PHASE_BEGAN:
        case CEF_WHEEL_PHASE_STATIONARY:
        case CEF_WHEEL_PHASE_CHANGED:
        case CEF_WHEEL_PHASE_ENDED:
        case CEF_WHEEL_PHASE_CANCELLED:
        case CEF_WHEEL_PHASE_MAY_BEGIN:
            return static_cast<cef_wheel_event_phase_t>(raw_phase);
        default:
            return CEF_WHEEL_PHASE_NONE;
    }
}

std::optional<ScrollArgs> GetScrollFromArgs(const flutter::EncodableValue* args) {
    const auto* list = std::get_if<flutter::EncodableList>(args);
    if (!list || list->size() < 4) {
        return std::nullopt;
    }
    const auto x = ReadEncodableFloat((*list)[0]);
    const auto y = ReadEncodableFloat((*list)[1]);
    const auto dx = ReadEncodableFloat((*list)[2]);
    const auto dy = ReadEncodableFloat((*list)[3]);
    if (!x || !y || !dx || !dy) {
        return std::nullopt;
    }
    ScrollArgs result;
    result.x = *x;
    result.y = *y;
    result.dx = *dx;
    result.dy = *dy;
    if (list->size() >= 5) {
        if (const auto* mods = std::get_if<int32_t>(&(*list)[4])) {
            result.modifiers = static_cast<uint32_t>(*mods);
        }
    }
    if (list->size() >= 6) {
        if (const auto* precise = std::get_if<bool>(&(*list)[5])) {
            result.is_precise = *precise;
        }
    }
    if (list->size() >= 7) {
        if (const auto* raw_phase = std::get_if<int32_t>(&(*list)[6])) {
            result.phase = SanitizeWheelPhase(*raw_phase);
        }
    }
    return result;
}

const std::optional<std::tuple<double, double, double, double, double>> GetPointAnDPIFromArgs(
    const flutter::EncodableValue* args) {
    const flutter::EncodableList* list = std::get_if<flutter::EncodableList>(args);
    if (!list || list->size() != 5) {
        return std::nullopt;
    }
    const auto dpi = std::get_if<double>(&(*list)[0]);
    const auto w = std::get_if<double>(&(*list)[1]);
    const auto h = std::get_if<double>(&(*list)[2]);
    const auto x = std::get_if<double>(&(*list)[3]);
    const auto y = std::get_if<double>(&(*list)[4]);
    if (!dpi || !w || !h || !x || !y) {
        return std::nullopt;
    }
    return std::make_tuple(*dpi, *w, *h, *x, *y);
}

int LogicalToDevice(int value, float device_scale_factor) {
    float scaled_val = static_cast<float>(value) * device_scale_factor;
    return static_cast<int>(std::floor(scaled_val));
}

class MessageHandler : public CefMessageRouterBrowserSide::Handler {
public:
    typedef std::function<void(const CefString& request)> OnQueryCallback;

    explicit MessageHandler(OnQueryCallback cb) : onQueryCallback_(cb) {}

    bool OnQuery(CefRefPtr<CefBrowser> browser,
                 CefRefPtr<CefFrame> frame,
                 int64_t query_id,
                 const CefString& request,
                 bool persistent,
                 CefRefPtr<Callback> callback) override {
        if (this->onQueryCallback_) this->onQueryCallback_(request);
        callback->Success("");
        return true;
    }

private:
    OnQueryCallback onQueryCallback_;

    DISALLOW_COPY_AND_ASSIGN(MessageHandler);
};

class CustomPdfPrintCallback : public CefPdfPrintCallback {
private:
    std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>> _result;

public:
    explicit CustomPdfPrintCallback(std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>> result)
        : _result(std::move(result)) {}

    void OnPdfPrintFinished(const CefString& path, bool ok) override {
        auto result = _result;
        WebviewHandler::PostToPlatformThread([result, ok]() {
            if (result) {
                result->Success(ok);
            }
        });
    }

    IMPLEMENT_REFCOUNTING(CustomPdfPrintCallback);
};

flutter::EncodableMap ComputeSeriesStats(std::vector<double> values) {
    flutter::EncodableMap m;
    const size_t n = values.size();
    m[flutter::EncodableValue("count")] = flutter::EncodableValue(static_cast<int64_t>(n));
    if (n == 0) {
        m[flutter::EncodableValue("avg")] = flutter::EncodableValue(0.0);
        m[flutter::EncodableValue("p50")] = flutter::EncodableValue(0.0);
        m[flutter::EncodableValue("p95")] = flutter::EncodableValue(0.0);
        m[flutter::EncodableValue("p99")] = flutter::EncodableValue(0.0);
        m[flutter::EncodableValue("max")] = flutter::EncodableValue(0.0);
        return m;
    }

    const double sum = std::accumulate(values.begin(), values.end(), 0.0);
    std::sort(values.begin(), values.end());
    auto percentile = [&](double p) -> double {
        const double idx = p * static_cast<double>(n - 1);
        const size_t lo = static_cast<size_t>(std::floor(idx));
        const size_t hi = static_cast<size_t>(std::ceil(idx));
        if (lo == hi) return values[lo];
        const double frac = idx - static_cast<double>(lo);
        return values[lo] * (1.0 - frac) + values[hi] * frac;
    };

    m[flutter::EncodableValue("avg")] = flutter::EncodableValue(sum / static_cast<double>(n));
    m[flutter::EncodableValue("p50")] = flutter::EncodableValue(percentile(0.50));
    m[flutter::EncodableValue("p95")] = flutter::EncodableValue(percentile(0.95));
    m[flutter::EncodableValue("p99")] = flutter::EncodableValue(percentile(0.99));
    m[flutter::EncodableValue("max")] = flutter::EncodableValue(values.back());
    return m;
}

#ifdef _WIN32
std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                       nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                          out.data(), needed, nullptr, nullptr);
    return out;
}

uint64_t FileTimeToUint64(const FILETIME& ft) {
    ULARGE_INTEGER li;
    li.LowPart = ft.dwLowDateTime;
    li.HighPart = ft.dwHighDateTime;
    return li.QuadPart;
}

std::wstring GetCurrentExeBaseNameLower() {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return {};
    std::wstring full(buf, len);
    const size_t pos = full.find_last_of(L"\\/");
    std::wstring name = (pos == std::wstring::npos) ? full : full.substr(pos + 1);
    std::transform(name.begin(), name.end(), name.begin(), ::towlower);
    return name;
}

struct ProcessGroupSnapshot {
    std::unordered_map<uint32_t, uint64_t> cpu_ticks_100ns;
    int32_t process_count = 0;
    double working_set_mb = 0.0;
    double private_commit_mb = 0.0;
};

ProcessGroupSnapshot CaptureProcessGroupSnapshot() {
    ProcessGroupSnapshot snap;
    const std::wstring target_exe = GetCurrentExeBaseNameLower();
    if (target_exe.empty()) return snap;

    HANDLE hSnap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnap == INVALID_HANDLE_VALUE) return snap;

    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(hSnap, &pe)) {
        do {
            std::wstring exe(pe.szExeFile);
            std::transform(exe.begin(), exe.end(), exe.begin(), ::towlower);
            if (exe != target_exe) continue;

            HANDLE hProc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ,
                                         FALSE, pe.th32ProcessID);
            if (!hProc) {
                hProc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            }
            if (!hProc) continue;

            snap.process_count++;
            FILETIME creation{}, exit{}, kernel{}, user{};
            if (::GetProcessTimes(hProc, &creation, &exit, &kernel, &user)) {
                snap.cpu_ticks_100ns[pe.th32ProcessID] =
                    FileTimeToUint64(kernel) + FileTimeToUint64(user);
            }

            PROCESS_MEMORY_COUNTERS_EX pmc = {};
            pmc.cb = sizeof(pmc);
            if (::K32GetProcessMemoryInfo(
                    hProc, reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc), sizeof(pmc))) {
                constexpr double kBytesPerMb = 1024.0 * 1024.0;
                snap.working_set_mb += static_cast<double>(pmc.WorkingSetSize) / kBytesPerMb;
                snap.private_commit_mb += static_cast<double>(pmc.PrivateUsage) / kBytesPerMb;
            }
            ::CloseHandle(hProc);
        } while (::Process32NextW(hSnap, &pe));
    }
    ::CloseHandle(hSnap);
    return snap;
}

struct DisplaySystemInfo {
    int32_t refresh_hz = 60;
    int32_t monitor_width = 0;
    int32_t monitor_height = 0;
    int32_t cpu_cores = 1;
    std::string gpu_adapter;
};

DisplaySystemInfo QueryDisplaySystemInfo() {
    DisplaySystemInfo info;
    SYSTEM_INFO si = {};
    ::GetSystemInfo(&si);
    info.cpu_cores = si.dwNumberOfProcessors > 0 ? static_cast<int32_t>(si.dwNumberOfProcessors) : 1;

    HWND hwnd = ::GetActiveWindow();
    if (!hwnd) hwnd = ::GetForegroundWindow();
    HMONITOR mon = ::MonitorFromWindow(hwnd ? hwnd : ::GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
        DEVMODEW dm = {};
        dm.dmSize = sizeof(dm);
        if (::EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
            if (dm.dmDisplayFrequency >= 24) {
                info.refresh_hz = static_cast<int32_t>(dm.dmDisplayFrequency);
            }
            info.monitor_width = static_cast<int32_t>(dm.dmPelsWidth);
            info.monitor_height = static_cast<int32_t>(dm.dmPelsHeight);
        }
        DISPLAY_DEVICEW adapter = {};
        adapter.cb = sizeof(adapter);
        for (DWORD i = 0; ::EnumDisplayDevicesW(nullptr, i, &adapter, 0); ++i) {
            if (std::wstring(adapter.DeviceName) == std::wstring(mi.szDevice)) {
                info.gpu_adapter = WideToUtf8(adapter.DeviceString);
                break;
            }
        }
        if (info.gpu_adapter.empty()) {
            DISPLAY_DEVICEW dd = {};
            dd.cb = sizeof(dd);
            if (::EnumDisplayDevicesW(mi.szDevice, 0, &dd, 0)) {
                info.gpu_adapter = WideToUtf8(dd.DeviceString);
            }
        }
    }
    return info;
}
#endif

}  // namespace

// static
void WebviewHandler::SetPlatformTaskRunner(PlatformTaskRunner runner) {
    std::lock_guard<std::mutex> lock(g_platform_runner_mutex);
    g_platform_task_runner = std::move(runner);
}

// static
void WebviewHandler::PostToPlatformThread(std::function<void()> task) {
    PlatformTaskRunner runner;
    {
        std::lock_guard<std::mutex> lock(g_platform_runner_mutex);
        runner = g_platform_task_runner;
    }
    if (runner) {
        runner(std::move(task));
    } else if (task) {
        task();
    }
}

// static
void WebviewHandler::PostToCefUiThread(std::function<void()> task) {
    if (!task) return;
    if (CefCurrentlyOn(TID_UI)) {
        task();
        return;
    }
    CefPostTask(TID_UI, new ClosureCefTask(std::move(task)));
}

// static
CefRefPtr<WebviewHandler> WebviewHandler::CurrentFocusedHandler() {
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    return g_current_focused_handler;
}

// static
CefRefPtr<CefBrowser> WebviewHandler::CurrentFocusedBrowser() {
    auto handler = CurrentFocusedHandler();
    if (!handler) return nullptr;
    return handler->GetBrowser();
}

// static
void WebviewHandler::NotifyHostWindowActiveChanged(bool active) {
    CefRefPtr<WebviewHandler> focused;
    {
        std::lock_guard<std::mutex> lock(g_focus_mutex);
        g_host_window_active = active;
        focused = g_current_focused_handler;
    }
    if (focused) {
        focused->OnHostWindowActiveChanged(active);
    }
}

// static
void WebviewHandler::NotifyDisplayRefreshRateChanged(int fps) {
    const int clamped_fps = std::clamp(fps, 30, 144);
#ifdef _WIN32
    g_vsync_fallback_fps.store(clamped_fps, std::memory_order_relaxed);
#endif
    PostToCefUiThread([clamped_fps]() {
        for (const auto& handler : g_active_handlers) {
            if (!handler || !handler->IsUsingGpuSharedTexture()) {
                continue;
            }
            auto browser = handler->GetBrowser();
            if (browser && browser->GetHost()) {
                browser->GetHost()->SetWindowlessFrameRate(clamped_fps);
            }
        }
    });
}

#ifdef _WIN32
// static
void WebviewHandler::NotifyAcceleratedPaintCompleted() {
    const int64_t period_ns = g_vsync_period_ns.load(std::memory_order_relaxed);
    const int64_t last_vsync_ns = g_last_vsync_ns.load(std::memory_order_relaxed);
    if (period_ns <= 0 || last_vsync_ns <= 0) {
        return;
    }

    const int64_t now_ns = SteadyNowNs();
    int64_t arrival_offset_ns = (now_ns - last_vsync_ns) % period_ns;
    if (arrival_offset_ns < 0) {
        arrival_offset_ns += period_ns;
    }

    // Target landing right around the middle of the VSync interval (~55%),
    // safely after Flutter's raster window (0..3ms) and well before the next VSync.
    const int64_t target_offset_ns = (period_ns * 55) / 100;
    int64_t error_ns = arrival_offset_ns - target_offset_ns;
    const int64_t half_period = period_ns / 2;
    if (error_ns > half_period) {
        error_ns -= period_ns;
    } else if (error_ns < -half_period) {
        error_ns += period_ns;
    }

    // Deadband of ±12.5% of period (~2ms @ 60Hz) keeps phase completely stable once locked.
    if (std::abs(error_ns) <= period_ns / 8) {
        return;
    }

    constexpr int64_t kMaxStepNs = 500000;  // 0.5 ms per frame
    const int64_t max_phase_ns = (period_ns * 65) / 100;
    const int64_t step_ns = std::clamp(-error_ns / 8, -kMaxStepNs, kMaxStepNs);
    const int64_t phase_ns = std::clamp(
        g_begin_frame_phase_ns.load(std::memory_order_relaxed) + step_ns,
        int64_t{0},
        max_phase_ns);
    g_begin_frame_phase_ns.store(phase_ns, std::memory_order_relaxed);
}

// static
void WebviewHandler::StartExternalBeginFramePump(int fallback_fps) {
    const int clamped_fps = std::clamp(fallback_fps, 30, 144);
    g_vsync_fallback_fps.store(clamped_fps, std::memory_order_relaxed);
    const int64_t init_period_ns = QueryDwmVsyncPeriodNs(clamped_fps);
    g_vsync_period_ns.store(init_period_ns, std::memory_order_relaxed);
    g_begin_frame_phase_ns.store(init_period_ns / 3, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(g_vsync_mutex);
    if (g_vsync_running) {
        return;
    }
    g_vsync_running = true;
    g_begin_frame_pending.store(false, std::memory_order_release);
    g_vsync_thread = std::thread([]() {
        HANDLE high_res_timer = ::CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!high_res_timer) {
            high_res_timer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }

        int64_t prev_vsync_ns = 0;
        while (true) {
            {
                std::unique_lock<std::mutex> wait_lock(g_vsync_mutex);
                g_vsync_cv.wait(wait_lock, []() {
                    return !g_vsync_running || g_attached_gpu_views > 0;
                });
                if (!g_vsync_running) {
                    break;
                }
            }

            // Lock CEF's BeginFrame cadence to the same Windows DWM VSync
            // that drives Flutter's ANGLE swap chain.
            const HRESULT hr = ::DwmFlush();
            const int64_t vsync_ns = SteadyNowNs();
            if (FAILED(hr)) {
                const int fps = std::clamp(
                    g_vsync_fallback_fps.load(std::memory_order_relaxed), 30, 144);
                WaitHighResNs(high_res_timer, 1000000000LL / fps);
                prev_vsync_ns = 0;
            } else {
                const int64_t cur_period = g_vsync_period_ns.load(std::memory_order_relaxed);
                if (prev_vsync_ns > 0) {
                    const int64_t dt = vsync_ns - prev_vsync_ns;
                    // Ignore outliers (e.g. skipped VSync / window resume) so period never drifts.
                    if (dt >= (cur_period * 85) / 100 && dt <= (cur_period * 115) / 100) {
                        const int64_t smoothed = (cur_period * 7 + dt) / 8;
                        g_vsync_period_ns.store(smoothed, std::memory_order_relaxed);
                    }
                }
                prev_vsync_ns = vsync_ns;
                g_last_vsync_ns.store(vsync_ns, std::memory_order_relaxed);

                // Phase-shift SendExternalBeginFrame away from t=0 while keeping >=35%
                // headroom before the next DwmFlush() so we never miss a VSync beat.
                const int64_t period_ns = g_vsync_period_ns.load(std::memory_order_relaxed);
                const int64_t max_phase_ns = (period_ns * 65) / 100;
                const int64_t phase_ns = std::clamp(
                    g_begin_frame_phase_ns.load(std::memory_order_relaxed),
                    int64_t{0},
                    max_phase_ns);
                WaitHighResNs(high_res_timer, phase_ns);
            }

            {
                std::lock_guard<std::mutex> check_lock(g_vsync_mutex);
                if (!g_vsync_running || g_attached_gpu_views <= 0) {
                    continue;
                }
            }

            if (!g_begin_frame_pending.exchange(true, std::memory_order_acq_rel)) {
                WebviewHandler::PostToCefUiThread([]() {
                    g_begin_frame_pending.store(false, std::memory_order_release);
                    for (const auto& handler : g_active_handlers) {
                        if (!handler ||
                            !handler->IsUsingGpuSharedTexture() ||
                            !handler->HasAttachedView()) {
                            continue;
                        }
                        auto browser = handler->GetBrowser();
                        if (browser && browser->GetHost()) {
                            browser->GetHost()->SendExternalBeginFrame();
                        }
                    }
                });
            }
        }

        if (high_res_timer) {
            ::CloseHandle(high_res_timer);
        }
    });
}

// static
void WebviewHandler::StopExternalBeginFramePump() {
    std::thread thread_to_join;
    {
        std::lock_guard<std::mutex> lock(g_vsync_mutex);
        if (!g_vsync_running && !g_vsync_thread.joinable()) {
            return;
        }
        g_vsync_running = false;
        thread_to_join = std::move(g_vsync_thread);
    }
    g_vsync_cv.notify_all();
    if (thread_to_join.joinable() &&
        thread_to_join.get_id() != std::this_thread::get_id()) {
        thread_to_join.join();
    }
    g_begin_frame_pending.store(false, std::memory_order_release);
}
#endif

// static
void WebviewHandler::SetGlobalImePositionCallback(std::function<void(WebviewHandler*)> cb) {
    std::lock_guard<std::mutex> lock(g_global_cb_mutex);
    g_ime_position_callback = std::move(cb);
}

// static
void WebviewHandler::SetGlobalFocusLostCallback(std::function<void(WebviewHandler*)> cb) {
    std::lock_guard<std::mutex> lock(g_global_cb_mutex);
    g_focus_lost_callback = std::move(cb);
}

WebviewHandler::WebviewHandler(flutter::BinaryMessenger* messenger, int browser_id, float dpi) {
    const auto browser_id_str = std::to_string(browser_id);
    const auto method_channel_name = "webview_cef/" + browser_id_str;
    dpi_ = dpi > 0 ? dpi : 1.0f;
    {
        std::lock_guard<std::mutex> lock(g_focus_mutex);
        host_window_active_ = g_host_window_active;
    }

    browser_channel_ = std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
        messenger,
        method_channel_name,
        &flutter::StandardMethodCodec::GetInstance()
    );
    browser_channel_->SetMethodCallHandler([this](const auto& call, auto result) {
        HandleMethodCall(call, std::move(result));
    });

    const auto event_channel_name = "webview_cef/" + browser_id_str + "/events";
    event_channel_ = std::make_unique<flutter::EventChannel<flutter::EncodableValue>>(
        messenger,
        event_channel_name,
        &flutter::StandardMethodCodec::GetInstance()
    );

    auto handler = std::make_unique<flutter::StreamHandlerFunctions<flutter::EncodableValue>>(
        [this](
            const flutter::EncodableValue* arguments,
            std::unique_ptr<flutter::EventSink<flutter::EncodableValue>>&& events
        ) {
            event_sink_ = std::move(events);
            return nullptr;
        },
        [this](const flutter::EncodableValue* arguments) {
            event_sink_.reset();
            return nullptr;
        }
    );

    event_channel_->SetStreamHandler(std::move(handler));
}

WebviewHandler::~WebviewHandler() {
    ReleaseTextureHandler();
}

CefRefPtr<CefBrowser> WebviewHandler::GetBrowser() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return browser_;
}

bool WebviewHandler::IsFocused() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return is_focused_ && host_window_active_;
}

bool WebviewHandler::IsAllowShortcutZoom() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return allow_shortcut_zoom_;
}

bool WebviewHandler::IsAllowDragging() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return allow_dragging_;
}

bool WebviewHandler::HasImeCaretRect() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return has_ime_caret_rect_;
}

CefRect WebviewHandler::GetImeCaretRectInDevicePixels() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return CefRect(
        LogicalToDevice(ime_caret_rect_.x + x_, dpi_),
        LogicalToDevice(ime_caret_rect_.y + y_, dpi_),
        LogicalToDevice(ime_caret_rect_.width, dpi_),
        LogicalToDevice(ime_caret_rect_.height, dpi_)
    );
}

void WebviewHandler::EmitRawEvent(flutter::EncodableValue event) {
    CefRefPtr<WebviewHandler> self(this);
    PostToPlatformThread([self, event = std::move(event)]() {
        if (self->event_sink_) {
            self->event_sink_->Success(event);
        }
    });
}

void WebviewHandler::EmitAsyncChannelMessage(const flutter::EncodableValue& value) {
    const auto event = flutter::EncodableValue(flutter::EncodableMap{
        {flutter::EncodableValue(kEventType), flutter::EncodableValue(kEventAsyncChannelMessage)},
        {flutter::EncodableValue(kEventValue), value},
    });
    EmitRawEvent(event);
}

void WebviewHandler::InvokeBrowserMethod(const std::string& method,
                                         std::unique_ptr<flutter::EncodableValue> args) {
    CefRefPtr<WebviewHandler> self(this);
    auto shared_args = std::shared_ptr<flutter::EncodableValue>(std::move(args));
    PostToPlatformThread([self, method, shared_args]() {
        if (self->browser_channel_) {
            if (shared_args) {
                auto arg_copy = std::make_unique<flutter::EncodableValue>(*shared_args);
                self->browser_channel_->InvokeMethod(method, std::move(arg_copy));
            } else {
                self->browser_channel_->InvokeMethod(method, nullptr);
            }
        }
    });
}

void WebviewHandler::ClearBrowserFocusState() {
    std::function<void(WebviewHandler*)> global_cb;
    {
        std::lock_guard<std::mutex> lock(g_global_cb_mutex);
        global_cb = g_focus_lost_callback;
    }
    if (global_cb) {
        global_cb(this);
    }
    if (onFocusLostCallback) {
        onFocusLostCallback(this);
    }

    cancelDragging();

    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->ImeCancelComposition();
            browser->GetHost()->SetFocus(false);
        }
    });
}

void WebviewHandler::Focus() {
    CefRefPtr<WebviewHandler> prev_focused = nullptr;
    bool host_active = true;
    {
        std::lock_guard<std::mutex> lock(g_focus_mutex);
        host_active = g_host_window_active;
        if (g_current_focused_handler && g_current_focused_handler.get() != this) {
            prev_focused = g_current_focused_handler;
        }
        g_current_focused_handler = this;
    }

    if (prev_focused) {
        prev_focused->Unfocus();
        // Ensure we remain the current focused handler.
        std::lock_guard<std::mutex> lock(g_focus_mutex);
        g_current_focused_handler = this;
    }

    bool should_set_cef_focus = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        host_window_active_ = host_active;
        if (is_focused_ && host_window_active_) {
            return;
        }
        is_focused_ = true;
        should_set_cef_focus = (browser_ != nullptr && host_window_active_);
    }

    if (should_set_cef_focus) {
        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self]() {
            auto browser = self->GetBrowser();
            if (browser && browser->GetHost() && self->IsFocused()) {
                browser->GetHost()->SetFocus(true);
            }
        });
    }
}

void WebviewHandler::Unfocus() {
    {
        std::lock_guard<std::mutex> lock(g_focus_mutex);
        if (g_current_focused_handler && g_current_focused_handler.get() == this) {
            g_current_focused_handler = nullptr;
        }
    }

    bool was_focused = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        was_focused = is_focused_;
        is_focused_ = false;
    }

    if (was_focused) {
        ClearBrowserFocusState();
    }
}

void WebviewHandler::OnHostWindowActiveChanged(bool active) {
    bool is_focused = false;
    bool active_changed = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        active_changed = (host_window_active_ != active);
        host_window_active_ = active;
        is_focused = is_focused_;
    }

    if (!active_changed || !is_focused) {
        return;
    }

    if (active) {
        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self]() {
            auto browser = self->GetBrowser();
            if (browser && browser->GetHost() && self->IsFocused()) {
                browser->GetHost()->SetFocus(true);
            }
        });
    } else {
        ClearBrowserFocusState();
    }
}

void WebviewHandler::OnTitleChange(CefRefPtr<CefBrowser> browser, const CefString& title) {
    if (browser->IsPopup()) return;
    EmitEvent(kEventTitleChanged, title.ToString());
}

void WebviewHandler::OnAddressChange(CefRefPtr<CefBrowser> browser,
                                    CefRefPtr<CefFrame> frame,
                                    const CefString& url) {
    if (browser->IsPopup()) return;
    if (frame->IsMain()) {
        EmitEvent(kEventURLChanged, url.ToString());
    }
}

bool WebviewHandler::OnCursorChange(CefRefPtr<CefBrowser> browser,
                                CefCursorHandle cursor,
                                cef_cursor_type_t type,
                                const CefCursorInfo& custom_cursor_info) {
    if (browser->IsPopup()) return false;

    EmitEvent(kEventCursorChanged, static_cast<int32_t>(type));
    return false;
}

void WebviewHandler::OnLoadingProgressChange(CefRefPtr<CefBrowser> browser,
                                            double progress) {
    if (browser->IsPopup()) return;
    EmitEvent(kEventLoadingProgressChanged, progress);
}

void WebviewHandler::OnLoadingStateChange(CefRefPtr<CefBrowser> browser,
                                          bool isLoading,
                                          bool canGoBack,
                                          bool canGoForward) {
    if (browser->IsPopup()) return;
    EmitEvent(kEventLoadingStateChanged, isLoading);
}

void WebviewHandler::OnLoadStart(CefRefPtr<CefBrowser> browser,
                            CefRefPtr<CefFrame> frame,
                            TransitionType transition_type) {
    if (browser->IsPopup()) return;
    if (frame->IsMain()) {
        EmitEvent(kEventLoadStart, frame->GetURL().ToString());
    }
}

void WebviewHandler::OnLoadEnd(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        int httpStatusCode) {
    if (browser->IsPopup()) return;
    if (frame->IsMain()) {
        EmitEvent(kEventLoadEnd, static_cast<int32_t>(httpStatusCode));
    }
}

void WebviewHandler::OnTakeFocus(CefRefPtr<CefBrowser> browser, bool next) {
    CEF_REQUIRE_UI_THREAD();
    if (browser->IsPopup()) return;
    EmitEvent(kEventTakeFocus, next);
}

void WebviewHandler::OnAfterCreated(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();

    if (browser->IsPopup()) return;

    bool should_focus = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        this->browser_ = browser;
        should_focus = (this->is_focused_ && this->host_window_active_);
    }

    if (should_focus) {
        browser->GetHost()->SetFocus(true);
    }

    if (std::find(g_active_handlers.begin(), g_active_handlers.end(), this) == g_active_handlers.end()) {
        g_active_handlers.emplace_back(this);
    }

#ifdef _WIN32
    if (IsUsingGpuSharedTexture() && HasAttachedView() && browser->GetHost()) {
        browser->GetHost()->SendExternalBeginFrame();
    }
#endif

    InvokeBrowserMethod("onBrowserCreated", nullptr);

    // Create the browser-side router for query handling.
    CefMessageRouterConfig config;
    this->message_router_ = CefMessageRouterBrowserSide::Create(config);

    // Register handlers with the router.
    this->message_handler_.reset(new MessageHandler([this](const CefString& request) {
        auto args = std::make_unique<flutter::EncodableValue>(request.ToString());
        InvokeBrowserMethod("onCefQuery", std::move(args));
    }));
    this->message_router_->AddHandler(message_handler_.get(), false);
}

void WebviewHandler::SetUseGpuSharedTexture(bool enabled) {
    std::lock_guard<std::mutex> lock(paint_mutex_);
    use_gpu_shared_texture_ = enabled;
}

bool WebviewHandler::IsUsingGpuSharedTexture() const {
    std::lock_guard<std::mutex> lock(paint_mutex_);
    return use_gpu_shared_texture_;
}

bool WebviewHandler::HasAttachedView() const {
    std::lock_guard<std::mutex> lock(paint_mutex_);
    return texture_handler_ != nullptr;
}

// Returns texture_id
int64_t WebviewHandler::AttachView() {
    int64_t tid = -1;
    bool created = false;
#ifdef _WIN32
    bool should_increment_vsync = false;
#endif
    {
        std::lock_guard<std::mutex> lock(paint_mutex_);
        if (!texture_handler_) {
            texture_handler_ = TextureHandler::Create(use_gpu_shared_texture_);
            created = true;
#ifdef _WIN32
            if (use_gpu_shared_texture_ && !counted_in_vsync_pump_) {
                counted_in_vsync_pump_ = true;
                should_increment_vsync = true;
            }
#endif
        }
        tid = texture_handler_->texture_id();
    }
#ifdef _WIN32
    if (should_increment_vsync) {
        UpdateAttachedGpuViewCount(+1);
    }
#endif
    if (created && GetBrowser()) {
        // Trigger an immediate OSR repaint so the newly created texture buffer
        // receives the current frame even when the page is static and view size
        // has not changed since DeattachView().
        Invalidate();
    }
    return tid;
}

void WebviewHandler::ReleaseTextureHandler() {
    std::shared_ptr<TextureHandler> old_texture;
#ifdef _WIN32
    bool should_decrement_vsync = false;
#endif
    {
        std::lock_guard<std::mutex> lock(paint_mutex_);
        old_texture = std::move(texture_handler_);
#ifdef _WIN32
        if (counted_in_vsync_pump_) {
            counted_in_vsync_pump_ = false;
            should_decrement_vsync = true;
        }
#endif
    }
#ifdef _WIN32
    if (should_decrement_vsync) {
        UpdateAttachedGpuViewCount(-1);
    }
#endif
    if (old_texture) {
        old_texture->Dispose();
    }
}

void WebviewHandler::DeattachView() {
    this->Unfocus();
    ReleaseTextureHandler();
}

void WebviewHandler::Invalidate() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->Invalidate(CefBrowserHost::PaintElementType::PET_VIEW);
#ifdef _WIN32
            if (self->IsUsingGpuSharedTexture()) {
                browser->GetHost()->SendExternalBeginFrame();
            }
#endif
        }
    });
}

void WebviewHandler::StartRenderBenchmark() {
    bench_wall_start_ = std::chrono::steady_clock::now();
    bench_proc_cpu_start_.clear();
#ifdef _WIN32
    bench_proc_cpu_start_ = CaptureProcessGroupSnapshot().cpu_ticks_100ns;
#endif
    bench_started_ = true;

    std::shared_ptr<TextureHandler> texture;
    {
        std::lock_guard<std::mutex> lock(paint_mutex_);
        texture = texture_handler_;
    }
    if (texture) {
        texture->StartBenchmark();
    }
}

flutter::EncodableMap WebviewHandler::StopRenderBenchmark() {
    const auto wall_end = std::chrono::steady_clock::now();

    std::shared_ptr<TextureHandler> texture;
    {
        std::lock_guard<std::mutex> lock(paint_mutex_);
        texture = texture_handler_;
    }

    RenderBenchmarkMetrics metrics;
    if (texture) {
        metrics = texture->StopBenchmark();
    } else if (bench_started_) {
        metrics.duration_ms = std::chrono::duration<double, std::milli>(
            wall_end - bench_wall_start_).count();
    }

    flutter::EncodableMap result;
    result[flutter::EncodableValue("backend")] = flutter::EncodableValue(metrics.backend);
    result[flutter::EncodableValue("durationMs")] = flutter::EncodableValue(metrics.duration_ms);
    result[flutter::EncodableValue("textureWidth")] = flutter::EncodableValue(metrics.width);
    result[flutter::EncodableValue("textureHeight")] = flutter::EncodableValue(metrics.height);
    result[flutter::EncodableValue("paintCount")] = flutter::EncodableValue(metrics.paint_count);
    result[flutter::EncodableValue("consumeCount")] = flutter::EncodableValue(metrics.consume_count);
    result[flutter::EncodableValue("droppedFrames")] = flutter::EncodableValue(metrics.dropped_frames);
    result[flutter::EncodableValue("paintFps")] = flutter::EncodableValue(metrics.paint_fps);
    result[flutter::EncodableValue("consumeFps")] = flutter::EncodableValue(metrics.consume_fps);
    result[flutter::EncodableValue("lockWaitMs")] =
        flutter::EncodableValue(ComputeSeriesStats(std::move(metrics.lock_wait_ms)));
    result[flutter::EncodableValue("paintCopyMs")] =
        flutter::EncodableValue(ComputeSeriesStats(std::move(metrics.paint_copy_ms)));
    result[flutter::EncodableValue("paintTotalMs")] =
        flutter::EncodableValue(ComputeSeriesStats(std::move(metrics.paint_total_ms)));
    result[flutter::EncodableValue("uploadHoldMs")] =
        flutter::EncodableValue(ComputeSeriesStats(std::move(metrics.upload_hold_ms)));

    flutter::EncodableList buckets;
    buckets.reserve(metrics.per_second.size());
    for (const auto& b : metrics.per_second) {
        flutter::EncodableMap bm;
        bm[flutter::EncodableValue("second")] = flutter::EncodableValue(b.second_index + 1);
        bm[flutter::EncodableValue("paintCount")] = flutter::EncodableValue(b.paint_count);
        bm[flutter::EncodableValue("consumeCount")] = flutter::EncodableValue(b.consume_count);
        bm[flutter::EncodableValue("avgLockWaitMs")] = flutter::EncodableValue(
            b.paint_count > 0 ? b.lock_wait_sum_ms / static_cast<double>(b.paint_count) : 0.0);
        bm[flutter::EncodableValue("avgPaintCopyMs")] = flutter::EncodableValue(
            b.paint_count > 0 ? b.paint_copy_sum_ms / static_cast<double>(b.paint_count) : 0.0);
        bm[flutter::EncodableValue("avgPaintTotalMs")] = flutter::EncodableValue(
            b.paint_count > 0 ? b.paint_total_sum_ms / static_cast<double>(b.paint_count) : 0.0);
        bm[flutter::EncodableValue("avgUploadHoldMs")] = flutter::EncodableValue(
            b.upload_hold_count > 0 ? b.upload_hold_sum_ms / static_cast<double>(b.upload_hold_count) : 0.0);
        buckets.push_back(flutter::EncodableValue(std::move(bm)));
    }
    result[flutter::EncodableValue("perSecond")] = flutter::EncodableValue(std::move(buckets));

#ifdef _WIN32
    const auto end_snap = CaptureProcessGroupSnapshot();
    const auto sys_info = QueryDisplaySystemInfo();
    double cpu_total_percent = 0.0;
    double cpu_cores_used = 0.0;
    if (bench_started_) {
        const double wall_sec = std::chrono::duration<double>(wall_end - bench_wall_start_).count();
        if (wall_sec > 0.0) {
            uint64_t delta_ticks_100ns = 0;
            for (const auto& [pid, end_ticks] : end_snap.cpu_ticks_100ns) {
                auto it = bench_proc_cpu_start_.find(pid);
                if (it != bench_proc_cpu_start_.end()) {
                    if (end_ticks >= it->second) {
                        delta_ticks_100ns += (end_ticks - it->second);
                    }
                } else {
                    delta_ticks_100ns += end_ticks;
                }
            }
            const double cpu_sec = static_cast<double>(delta_ticks_100ns) / 10000000.0;
            cpu_cores_used = cpu_sec / wall_sec;
            cpu_total_percent = (cpu_cores_used / static_cast<double>(sys_info.cpu_cores)) * 100.0;
        }
    }

    result[flutter::EncodableValue("processCount")] = flutter::EncodableValue(end_snap.process_count);
    result[flutter::EncodableValue("cpuCores")] = flutter::EncodableValue(sys_info.cpu_cores);
    result[flutter::EncodableValue("cpuPercent")] = flutter::EncodableValue(cpu_total_percent);
    result[flutter::EncodableValue("cpuCoresUsed")] = flutter::EncodableValue(cpu_cores_used);
    result[flutter::EncodableValue("workingSetMb")] = flutter::EncodableValue(end_snap.working_set_mb);
    result[flutter::EncodableValue("privateCommitMb")] = flutter::EncodableValue(end_snap.private_commit_mb);
    result[flutter::EncodableValue("monitorRefreshHz")] = flutter::EncodableValue(sys_info.refresh_hz);
    result[flutter::EncodableValue("monitorWidth")] = flutter::EncodableValue(sys_info.monitor_width);
    result[flutter::EncodableValue("monitorHeight")] = flutter::EncodableValue(sys_info.monitor_height);
    result[flutter::EncodableValue("gpuAdapter")] = flutter::EncodableValue(sys_info.gpu_adapter);
#endif

    bench_started_ = false;
    bench_proc_cpu_start_.clear();
    return result;
}

bool WebviewHandler::DoClose(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();

    if (browser->IsPopup()) {
        return false;
    }

    this->Unfocus();

    g_active_handlers.erase(
        std::remove(g_active_handlers.begin(), g_active_handlers.end(), this),
        g_active_handlers.end());

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        this->browser_ = nullptr;
    }

    if (this->message_router_ && this->message_handler_) {
        this->message_router_->RemoveHandler(message_handler_.get());
    }
    this->message_handler_.reset();
    this->message_router_ = nullptr;

    CefRefPtr<WebviewHandler> self(this);
    PostToPlatformThread([self]() {
        if (self->browser_channel_) {
            self->browser_channel_->SetMethodCallHandler(nullptr);
            self->browser_channel_ = nullptr;
        }
        self->event_sink_.reset();
        self->event_channel_.reset();
        self->ReleaseTextureHandler();
        if (self->onBrowserClose) self->onBrowserClose();
    });

    return false;
}

void WebviewHandler::OnBeforeClose(CefRefPtr<CefBrowser> browser) {
}

void WebviewHandler::OnLoadError(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                ErrorCode errorCode,
                                const CefString& errorText,
                                const CefString& failedUrl) {
    CEF_REQUIRE_UI_THREAD();

    // Don't display an error for downloaded files.
    if (errorCode == ERR_ABORTED)
        return;

    if (frame->IsMain()) {
        EmitEvent(kEventLoadError, flutter::EncodableMap{
            {flutter::EncodableValue("errorCode"), flutter::EncodableValue(static_cast<int32_t>(errorCode))},
            {flutter::EncodableValue("errorText"), flutter::EncodableValue(errorText.ToString())},
            {flutter::EncodableValue("failedUrl"), flutter::EncodableValue(failedUrl.ToString())},
        });
    }
}

void WebviewHandler::CloseAllBrowsers(bool force_close) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, force_close]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->CloseBrowser(force_close);
        }
    });
}

void WebviewHandler::sendScrollEvent(float x,
                                     float y,
                                     float deltaX,
                                     float deltaY,
                                     uint32_t modifiers,
                                     bool is_precise,
                                     cef_wheel_event_phase_t phase) {
    if (!std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(deltaX) || !std::isfinite(deltaY)) {
        return;
    }
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, x, y, deltaX, deltaY, modifiers, is_precise, phase]() {
        auto browser = self->GetBrowser();
        if (!browser || !browser->GetHost()) return;

#if CEF_API_ADDED(15800)
        float view_x = 0.0f;
        float view_y = 0.0f;
        float dpi = 1.0f;
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            view_x = static_cast<float>(self->x_);
            view_y = static_cast<float>(self->y_);
            dpi = self->dpi_ > 0.0f ? self->dpi_ : 1.0f;
        }

        float screen_x = x + view_x;
        float screen_y = y + view_y;
#ifdef _WIN32
        if (HWND hwnd = self->host_hwnd_.load(std::memory_order_acquire)) {
            POINT pt = {
                static_cast<LONG>(std::lround((x + view_x) * dpi)),
                static_cast<LONG>(std::lround((y + view_y) * dpi)),
            };
            if (::ClientToScreen(hwnd, &pt)) {
                screen_x = static_cast<float>(pt.x) / dpi;
                screen_y = static_cast<float>(pt.y) / dpi;
            }
        }
#endif

        constexpr float kChromiumPixelsPerLine = 100.0f / 3.0f;
        float pixels_per_tick_x = 100.0f;
        float pixels_per_tick_y = 100.0f;
#ifdef _WIN32
        UINT scroll_lines = 3;
        if (::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &scroll_lines, 0) &&
            scroll_lines > 0 && scroll_lines != WHEEL_PAGESCROLL) {
            pixels_per_tick_y = static_cast<float>(scroll_lines) * kChromiumPixelsPerLine;
        }
        UINT scroll_chars = 3;
        if (::SystemParametersInfoW(SPI_GETWHEELSCROLLCHARS, 0, &scroll_chars, 0) &&
            scroll_chars > 0) {
            pixels_per_tick_x = static_cast<float>(scroll_chars) * kChromiumPixelsPerLine;
        }
#endif

        CefWheelInputEvent ev;
        constexpr uint32_t kDisallowedWheelModifiers =
            CEF_EVENTFLAG_PRECISION_SCROLLING_DELTA | CEF_EVENTFLAG_SCROLL_BY_PAGE;
        ev.modifiers = modifiers & ~kDisallowedWheelModifiers;
        ev.timestamp = 0;
        ev.x = x;
        ev.y = y;
        ev.screen_x = screen_x;
        ev.screen_y = screen_y;
        ev.delta_x = deltaX;
        ev.delta_y = deltaY;
        ev.wheel_ticks_x = deltaX / pixels_per_tick_x;
        ev.wheel_ticks_y = deltaY / pixels_per_tick_y;
        if (is_precise) {
            ev.delta_units = CEF_GESTURE_SCROLL_PRECISE_PIXEL;
            ev.phase = phase;
        } else {
            ev.delta_units = CEF_GESTURE_SCROLL_PIXEL;
            ev.phase = CEF_WHEEL_PHASE_NONE;
        }
        ev.momentum_phase = CEF_WHEEL_PHASE_NONE;
        ev.rails_mode = 0;
        ev.acceleration_ratio_x = 0.0f;
        ev.acceleration_ratio_y = 0.0f;
        browser->GetHost()->SendWheelEvent(ev);
#else
        (void)is_precise;
        (void)phase;
        CefMouseEvent ev;
        ev.x = static_cast<int>(std::lround(x));
        ev.y = static_cast<int>(std::lround(y));
        ev.modifiers = modifiers;
        browser->GetHost()->SendMouseWheelEvent(
            ev,
            static_cast<int>(std::lround(deltaX)),
            static_cast<int>(std::lround(deltaY)));
#endif
    });
}

void WebviewHandler::changeSize(float a_dpi, int w, int h) {
    bool dpi_changed = false;
    bool size_changed = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (a_dpi > 0 && this->dpi_ != a_dpi) {
            this->dpi_ = a_dpi;
            dpi_changed = true;
        }

        uint32_t next_w = w > 0 ? static_cast<uint32_t>(w) : 1;
        uint32_t next_h = h > 0 ? static_cast<uint32_t>(h) : 1;
        if (this->width_ != next_w || this->height_ != next_h) {
            this->width_ = next_w;
            this->height_ = next_h;
            size_changed = true;
        }
    }

    if (dpi_changed || size_changed) {
        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self, dpi_changed, size_changed]() {
            auto browser = self->GetBrowser();
            if (browser && browser->GetHost()) {
                if (dpi_changed) {
                    browser->GetHost()->NotifyScreenInfoChanged();
                }
                if (size_changed) {
                    browser->GetHost()->WasResized();
                }
            }
        });
    }
}

void WebviewHandler::updateViewOffset(int x, int y) {
    bool changed = false;
    bool has_ime_rect = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        changed = (this->x_ != x || this->y_ != y);
        this->x_ = x;
        this->y_ = y;
        has_ime_rect = this->has_ime_caret_rect_;
    }

    if (changed && has_ime_rect && IsFocused()) {
        CefRefPtr<WebviewHandler> self(this);
        PostToPlatformThread([self]() {
            std::function<void(WebviewHandler*)> global_cb;
            {
                std::lock_guard<std::mutex> lock(g_global_cb_mutex);
                global_cb = g_ime_position_callback;
            }
            if (global_cb) {
                global_cb(self.get());
            }
            if (self->onImePositionChangedCallback) {
                self->onImePositionChangedCallback(self.get());
            }
        });
    }
}

void WebviewHandler::cursorClick(int x, int y, bool up,
                                 CefBrowserHost::MouseButtonType button,
                                 int click_count,
                                 uint32_t modifiers) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, x, y, up, button, click_count, modifiers]() {
        auto browser = self->GetBrowser();
        if (!browser || !browser->GetHost()) return;

        CefMouseEvent ev;
        ev.x = x;
        ev.y = y;
        ev.modifiers = modifiers;

        bool should_drop = false;
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            if (up && self->is_dragging_ && button == CefBrowserHost::MouseButtonType::MBT_LEFT) {
                self->is_dragging_ = false;
                should_drop = true;
            }
        }

        if (should_drop) {
            browser->GetHost()->DragTargetDrop(ev);
            browser->GetHost()->DragSourceEndedAt(x, y, DRAG_OPERATION_EVERY);
            browser->GetHost()->DragSourceSystemDragEnded();
        } else {
            browser->GetHost()->SendMouseClickEvent(ev, button, up, click_count);
        }
    });
}

void WebviewHandler::cursorMove(int x, int y, bool dragging, uint32_t modifiers, bool mouse_leave) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, x, y, dragging, modifiers, mouse_leave]() {
        auto browser = self->GetBrowser();
        if (!browser || !browser->GetHost()) return;

        CefMouseEvent ev;
        ev.x = x;
        ev.y = y;
        ev.modifiers = modifiers;

        bool in_drag = false;
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            in_drag = self->is_dragging_;
        }

        if (in_drag && dragging && !mouse_leave) {
            browser->GetHost()->DragTargetDragOver(ev, DRAG_OPERATION_EVERY);
        } else {
            browser->GetHost()->SendMouseMoveEvent(ev, mouse_leave);
        }
    });
}

void WebviewHandler::cancelDragging() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        bool was_dragging = false;
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            was_dragging = self->is_dragging_;
            self->is_dragging_ = false;
        }

        if (was_dragging && browser && browser->GetHost()) {
            browser->GetHost()->DragTargetDragLeave();
            browser->GetHost()->DragSourceSystemDragEnded();
        }
    });
}

bool WebviewHandler::StartDragging(CefRefPtr<CefBrowser> browser,
                                  CefRefPtr<CefDragData> drag_data,
                                  DragOperationsMask allowed_ops,
                                  int x,
                                  int y) {
    CEF_REQUIRE_UI_THREAD();
    if (!IsAllowDragging()) return false;
    if (!browser || !browser->GetHost()) return false;

    CefMouseEvent ev;
    ev.x = x;
    ev.y = y;
    ev.modifiers = EVENTFLAG_LEFT_MOUSE_BUTTON;
    browser->GetHost()->DragTargetDragEnter(drag_data, ev, allowed_ops);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        is_dragging_ = true;
    }
    return true;
}

void WebviewHandler::OnScrollOffsetChanged(CefRefPtr<CefBrowser> browser,
                                        double x,
                                        double y) {
    if (!scroll_offset_tracking_enabled_.load(std::memory_order_relaxed)) {
        return;
    }
    EmitEvent(kEventScrollOffsetChanged, flutter::EncodableMap{
        {flutter::EncodableValue("x"), flutter::EncodableValue(x)},
        {flutter::EncodableValue("y"), flutter::EncodableValue(y)},
    });
}

void WebviewHandler::OnImeCompositionRangeChanged(CefRefPtr<CefBrowser> browser,
                                  const CefRange& selection_range,
                                  const CefRenderHandler::RectList& character_bounds) {
    CEF_REQUIRE_UI_THREAD();

    if (!character_bounds.empty()) {
        auto firstCharacter = character_bounds.front();
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            ime_caret_rect_ = firstCharacter;
            has_ime_caret_rect_ = true;
        }

        CefRefPtr<WebviewHandler> self(this);
        PostToPlatformThread([self]() {
            std::function<void(WebviewHandler*)> global_cb;
            {
                std::lock_guard<std::mutex> lock(g_global_cb_mutex);
                global_cb = g_ime_position_callback;
            }
            if (global_cb) {
                global_cb(self.get());
            }
            if (self->onImePositionChangedCallback) {
                self->onImePositionChangedCallback(self.get());
            }
        });

        EmitEvent(kEventIMEComposionPositionChanged, flutter::EncodableMap{
            {flutter::EncodableValue("x"), flutter::EncodableValue(static_cast<int32_t>(firstCharacter.x))},
            {flutter::EncodableValue("y"), flutter::EncodableValue(static_cast<int32_t>(firstCharacter.y + firstCharacter.height))},
            {flutter::EncodableValue("width"), flutter::EncodableValue(static_cast<int32_t>(firstCharacter.width))},
            {flutter::EncodableValue("height"), flutter::EncodableValue(static_cast<int32_t>(firstCharacter.height))},
        });
    }
}

void WebviewHandler::OnVirtualKeyboardRequested(CefRefPtr<CefBrowser> browser,
                                                TextInputMode input_mode) {
    CEF_REQUIRE_UI_THREAD();
    if (browser->IsPopup()) return;
    bool editable = (input_mode != CEF_TEXT_INPUT_MODE_NONE);
    EmitEvent(kEventTextInputModeChanged, editable);
}

void WebviewHandler::sendKeyEvent(CefKeyEvent ev) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, ev]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->SendKeyEvent(ev);
        }
    });
}

void WebviewHandler::ImeSetComposition(const CefString& text,
                                       const std::vector<CefCompositionUnderline>& underlines,
                                       const CefRange& replacement_range,
                                       const CefRange& selection_range) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, text, underlines, replacement_range, selection_range]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->ImeSetComposition(text, underlines, replacement_range, selection_range);
        }
    });
}

void WebviewHandler::ImeCommitText(const CefString& text,
                                   const CefRange& replacement_range,
                                   int relative_cursor_pos) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, text, replacement_range, relative_cursor_pos]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->ImeCommitText(text, replacement_range, relative_cursor_pos);
        }
    });
}

void WebviewHandler::ImeFinishComposingText(bool keep_selection) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, keep_selection]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->ImeFinishComposingText(keep_selection);
        }
    });
}

void WebviewHandler::ImeCancelComposition() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetHost()) {
            browser->GetHost()->ImeCancelComposition();
        }
    });
}

void WebviewHandler::loadUrl(std::string url) {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, url = std::move(url)]() {
        auto browser = self->GetBrowser();
        if (browser && browser->GetMainFrame()) {
            browser->GetMainFrame()->LoadURL(url);
        }
    });
}

std::string WebviewHandler::getUrl() {
    auto browser = GetBrowser();
    if (browser && browser->GetMainFrame()) {
        return browser->GetMainFrame()->GetURL();
    }
    return "";
}

bool WebviewHandler::canGoForward() {
    auto browser = GetBrowser();
    return browser ? browser->CanGoForward() : false;
}

void WebviewHandler::goForward() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (browser) browser->GoForward();
    });
}

bool WebviewHandler::canGoBack() {
    auto browser = GetBrowser();
    return browser ? browser->CanGoBack() : false;
}

void WebviewHandler::goBack() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (browser) browser->GoBack();
    });
}

void WebviewHandler::reload() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (browser) browser->Reload();
    });
}

void WebviewHandler::stopLoad() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (browser) browser->StopLoad();
    });
}

void WebviewHandler::openDevTools() {
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self]() {
        auto browser = self->GetBrowser();
        if (!browser || !browser->GetHost()) return;

        CefWindowInfo windowInfo;
#ifdef _WIN32
        windowInfo.SetAsPopup(nullptr, "DevTools");
#endif
        browser->GetHost()->ShowDevTools(windowInfo, self, CefBrowserSettings(), CefPoint());
    });
}

void WebviewHandler::GetViewRect(CefRefPtr<CefBrowser> browser, CefRect& rect) {
    CEF_REQUIRE_UI_THREAD();

    std::lock_guard<std::mutex> lock(state_mutex_);
    rect.x = rect.y = 0;
    rect.width = width_ < 1 ? 1 : static_cast<int>(width_);
    rect.height = height_ < 1 ? 1 : static_cast<int>(height_);
}

void WebviewHandler::PrintToPDF(std::string path, const CefPdfPrintSettings& settings, std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
    auto shared_result = std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>>(std::move(result));
    CefRefPtr<WebviewHandler> self(this);
    PostToCefUiThread([self, path = std::move(path), settings, shared_result]() {
        auto browser = self->GetBrowser();
        if (!browser || !browser->GetHost()) {
            PostToPlatformThread([shared_result]() {
                if (shared_result) shared_result->Error("browser not ready yet");
            });
            return;
        }
        CefRefPtr<CustomPdfPrintCallback> callback = new CustomPdfPrintCallback(shared_result);
        browser->GetHost()->PrintToPDF(path, settings, callback);
    });
}

bool WebviewHandler::GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& screen_info) {
    CEF_REQUIRE_UI_THREAD();

    float dpi = 1.0f;
    int view_w = 1;
    int view_h = 1;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        dpi = this->dpi_ > 0.0f ? this->dpi_ : 1.0f;
        view_w = width_ < 1 ? 1 : static_cast<int>(width_);
        view_h = height_ < 1 ? 1 : static_cast<int>(height_);
    }

    screen_info.device_scale_factor = dpi;
    screen_info.depth = 32;
    screen_info.depth_per_component = 8;
    screen_info.is_monochrome = false;
    screen_info.rect = CefRect(0, 0, view_w, view_h);
    screen_info.available_rect = screen_info.rect;

#ifdef _WIN32
    HWND hwnd = host_hwnd_.load(std::memory_order_acquire);
    HMONITOR monitor = ::MonitorFromWindow(
        hwnd ? hwnd : ::GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (monitor && ::GetMonitorInfoW(monitor, &mi)) {
        auto to_dip_rect = [dpi](const RECT& r) -> CefRect {
            const int x = static_cast<int>(std::floor(static_cast<double>(r.left) / dpi));
            const int y = static_cast<int>(std::floor(static_cast<double>(r.top) / dpi));
            const int w = std::max(1, static_cast<int>(std::round(static_cast<double>(r.right - r.left) / dpi)));
            const int h = std::max(1, static_cast<int>(std::round(static_cast<double>(r.bottom - r.top) / dpi)));
            return CefRect(x, y, w, h);
        };
        screen_info.rect = to_dip_rect(mi.rcMonitor);
        screen_info.available_rect = to_dip_rect(mi.rcWork);
    }
#endif

    return true;
}

void WebviewHandler::OnPaint(CefRefPtr<CefBrowser> browser, CefRenderHandler::PaintElementType type,
                            const CefRenderHandler::RectList& dirtyRects, const void* buffer, int w, int h) {
    CEF_REQUIRE_UI_THREAD();

    if (type != PET_VIEW) {
        return;
    }

    std::shared_ptr<TextureHandler> texture;
    {
        std::lock_guard<std::mutex> lock(paint_mutex_);
        texture = texture_handler_;
    }
    if (texture) {
        texture->OnPaint(type, dirtyRects, buffer, w, h);
    }
}

void WebviewHandler::OnAcceleratedPaint(CefRefPtr<CefBrowser> browser,
                                        CefRenderHandler::PaintElementType type,
                                        const CefRenderHandler::RectList& dirtyRects,
                                        const CefAcceleratedPaintInfo& info) {
    CEF_REQUIRE_UI_THREAD();

    if (type != PET_VIEW) {
        return;
    }

    std::shared_ptr<TextureHandler> texture;
    {
        std::lock_guard<std::mutex> lock(paint_mutex_);
        texture = texture_handler_;
    }
    if (texture) {
        if (texture->OnAcceleratedPaint(type, dirtyRects, info)) {
#ifdef _WIN32
            NotifyAcceleratedPaintCompleted();
#endif
        }
    }
}

void WebviewHandler::HandleMethodCall(
        const flutter::MethodCall<flutter::EncodableValue>& method_call,
        std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {

    const auto& method = method_call.method_name();

    // Focus/unfocus/allowShortcutZoom/view attachment can be updated even before browser_ is created.
    if (method == "focus") {
        this->Focus();
        result->Success();
        return;
    }
    if (method == "unfocus") {
        this->Unfocus();
        result->Success();
        return;
    }
    if (method == "setAllowShortcutZoom") {
        if (const auto* allow = std::get_if<bool>(method_call.arguments())) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            allow_shortcut_zoom_ = *allow;
        }
        result->Success();
        return;
    }
    if (method == "setAllowDragging") {
        if (const auto* allow = std::get_if<bool>(method_call.arguments())) {
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                allow_dragging_ = *allow;
            }
            if (!*allow) {
                this->cancelDragging();
            }
        }
        result->Success();
        return;
    }
    if (method == "setScrollOffsetTrackingEnabled") {
        if (const auto* enabled = std::get_if<bool>(method_call.arguments())) {
            scroll_offset_tracking_enabled_.store(*enabled, std::memory_order_relaxed);
        }
        result->Success();
        return;
    }
    if (method == "attachView") {
        result->Success(flutter::EncodableValue(this->AttachView()));
        return;
    }
    if (method == "deattachView") {
        this->DeattachView();
        result->Success();
        return;
    }

    auto browser = GetBrowser();
    if (!browser) {
        result->Error("browser not ready yet");
        return;
    }

    if (method == "loadUrl") {
        if (const auto* url = std::get_if<std::string>(method_call.arguments())) {
            this->loadUrl(*url);
            result->Success();
        } else {
            result->Error("url is required");
        }
    }
    else if (method == "getUrl") {
        auto shared_result = std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>>(std::move(result));
        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self, shared_result]() {
            std::string url = self->getUrl();
            PostToPlatformThread([shared_result, url = std::move(url)]() {
                if (shared_result) shared_result->Success(flutter::EncodableValue(url));
            });
        });
    }
    else if (method == "setSize") {
        auto tuple = GetPointAnDPIFromArgs(method_call.arguments());
        if (tuple) {
            const auto [dpi, width, height, x, y] = tuple.value();
            this->changeSize(
                static_cast<float>(dpi),
                static_cast<int>(width),
                static_cast<int>(height)
            );
            this->updateViewOffset(static_cast<int>(x), static_cast<int>(y));
        }

        result->Success();
    }
    else if (method == "cursorClickDown") {
        const auto click = GetMouseClickFromArgs(method_call.arguments());
        if (click) {
            this->cursorClick(click->x, click->y, false, click->button, click->click_count, click->modifiers);
        }
        result->Success();
    }
    else if (method == "cursorClickUp") {
        const auto click = GetMouseClickFromArgs(method_call.arguments());
        if (click) {
            this->cursorClick(click->x, click->y, true, click->button, click->click_count, click->modifiers);
        }
        result->Success();
    }
    else if (method == "cursorMove") {
        const auto move = GetMouseMoveFromArgs(method_call.arguments(), false);
        if (move) {
            this->cursorMove(move->x, move->y, false, move->modifiers, false);
        }
        result->Success();
    }
    else if (method == "cursorDragging") {
        const auto move = GetMouseMoveFromArgs(method_call.arguments(), true);
        if (move) {
            this->cursorMove(move->x, move->y, true, move->modifiers, false);
        }
        result->Success();
    }
    else if (method == "cursorLeave") {
        const auto move = GetMouseMoveFromArgs(method_call.arguments(), false);
        if (move) {
            this->cursorMove(move->x, move->y, false, move->modifiers, true);
        }
        result->Success();
    }
    else if (method == "cursorCancel") {
        this->cancelDragging();
        result->Success();
    }
    else if (method == "setScrollDelta") {
        const auto scroll = GetScrollFromArgs(method_call.arguments());
        if (scroll) {
            this->sendScrollEvent(scroll->x,
                                  scroll->y,
                                  scroll->dx,
                                  scroll->dy,
                                  scroll->modifiers,
                                  scroll->is_precise,
                                  scroll->phase);
        }
        result->Success();
    }
    else if (method == "setZoomLevel") {
        if (const auto* level = std::get_if<double>(method_call.arguments())) {
            double zoom = *level;
            CefRefPtr<WebviewHandler> self(this);
            PostToCefUiThread([self, zoom]() {
                auto b = self->GetBrowser();
                if (b && b->GetHost()) b->GetHost()->SetZoomLevel(zoom);
            });
        }
        result->Success();
    }
    else if (method == "getZoomLevel") {
        auto shared_result = std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>>(std::move(result));
        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self, shared_result]() {
            double zoom = 0.0;
            auto b = self->GetBrowser();
            if (b && b->GetHost()) {
                zoom = b->GetHost()->GetZoomLevel();
            }
            PostToPlatformThread([shared_result, zoom]() {
                if (shared_result) shared_result->Success(flutter::EncodableValue(zoom));
            });
        });
    }
    else if (method == "imeSetComposition") {
        if (const auto* text = std::get_if<std::string>(method_call.arguments())) {
            CefString cTextStr(*text);
            std::vector<CefCompositionUnderline> underlines;
            CefCompositionUnderline underline;
            underline.range.from = 0;
            underline.range.to = static_cast<int>(cTextStr.length());
            underline.color = kColorUnderline;
            underline.background_color = kColorBgColor;
            underline.thick = 0;
            underline.style = CEF_CUS_DOT;
            underlines.push_back(underline);

            auto selection_end = static_cast<int>(cTextStr.length());
            this->ImeSetComposition(cTextStr, underlines, CefRange(UINT32_MAX, UINT32_MAX),
                                    CefRange(selection_end, selection_end));
        }
        result->Success();
    }
    else if (method == "imeCommitText") {
        if (const auto* text = std::get_if<std::string>(method_call.arguments())) {
            this->ImeCommitText(CefString(*text), CefRange(UINT32_MAX, UINT32_MAX), 0);
        }
        result->Success();
    }
    else if (method == "imeFinishComposingText") {
        this->ImeFinishComposingText(false);
        result->Success();
    }
    else if (method == "imeCancelComposition") {
        this->ImeCancelComposition();
        result->Success();
    }
    else if (method == "goForward") {
        this->goForward();
        result->Success();
    }
    else if (method == "canGoForward") {
        auto shared_result = std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>>(std::move(result));
        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self, shared_result]() {
            bool can = self->canGoForward();
            PostToPlatformThread([shared_result, can]() {
                if (shared_result) shared_result->Success(flutter::EncodableValue(can));
            });
        });
    }
    else if (method == "goBack") {
        this->goBack();
        result->Success();
    }
    else if (method == "canGoBack") {
        auto shared_result = std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>>(std::move(result));
        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self, shared_result]() {
            bool can = self->canGoBack();
            PostToPlatformThread([shared_result, can]() {
                if (shared_result) shared_result->Success(flutter::EncodableValue(can));
            });
        });
    }
    else if (method == "stopLoad") {
        this->stopLoad();
        result->Success();
    }
    else if (method == "reload") {
        this->reload();
        result->Success();
    }
    else if (method == "openDevTools") {
        this->openDevTools();
        result->Success();
    }
    else if (method == "evaluateJavaScript") {
        auto msg = async_channel_message::EvaluateJavaScript::CreateCefProcessMessage(method_call.arguments());
        if (!msg) {
            result->Error(kErrorInvalidArguments);
            return;
        }

        CefRefPtr<WebviewHandler> self(this);
        PostToCefUiThread([self, msg]() {
            auto b = self->GetBrowser();
            if (b && b->GetMainFrame()) {
                b->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
            }
        });
        result->Success();
    }
    else if (method == "printToPDF") {
        const flutter::EncodableMap* m = std::get_if<flutter::EncodableMap>(method_call.arguments());

        auto filepath = util::GetStringFromMap(m, "path");
        if (!filepath) {
            result->Error("path is required");
            return;
        }

        CefPdfPrintSettings printSettings = CefPdfPrintSettings{};

        auto backgrounds_enabled = util::GetBoolFromMap(m, "backgroundsEnabled");
        if (backgrounds_enabled) {
            printSettings.print_background = *backgrounds_enabled;
        }

        // Dart API specifies pageWidth/pageHeight in microns, whereas CEF 128+
        // CefPdfPrintSettings.paper_width/paper_height are in inches.
        constexpr double kMicronsPerInch = 25400.0;
        auto page_width = util::GetIntFromMap(m, "pageWidth");
        auto page_height = util::GetIntFromMap(m, "pageHeight");
        if (page_width && page_height && *page_width > 0 && *page_height > 0) {
            printSettings.paper_width = static_cast<double>(*page_width) / kMicronsPerInch;
            printSettings.paper_height = static_cast<double>(*page_height) / kMicronsPerInch;
        }

        this->PrintToPDF(*filepath, printSettings, std::move(result));
    }
    else if (method == "invalidate") {
        this->Invalidate();
        result->Success();
    }
    else if (method == "startRenderBenchmark") {
        this->StartRenderBenchmark();
        result->Success();
    }
    else if (method == "stopRenderBenchmark") {
        result->Success(flutter::EncodableValue(this->StopRenderBenchmark()));
    }
    else if (method == "dispose") {
        this->Unfocus();
        this->CloseAllBrowsers(false);
        result->Success();
    }
    else {
        result->NotImplemented();
    }
}

bool WebviewHandler::OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                              CefRefPtr<CefFrame> frame,
                                              CefProcessId source_process,
                                              CefRefPtr<CefProcessMessage> message) {
    CEF_REQUIRE_UI_THREAD();

    auto message_name = message->GetName();
    if (message_name == ipc::EvaluateJavaScriptResponse) {
        auto v = async_channel_message::EvaluateJavaScript::CreateFlutterChannelMessage(message);
        this->EmitAsyncChannelMessage(v);
        return true;
    }

    if (this->message_router_) {
        return this->message_router_->OnProcessMessageReceived(browser, frame, source_process, message);
    }
    return false;
}

void WebviewHandler::OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser,
                                               TerminationStatus status,
                                               int error_code,
                                               const CefString& error_string) {
    CEF_REQUIRE_UI_THREAD();

    if (this->message_router_) {
        this->message_router_->OnRenderProcessTerminated(browser);
    }
}

bool WebviewHandler::OnBeforeBrowse(CefRefPtr<CefBrowser> browser,
                                    CefRefPtr<CefFrame> frame,
                                    CefRefPtr<CefRequest> request,
                                    bool user_gesture,
                                    bool is_redirect) {
    CEF_REQUIRE_UI_THREAD();

    if (this->message_router_) {
        this->message_router_->OnBeforeBrowse(browser, frame);
    }
    return false;
}
