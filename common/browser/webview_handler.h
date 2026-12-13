// Copyright (c) 2013 The Chromium Embedded Framework Authors. All rights
// reserved. Use of this source code is governed by a BSD-style license that
// can be found in the LICENSE file.

#ifndef COMMON_BROWSER_WEBVIEW_HANDLER_H_
#define COMMON_BROWSER_WEBVIEW_HANDLER_H_
#pragma once

#include "include/cef_client.h"
#include "include/cef_focus_handler.h"
#include "include/wrapper/cef_message_router.h"
#include "texture_handler.h"
#include <flutter/method_channel.h>
#include <flutter/standard_method_codec.h>
#include <flutter/binary_messenger.h>
#include <flutter/event_channel.h>
#include <flutter/method_result.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace
{

constexpr auto kEventType = "type";
constexpr auto kEventValue = "value";

constexpr auto kEventTitleChanged = "titleChanged";
constexpr auto kEventURLChanged = "urlChanged";
constexpr auto kEventCursorChanged = "cursorChanged";
constexpr auto kEventLoadingProgressChanged = "loadingProgressChanged";
constexpr auto kEventScrollOffsetChanged = "scrollOffsetChanged";
constexpr auto kEventLoadingStateChanged = "loadingStateChanged";
constexpr auto kEventLoadStart = "loadStart";
constexpr auto kEventLoadEnd = "loadEnd";
constexpr auto kEventLoadError = "loadError";
constexpr auto kEventIMEComposionPositionChanged = "imeComposionPositionChanged";
constexpr auto kEventAsyncChannelMessage = "asyncChannelMessage";
constexpr auto kEventTakeFocus = "takeFocus";
constexpr auto kEventTextInputModeChanged = "textInputModeChanged";

constexpr auto kErrorInvalidArguments = "InvalidArguments";

}

