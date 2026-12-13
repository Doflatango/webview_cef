// Copyright (c) 2013 The Chromium Embedded Framework Authors. All rights
// reserved. Use of this source code is governed by a BSD-style license that
// can be found in the LICENSE file.

#ifndef COMMON_BROWSER_WEBVIEW_APP_H_
#define COMMON_BROWSER_WEBVIEW_APP_H_
#pragma once

#include "include/cef_app.h"
#include <atomic>
#include <functional>
#ifdef _WIN32
#include <windows.h>
#endif
#include "webview_handler.h"

// Implement application-level callbacks for the browser process.
class WebviewApp : public CefApp, public CefBrowserProcessHandler {
public:
    WebviewApp(std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> plugin_channel);

    void SetGpuAccelerationActive(bool active) {
        gpu_acceleration_active_.store(active, std::memory_order_release);
    }
    bool IsGpuAccelerationActive() const {
        return gpu_acceleration_active_.load(std::memory_order_acquire);
    }
    void SetBackgroundColor(cef_color_t color) {
        background_color_.store(color, std::memory_order_release);
    }
    cef_color_t BackgroundColor() const {
        return background_color_.load(std::memory_order_acquire);
    }
#ifdef _WIN32
    void SetHostHwnd(HWND hwnd) { host_hwnd_ = hwnd; }
    HWND HostHwnd() const { return host_hwnd_; }
#endif

    // CefApp methods:
    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override {
        return this;
    }
    void OnBeforeCommandLineProcessing(
                                       const CefString& process_type,
                                       CefRefPtr<CefCommandLine> command_line) override {
                                            // command_line->AppendSwitch("disable-web-security");
                                            if (process_type.empty()) {
                                                // Prevent Chromium's ExternalRegistryLoader from scanning
                                                // host-installed Chrome extensions in the Windows registry.
                                                command_line->AppendSwitch("disable-extensions");
                                            }
                                            if (!command_line->HasSwitch("disable-smooth-scrolling")) {
                                                command_line->AppendSwitch("enable-smooth-scrolling");
                                            }
                                            if (!IsGpuAccelerationActive()) {
                                                command_line->AppendSwitch("disable-gpu");
                                                command_line->AppendSwitch("disable-gpu-compositing");
                                            }
                                            #ifdef __APPLE__
                                                command_line->AppendSwitch("use-mock-keychain");
                                                command_line->AppendSwitch("single-process");
                                            #endif
                                       }
    
    // CefBrowserProcessHandler methods:
    void OnContextInitialized() override;
    CefRefPtr<CefClient> GetDefaultClient() override;

    void CreateBrowser(CefRefPtr<WebviewHandler> handler);

private:
    std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> plugin_channel_;
    std::atomic<bool> gpu_acceleration_active_{false};
    std::atomic<cef_color_t> background_color_{CefColorSetARGB(255, 255, 255, 255)};
#ifdef _WIN32
    HWND host_hwnd_ = nullptr;
#endif
    // Include the default reference counting implementation.
    IMPLEMENT_REFCOUNTING(WebviewApp);
    DISALLOW_COPY_AND_ASSIGN(WebviewApp);
};

#endif  // COMMON_BROWSER_WEBVIEW_APP_H_
