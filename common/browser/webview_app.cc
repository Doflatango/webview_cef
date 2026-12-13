// Copyright (c) 2013 The Chromium Embedded Framework Authors. All rights
// reserved. Use of this source code is governed by a BSD-style license that
// can be found in the LICENSE file.

#include "webview_app.h"
#include "webview_handler.h"

#include <algorithm>
#include <string>

#include "include/cef_browser.h"
#include "include/cef_command_line.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_helpers.h"

namespace {

// When using the Views framework this object provides the delegate
// implementation for the CefWindow that hosts the Views-based browser.
class SimpleWindowDelegate : public CefWindowDelegate {
public:
    explicit SimpleWindowDelegate(CefRefPtr<CefBrowserView> browser_view)
    : browser_view_(browser_view) {}
    
    void OnWindowCreated(CefRefPtr<CefWindow> window) override {
        // Add the browser view and show the window.
        window->AddChildView(browser_view_);
        window->Show();
        
        // Give keyboard focus to the browser view.
        browser_view_->RequestFocus();
    }
    
    void OnWindowDestroyed(CefRefPtr<CefWindow> window) override {
        browser_view_ = nullptr;
    }
    
    bool CanClose(CefRefPtr<CefWindow> window) override {
        // Allow the window to close if the browser says it's OK.
        CefRefPtr<CefBrowser> browser = browser_view_->GetBrowser();
        if (browser)
            return browser->GetHost()->TryCloseBrowser();
        return true;
    }
    
    CefSize GetPreferredSize(CefRefPtr<CefView> view) override {
        return CefSize(1280, 720);
    }
    
private:
    CefRefPtr<CefBrowserView> browser_view_;
    
    IMPLEMENT_REFCOUNTING(SimpleWindowDelegate);
    DISALLOW_COPY_AND_ASSIGN(SimpleWindowDelegate);
};

class SimpleBrowserViewDelegate : public CefBrowserViewDelegate {
public:
    SimpleBrowserViewDelegate() {}
    
    bool OnPopupBrowserViewCreated(CefRefPtr<CefBrowserView> browser_view,
                                   CefRefPtr<CefBrowserView> popup_browser_view,
                                   bool is_devtools) override {
        // Create a new top-level Window for the popup. It will show itself after
        // creation.
        CefWindow::CreateTopLevelWindow(
                                        new SimpleWindowDelegate(popup_browser_view));
        
        // We created the Window.
        return true;
    }
    
private:
    IMPLEMENT_REFCOUNTING(SimpleBrowserViewDelegate);
    DISALLOW_COPY_AND_ASSIGN(SimpleBrowserViewDelegate);
};

}  // namespace

WebviewApp::WebviewApp(std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> plugin_channel)
    : plugin_channel_(std::move(plugin_channel)) {}

void WebviewApp::OnContextInitialized() {
    CEF_REQUIRE_UI_THREAD();
    CefRefPtr<WebviewApp> self(this);
    WebviewHandler::PostToPlatformThread([self]() {
        if (self->plugin_channel_) {
            self->plugin_channel_->InvokeMethod("onCEFInitialized", nullptr);
        }
    });
}

#ifdef _WIN32
int QueryMonitorRefreshRate(HWND hwnd) {
    HMONITOR monitor = ::MonitorFromWindow(
        hwnd ? hwnd : ::GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!::GetMonitorInfoW(monitor, &mi)) {
        return 60;
    }
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (!::EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
        return 60;
    }
    const int hz = static_cast<int>(dm.dmDisplayFrequency);
    if (hz < 30) {
        return 60;
    }
    return std::clamp(hz, 30, 144);
}
#endif

void WebviewApp::CreateBrowser(CefRefPtr<WebviewHandler> handler) {
    const bool use_gpu = IsGpuAccelerationActive();
    const cef_color_t background_color = BackgroundColor();
#ifdef _WIN32
    HWND host_hwnd = host_hwnd_;
    const int frame_rate = use_gpu ? QueryMonitorRefreshRate(host_hwnd) : 60;
#else
    const int frame_rate = 60;
#endif
    WebviewHandler::PostToCefUiThread([handler, use_gpu, frame_rate, background_color
#ifdef _WIN32
                                       , host_hwnd
#endif
    ]() {
        // Specify CEF browser settings here.
        CefBrowserSettings browser_settings;
        browser_settings.windowless_frame_rate = frame_rate;
        browser_settings.background_color = background_color;

        std::string url = "about:blank";

        CefWindowInfo window_info;
#ifdef _WIN32
        window_info.SetAsWindowless(host_hwnd);
        window_info.shared_texture_enabled = use_gpu;
        window_info.external_begin_frame_enabled = use_gpu;
#else
        (void)use_gpu;
        window_info.SetAsWindowless(nullptr);
#endif
        CefBrowserHost::CreateBrowser(window_info, handler, url, browser_settings,
                                      nullptr, nullptr);
    });
}

CefRefPtr<CefClient> WebviewApp::GetDefaultClient() {
    // Called when a new browser window is created via the Chrome runtime UI.
    return nullptr;
}