class WebviewHandler : public CefClient,
public CefDisplayHandler,
public CefFocusHandler,
public CefLifeSpanHandler,
public CefLoadHandler,
public CefRenderHandler,
public CefRequestHandler {
public:
    using PlatformTaskRunner = std::function<void(std::function<void()>)>;

    std::function<void()> onBrowserClose;
    std::function<void(WebviewHandler* handler)> onImePositionChangedCallback;
    std::function<void(WebviewHandler* handler)> onFocusLostCallback;

    explicit WebviewHandler(flutter::BinaryMessenger* messenger, int browser_id, float dpi);
    ~WebviewHandler();

    static void SetPlatformTaskRunner(PlatformTaskRunner runner);
    static void PostToPlatformThread(std::function<void()> task);
    static void PostToCefUiThread(std::function<void()> task);

    // CefClient methods:
    virtual CefRefPtr<CefDisplayHandler> GetDisplayHandler() override {
        return this;
    }
    virtual CefRefPtr<CefFocusHandler> GetFocusHandler() override {
        return this;
    }
    virtual CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override {
        return this;
    }
    virtual CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    virtual CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    virtual CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
    virtual bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                          CefRefPtr<CefFrame> frame,
                                          CefProcessId source_process,
                                          CefRefPtr<CefProcessMessage> message) override;

    // CefDisplayHandler methods:
    virtual void OnTitleChange(CefRefPtr<CefBrowser> browser,
                               const CefString& title) override;
    virtual void OnAddressChange(CefRefPtr<CefBrowser> browser,
                                 CefRefPtr<CefFrame> frame,
                                 const CefString& url) override;
    virtual bool OnCursorChange(CefRefPtr<CefBrowser> browser,
                                CefCursorHandle cursor,
                                cef_cursor_type_t type,
                                const CefCursorInfo& custom_cursor_info) override;
    virtual void OnLoadingProgressChange(CefRefPtr<CefBrowser> browser,
                                       double progress) override;

    virtual void OnLoadingStateChange(CefRefPtr<CefBrowser> browser,
                                      bool isLoading,
                                      bool canGoBack,
                                      bool canGoForward) override;
    virtual void OnLoadStart(CefRefPtr<CefBrowser> browser,
                             CefRefPtr<CefFrame> frame,
                             TransitionType transition_type) override;

    virtual void OnLoadEnd(CefRefPtr<CefBrowser> browser,
                           CefRefPtr<CefFrame> frame,
                           int httpStatusCode) override;

    // CefFocusHandler methods:
    virtual void OnTakeFocus(CefRefPtr<CefBrowser> browser, bool next) override;

    // CefLifeSpanHandler methods:
    virtual void OnAfterCreated(CefRefPtr<CefBrowser> browser) override;
    virtual bool DoClose(CefRefPtr<CefBrowser> browser) override;
    virtual void OnBeforeClose(CefRefPtr<CefBrowser> browser) override;

    // CefLoadHandler methods:
    virtual void OnLoadError(CefRefPtr<CefBrowser> browser,
                             CefRefPtr<CefFrame> frame,
                             ErrorCode errorCode,
                             const CefString& errorText,
                             const CefString& failedUrl) override;

    // CefRenderHandler methods:
    virtual void GetViewRect(CefRefPtr<CefBrowser> browser, CefRect& rect) override;
    virtual void OnPaint(CefRefPtr<CefBrowser> browser, PaintElementType type, const RectList& dirtyRects, const void* buffer, int width, int height) override;
    virtual void OnAcceleratedPaint(CefRefPtr<CefBrowser> browser,
                                    PaintElementType type,
                                    const RectList& dirtyRects,
                                    const CefAcceleratedPaintInfo& info) override;
    virtual bool GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& screen_info) override;
    virtual bool StartDragging(CefRefPtr<CefBrowser> browser,
                               CefRefPtr<CefDragData> drag_data,
                               DragOperationsMask allowed_ops,
                               int x,
                               int y) override;
    virtual void OnScrollOffsetChanged(CefRefPtr<CefBrowser> browser,
                                       double x,
                                       double y) override;
    virtual void OnImeCompositionRangeChanged(CefRefPtr<CefBrowser> browser,
                                              const CefRange& selection_range,
                                              const CefRenderHandler::RectList& character_bounds) override;
    virtual void OnVirtualKeyboardRequested(CefRefPtr<CefBrowser> browser,
                                            TextInputMode input_mode) override;

    // CefRequestHandler methods:
    bool OnBeforeBrowse(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        CefRefPtr<CefRequest> request,
                        bool user_gesture,
                        bool is_redirect) override;
    void OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser,
                                   TerminationStatus status,
                                   int error_code,
                                   const CefString& error_string) override;

    // Request that all existing browser windows close.
    void CloseAllBrowsers(bool force_close);

    void sendScrollEvent(float x,
                         float y,
                         float deltaX,
                         float deltaY,
                         uint32_t modifiers = 0,
                         bool is_precise = false,
                         cef_wheel_event_phase_t phase = CEF_WHEEL_PHASE_NONE);
    void changeSize(float a_dpi, int width, int height);
    void updateViewOffset(int x, int y);
    void cursorClick(int x, int y, bool up,
                     CefBrowserHost::MouseButtonType button = CefBrowserHost::MouseButtonType::MBT_LEFT,
                     int click_count = 1,
                     uint32_t modifiers = EVENTFLAG_LEFT_MOUSE_BUTTON);
    void cursorMove(int x, int y, bool dragging, uint32_t modifiers = 0, bool mouse_leave = false);
    void cancelDragging();
    void sendKeyEvent(CefKeyEvent ev);
    void loadUrl(std::string url);
    std::string getUrl();
    bool canGoForward();
    void goForward();
    bool canGoBack();
    void goBack();
    void reload();
    void stopLoad();
    void openDevTools();

    void ImeSetComposition(const CefString& text,
                           const std::vector<CefCompositionUnderline>& underlines,
                           const CefRange& replacement_range,
                           const CefRange& selection_range);
    void ImeCommitText(const CefString& text,
                       const CefRange& replacement_range,
                       int relative_cursor_pos);
    void ImeFinishComposingText(bool keep_selection);
    void ImeCancelComposition();

    void PrintToPDF(std::string path, const CefPdfPrintSettings& settings, std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

    // Returns texture_id
    int64_t AttachView();
    void DeattachView();
    void Invalidate();
    void SetUseGpuSharedTexture(bool enabled);
    bool IsUsingGpuSharedTexture() const;
    bool HasAttachedView() const;
#ifdef _WIN32
    void SetHostHwnd(HWND hwnd) { host_hwnd_.store(hwnd, std::memory_order_release); }
    static void StartExternalBeginFramePump(int fallback_fps = 60);
    static void StopExternalBeginFramePump();
    static void NotifyAcceleratedPaintCompleted();
#endif

    void StartRenderBenchmark();
    flutter::EncodableMap StopRenderBenchmark();

    // Host window focus/activation synchronization
    void OnHostWindowActiveChanged(bool active);

    // Accessors for platform layer
    CefRefPtr<CefBrowser> GetBrowser() const;
    bool IsFocused() const;
    bool IsAllowShortcutZoom() const;
    bool IsAllowDragging() const;
    bool HasImeCaretRect() const;
    CefRect GetImeCaretRectInDevicePixels() const;

    static CefRefPtr<WebviewHandler> CurrentFocusedHandler();
    static CefRefPtr<CefBrowser> CurrentFocusedBrowser();
    static void NotifyHostWindowActiveChanged(bool active);
    static void NotifyDisplayRefreshRateChanged(int fps);
    static void SetGlobalImePositionCallback(std::function<void(WebviewHandler*)> cb);
    static void SetGlobalFocusLostCallback(std::function<void(WebviewHandler*)> cb);

private:
    mutable std::mutex state_mutex_;
    uint32_t width_ = 1;
    uint32_t height_ = 1;
    int x_ = 0;
    int y_ = 0;
    float dpi_ = 1.0f;
    bool is_dragging_ = false;
    bool is_focused_ = false;
    bool host_window_active_ = true;
    bool allow_shortcut_zoom_ = false;
    bool allow_dragging_ = true;
    bool has_ime_caret_rect_ = false;
    CefRect ime_caret_rect_ = CefRect();

    mutable std::mutex paint_mutex_;
    std::shared_ptr<TextureHandler> texture_handler_;
    bool use_gpu_shared_texture_ = false;
#ifdef _WIN32
    bool counted_in_vsync_pump_ = false;
#endif
    std::atomic<bool> scroll_offset_tracking_enabled_{false};
#ifdef _WIN32
    std::atomic<HWND> host_hwnd_{nullptr};
#endif

    std::chrono::steady_clock::time_point bench_wall_start_{};
    std::unordered_map<uint32_t, uint64_t> bench_proc_cpu_start_;
    bool bench_started_ = false;

    CefRefPtr<CefBrowser> browser_;
    std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> browser_channel_;
    std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> event_sink_;
    std::unique_ptr<flutter::EventChannel<flutter::EncodableValue>> event_channel_;

    // Handles the browser side of query routing.
    CefRefPtr<CefMessageRouterBrowserSide> message_router_;
    std::unique_ptr<CefMessageRouterBrowserSide::Handler> message_handler_;

    void Focus();
    void Unfocus();
    void ClearBrowserFocusState();
    void ReleaseTextureHandler();

    void HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue> &method_call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

    template <typename T>
    void EmitEvent(const std::string& eventType, const T& value) {
        const auto event = flutter::EncodableValue(flutter::EncodableMap{
            {flutter::EncodableValue(kEventType), flutter::EncodableValue(eventType)},
            {flutter::EncodableValue(kEventValue), flutter::EncodableValue(value)},
        });
        EmitRawEvent(event);
    }

    void EmitRawEvent(flutter::EncodableValue event);
    void EmitAsyncChannelMessage(const flutter::EncodableValue& value);
    void InvokeBrowserMethod(const std::string& method,
                             std::unique_ptr<flutter::EncodableValue> args);

    // Include the default reference counting implementation.
    IMPLEMENT_REFCOUNTING(WebviewHandler);
};

#endif  // COMMON_BROWSER_WEBVIEW_HANDLER_H_
