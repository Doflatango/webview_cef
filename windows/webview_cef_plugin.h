#ifndef FLUTTER_PLUGIN_WEBVIEW_CEF_PLUGIN_H_
#define FLUTTER_PLUGIN_WEBVIEW_CEF_PLUGIN_H_

#include <windows.h>

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>

#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <unordered_map>

#include "include/cef_app.h"

class WebviewHandler;

namespace webview_cef {
extern bool composingText;

class WebviewCefPlugin : public flutter::Plugin {
public:
    static void RegisterWithRegistrar(flutter::PluginRegistrarWindows *registrar);
    static void sendKeyEvent(CefKeyEvent ev);
    static bool IsSubclassInstalled();

    explicit WebviewCefPlugin(flutter::PluginRegistrarWindows *registrar);

    virtual ~WebviewCefPlugin();

    // Disallow copy and assign.
    WebviewCefPlugin(const WebviewCefPlugin&) = delete;
    WebviewCefPlugin& operator=(const WebviewCefPlugin&) = delete;

private:
    struct PressedKeyInfo {
        WPARAM wparam = 0;
        LPARAM lparam = 0;
        bool is_system_key = false;
    };

    static constexpr UINT_PTR kSubclassId = 0x57434546;  // 'WCEF'
    static constexpr UINT kWmRunPlatformTask = WM_APP + 0x1357;

    static LRESULT CALLBACK FlutterViewSubclassProc(
        HWND hwnd,
        UINT message,
        WPARAM wparam,
        LPARAM lparam,
        UINT_PTR subclass_id,
        DWORD_PTR ref_data);

    LRESULT HandleViewMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    std::optional<LRESULT> HandleTopLevelWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

    void HandleKeyMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, WebviewHandler* handler);
    void HandleImeComposition(HWND hwnd, LPARAM lparam, WebviewHandler* handler);
    void UpdateImeCandidateWindow(WebviewHandler* handler);
    void OnHandlerFocusLost(WebviewHandler* handler);
    void CompleteSystemImeComposition(WebviewHandler* handler);
    void CancelSystemImeComposition();
    void ReleasePressedKeys(WebviewHandler* handler);

    void PostPlatformTask(std::function<void()> task);
    void DrainPlatformTasks();
    void CleanupWindowHooks();
    void UpdateDisplayRefreshRate(HWND hwnd);

    // Called when a method is called on this plugin's channel from Dart.
    void HandleMethodCall(
        const flutter::MethodCall<flutter::EncodableValue> &method_call,
        std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

    flutter::PluginRegistrarWindows* registrar_ = nullptr;
    HWND flutter_view_hwnd_ = nullptr;
    int top_level_delegate_id_ = -1;
    int current_refresh_rate_ = 0;
    bool subclass_installed_ = false;
    bool ime_composing_ = false;
    bool canceling_ime_ = false;
    std::unordered_map<UINT, PressedKeyInfo> pressed_keys_;

    std::mutex task_queue_mutex_;
    HWND post_target_hwnd_ = nullptr;
    std::queue<std::function<void()>> platform_tasks_;
};

}  // namespace webview_cef

#endif  // FLUTTER_PLUGIN_WEBVIEW_CEF_PLUGIN_H_
