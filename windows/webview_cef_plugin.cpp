#include "webview_cef_plugin.h"

#include <commctrl.h>
#include <imm.h>

#include <algorithm>
#include <atomic>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <flutter/standard_method_codec.h>

#include "browser/webview_app.h"
#include "browser/webview_handler.h"
#include "d3d11_texture_handler.h"
#include "texture_handler.h"

#define ColorUNDERLINE \
  0xFF000000  // Black SkColor value for underline,
              // same as Blink.
#define ColorBKCOLOR \
  0x00000000  // Transparent background color,
              // same as Blink.

namespace webview_cef {
namespace {

std::atomic<bool> g_subclass_installed{false};
std::atomic<DWORD> g_platform_thread_id{0};

bool IsKeyDown(WPARAM wparam) {
	return (::GetKeyState(static_cast<int>(wparam)) & 0x8000) != 0;
}

int GetCefKeyboardModifiers(UINT message, WPARAM wparam, LPARAM lparam) {
	int modifiers = 0;
	if (IsKeyDown(VK_SHIFT))
		modifiers |= EVENTFLAG_SHIFT_DOWN;
	if (IsKeyDown(VK_CONTROL))
		modifiers |= EVENTFLAG_CONTROL_DOWN;
	if (IsKeyDown(VK_MENU))
		modifiers |= EVENTFLAG_ALT_DOWN;

	// Low bit set from GetKeyState indicates "toggled".
	if (::GetKeyState(VK_NUMLOCK) & 1)
		modifiers |= EVENTFLAG_NUM_LOCK_ON;
	if (::GetKeyState(VK_CAPITAL) & 1)
		modifiers |= EVENTFLAG_CAPS_LOCK_ON;

	if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN ||
	     message == WM_CHAR || message == WM_SYSCHAR) &&
	    ((lparam & 0x40000000) != 0)) {
		modifiers |= EVENTFLAG_IS_REPEAT;
	}

	switch (wparam) {
	case VK_RETURN:
		if ((lparam >> 16) & KF_EXTENDED)
			modifiers |= EVENTFLAG_IS_KEY_PAD;
		break;
	case VK_INSERT:
	case VK_DELETE:
	case VK_HOME:
	case VK_END:
	case VK_PRIOR:
	case VK_NEXT:
	case VK_UP:
	case VK_DOWN:
	case VK_LEFT:
	case VK_RIGHT:
		if (!((lparam >> 16) & KF_EXTENDED))
			modifiers |= EVENTFLAG_IS_KEY_PAD;
		break;
	case VK_NUMLOCK:
	case VK_NUMPAD0:
	case VK_NUMPAD1:
	case VK_NUMPAD2:
	case VK_NUMPAD3:
	case VK_NUMPAD4:
	case VK_NUMPAD5:
	case VK_NUMPAD6:
	case VK_NUMPAD7:
	case VK_NUMPAD8:
	case VK_NUMPAD9:
	case VK_DIVIDE:
	case VK_MULTIPLY:
	case VK_SUBTRACT:
	case VK_ADD:
	case VK_DECIMAL:
	case VK_CLEAR:
		modifiers |= EVENTFLAG_IS_KEY_PAD;
		break;
	case VK_SHIFT:
		if (IsKeyDown(VK_LSHIFT))
			modifiers |= EVENTFLAG_IS_LEFT;
		else if (IsKeyDown(VK_RSHIFT))
			modifiers |= EVENTFLAG_IS_RIGHT;
		break;
	case VK_CONTROL:
		if (IsKeyDown(VK_LCONTROL))
			modifiers |= EVENTFLAG_IS_LEFT;
		else if (IsKeyDown(VK_RCONTROL))
			modifiers |= EVENTFLAG_IS_RIGHT;
		break;
	case VK_MENU:
		if (IsKeyDown(VK_LMENU))
			modifiers |= EVENTFLAG_IS_LEFT;
		else if (IsKeyDown(VK_RMENU))
			modifiers |= EVENTFLAG_IS_RIGHT;
		break;
	case VK_LWIN:
		modifiers |= EVENTFLAG_IS_LEFT;
		break;
	case VK_RWIN:
		modifiers |= EVENTFLAG_IS_RIGHT;
		break;
	}
	return modifiers;
}

CefKeyEvent BuildCefKeyEvent(UINT message, WPARAM wparam, LPARAM lparam) {
	CefKeyEvent event;
	event.windows_key_code = static_cast<int>(wparam);
	event.native_key_code = static_cast<int>(lparam);
	event.is_system_key = message == WM_SYSCHAR || message == WM_SYSKEYDOWN ||
	                      message == WM_SYSKEYUP;

	if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN)
		event.type = KEYEVENT_RAWKEYDOWN;
	else if (message == WM_KEYUP || message == WM_SYSKEYUP)
		event.type = KEYEVENT_KEYUP;
	else
		event.type = KEYEVENT_CHAR;

	event.modifiers = GetCefKeyboardModifiers(message, wparam, lparam);

	// Mimic AltGr check behavior from Chromium's events_win_utils.cc
	if ((event.type == KEYEVENT_CHAR) && IsKeyDown(VK_RMENU)) {
		HKL current_layout = ::GetKeyboardLayout(0);
		SHORT scan_res = ::VkKeyScanExW(static_cast<WCHAR>(wparam), current_layout);
		constexpr auto ctrlAlt = (2 | 4);
		if (((scan_res >> 8) & ctrlAlt) == ctrlAlt) {
			event.modifiers &= ~(EVENTFLAG_CONTROL_DOWN | EVENTFLAG_ALT_DOWN);
			event.modifiers |= EVENTFLAG_ALTGR_DOWN;
		}
	}
	return event;
}

bool IsZoomShortcutKey(UINT message, WPARAM wparam) {
	if (!IsKeyDown(VK_CONTROL) || IsKeyDown(VK_MENU)) {
		return false;
	}
	if (message == WM_KEYDOWN || message == WM_KEYUP) {
		return wparam == VK_OEM_PLUS || wparam == VK_ADD ||
		       wparam == VK_OEM_MINUS || wparam == VK_SUBTRACT;
	}
	if (message == WM_CHAR) {
		return wparam == '=' || wparam == '+' || wparam == '-';
	}
	return false;
}

bool GetImeString(HIMC himc, DWORD index, std::wstring& out) {
	LONG bytes = ::ImmGetCompositionStringW(himc, index, nullptr, 0);
	if (bytes <= 0) {
		out.clear();
		return bytes == 0;
	}
	size_t len = static_cast<size_t>(bytes) / sizeof(wchar_t);
	out.resize(len);
	LONG copied = ::ImmGetCompositionStringW(himc, index, out.data(), static_cast<DWORD>(bytes));
	if (copied <= 0) {
		out.clear();
		return false;
	}
	out.resize(static_cast<size_t>(copied) / sizeof(wchar_t));
	return true;
}

void GetImeUnderlines(HIMC himc,
                      size_t text_length,
                      std::vector<CefCompositionUnderline>& underlines) {
	underlines.clear();
	if (text_length == 0) {
		return;
	}

	std::vector<uint8_t> attrs;
	LONG attr_bytes = ::ImmGetCompositionStringW(himc, GCS_COMPATTR, nullptr, 0);
	if (attr_bytes > 0) {
		attrs.resize(static_cast<size_t>(attr_bytes));
		LONG copied = ::ImmGetCompositionStringW(himc, GCS_COMPATTR, attrs.data(), static_cast<DWORD>(attr_bytes));
		if (copied <= 0) {
			attrs.clear();
		} else {
			attrs.resize(static_cast<size_t>(copied));
		}
	}

	std::vector<DWORD> clauses;
	LONG clause_bytes = ::ImmGetCompositionStringW(himc, GCS_COMPCLAUSE, nullptr, 0);
	if (clause_bytes > 0) {
		clauses.resize(static_cast<size_t>(clause_bytes) / sizeof(DWORD));
		LONG copied = ::ImmGetCompositionStringW(himc, GCS_COMPCLAUSE, clauses.data(), static_cast<DWORD>(clause_bytes));
		if (copied <= 0) {
			clauses.clear();
		} else {
			clauses.resize(static_cast<size_t>(copied) / sizeof(DWORD));
		}
	}

	if (clauses.size() >= 2) {
		for (size_t i = 0; i + 1 < clauses.size(); ++i) {
			uint32_t from = clauses[i];
			uint32_t to = clauses[i + 1];
			if (from >= to || to > text_length) {
				continue;
			}
			CefCompositionUnderline underline;
			underline.range.from = from;
			underline.range.to = to;
			underline.color = ColorUNDERLINE;
			underline.background_color = ColorBKCOLOR;
			bool is_target = (from < attrs.size()) &&
			                 (attrs[from] == ATTR_TARGET_CONVERTED ||
			                  attrs[from] == ATTR_TARGET_NOTCONVERTED);
			underline.thick = is_target ? 1 : 0;
			underline.style = is_target ? CEF_CUS_SOLID : CEF_CUS_DOT;
			underlines.push_back(underline);
		}
	}

	if (underlines.empty()) {
		CefCompositionUnderline underline;
		underline.range.from = 0;
		underline.range.to = static_cast<uint32_t>(text_length);
		underline.color = ColorUNDERLINE;
		underline.background_color = ColorBKCOLOR;
		underline.thick = 0;
		underline.style = CEF_CUS_DOT;
		underlines.push_back(underline);
	}
}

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

}  // namespace

	bool init = false;

	bool composingText = false;

	flutter::BinaryMessenger* messenger;

	CefRefPtr<WebviewApp> app;

	void startCEF(CefSettings cefs, int initial_refresh_rate) {
		CefMainArgs mainArgs(::GetModuleHandle(nullptr));
		cefs.no_sandbox = true;
		cefs.windowless_rendering_enabled = true;
		if (!CefInitialize(mainArgs, cefs, app.get(), nullptr)) {
			const int exit_code = CefGetExitCode();
			const std::string err =
				"[webview_cef] CefInitialize failed (exit_code=" +
				std::to_string(exit_code) + ").\n";
			std::cerr << err;
			::OutputDebugStringA(err.c_str());
			return;
		}
		if (app && app->IsGpuAccelerationActive()) {
			WebviewHandler::StartExternalBeginFramePump(initial_refresh_rate);
		}
		CefRunMessageLoop();
		WebviewHandler::StopExternalBeginFramePump();
		CefShutdown();
	}

	template <typename T>
	std::optional<T> GetOptionalValue(const flutter::EncodableMap& map, const char* key) {
		const auto it = map.find(flutter::EncodableValue(key));
		if (it != map.end()) {
			const auto val = std::get_if<T>(&(it->second));
			if (val) {
				return *val;
			}
		}
		return std::nullopt;
	}

	CefSettings GetCefSettings(const flutter::MethodCall<flutter::EncodableValue>& method_call) {
		const flutter::EncodableMap* map = std::get_if<flutter::EncodableMap>(method_call.arguments());
		CefSettings settings;
		if (!map) return settings;

		const auto cache_path = GetOptionalValue<std::string>(*map, "cachePath");
		if (cache_path) CefString(&settings.cache_path) = cache_path.value();

		const auto root_cache_path = GetOptionalValue<std::string>(*map, "rootCachePath");
		if (root_cache_path) CefString(&settings.root_cache_path) = root_cache_path.value();

		return settings;
	}

	// static
	bool WebviewCefPlugin::IsSubclassInstalled() {
		return g_subclass_installed.load();
	}

	// static
	void WebviewCefPlugin::RegisterWithRegistrar(
		flutter::PluginRegistrarWindows* registrar) {
		g_platform_thread_id.store(::GetCurrentThreadId());
		TextureHandler::InitTextureRegistrar(registrar->texture_registrar());
		messenger = registrar->messenger();
		auto plugin_channel =
			std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
				messenger, "webview_cef", &flutter::StandardMethodCodec::GetInstance());

		auto plugin = std::make_unique<WebviewCefPlugin>(registrar);
		plugin_channel->SetMethodCallHandler(
			[plugin_pointer = plugin.get()](const auto& call, auto result) {
				plugin_pointer->HandleMethodCall(call, std::move(result));
			});
		app = new WebviewApp(std::move(plugin_channel));
		registrar->AddPlugin(std::move(plugin));
	}

	void WebviewCefPlugin::sendKeyEvent(CefKeyEvent ev) {
		auto handler = WebviewHandler::CurrentFocusedHandler();
		if (handler && handler->IsFocused()) {
			handler->sendKeyEvent(ev);
		}
	}

	WebviewCefPlugin::WebviewCefPlugin(flutter::PluginRegistrarWindows* registrar)
		: registrar_(registrar) {
		if (registrar_ && registrar_->GetView()) {
			flutter_view_hwnd_ = registrar_->GetView()->GetNativeWindow();
			if (flutter_view_hwnd_) {
				{
					std::lock_guard<std::mutex> lock(task_queue_mutex_);
					post_target_hwnd_ = flutter_view_hwnd_;
				}
				if (::SetWindowSubclass(flutter_view_hwnd_,
				                        &WebviewCefPlugin::FlutterViewSubclassProc,
				                        kSubclassId,
				                        reinterpret_cast<DWORD_PTR>(this))) {
					subclass_installed_ = true;
					g_subclass_installed.store(true);
				}

				WebviewHandler::SetPlatformTaskRunner([this](std::function<void()> task) {
					PostPlatformTask(std::move(task));
				});

				WebviewHandler::SetGlobalImePositionCallback([this](WebviewHandler* handler) {
					UpdateImeCandidateWindow(handler);
				});

				WebviewHandler::SetGlobalFocusLostCallback([this](WebviewHandler* handler) {
					OnHandlerFocusLost(handler);
				});

				HWND current_focus = ::GetFocus();
				WebviewHandler::NotifyHostWindowActiveChanged(current_focus == flutter_view_hwnd_);
			}

			top_level_delegate_id_ = registrar_->RegisterTopLevelWindowProcDelegate(
				[this](HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
					return HandleTopLevelWindowProc(hwnd, message, wparam, lparam);
				});
		}
	}

	WebviewCefPlugin::~WebviewCefPlugin() {
		WebviewHandler::StopExternalBeginFramePump();
		CleanupWindowHooks();
	}

	void WebviewCefPlugin::CleanupWindowHooks() {
		WebviewHandler::SetPlatformTaskRunner(nullptr);
		WebviewHandler::SetGlobalImePositionCallback(nullptr);
		WebviewHandler::SetGlobalFocusLostCallback(nullptr);

		{
			std::lock_guard<std::mutex> lock(task_queue_mutex_);
			post_target_hwnd_ = nullptr;
			std::queue<std::function<void()>> empty;
			std::swap(platform_tasks_, empty);
		}

		if (registrar_ && top_level_delegate_id_ != -1) {
			registrar_->UnregisterTopLevelWindowProcDelegate(top_level_delegate_id_);
			top_level_delegate_id_ = -1;
		}
		if (subclass_installed_ && flutter_view_hwnd_) {
			::RemoveWindowSubclass(flutter_view_hwnd_,
			                       &WebviewCefPlugin::FlutterViewSubclassProc,
			                       kSubclassId);
			subclass_installed_ = false;
			g_subclass_installed.store(false);
		}
		flutter_view_hwnd_ = nullptr;
	}

	void WebviewCefPlugin::PostPlatformTask(std::function<void()> task) {
		if (!task) return;
		if (::GetCurrentThreadId() == g_platform_thread_id.load()) {
			task();
			return;
		}
		HWND target_hwnd = nullptr;
		{
			std::lock_guard<std::mutex> lock(task_queue_mutex_);
			target_hwnd = post_target_hwnd_;
			if (target_hwnd) {
				platform_tasks_.push(std::move(task));
			}
		}
		if (target_hwnd) {
			::PostMessageW(target_hwnd, kWmRunPlatformTask, 0, 0);
		}
	}

	void WebviewCefPlugin::DrainPlatformTasks() {
		std::queue<std::function<void()>> tasks;
		{
			std::lock_guard<std::mutex> lock(task_queue_mutex_);
			std::swap(tasks, platform_tasks_);
		}
		while (!tasks.empty()) {
			auto task = std::move(tasks.front());
			tasks.pop();
			if (task) task();
		}
	}

	void WebviewCefPlugin::UpdateDisplayRefreshRate(HWND hwnd) {
		if (!app || !app->IsGpuAccelerationActive()) {
			return;
		}
		const int new_fps = QueryMonitorRefreshRate(hwnd);
		if (new_fps != current_refresh_rate_) {
			current_refresh_rate_ = new_fps;
			WebviewHandler::NotifyDisplayRefreshRateChanged(new_fps);
		}
	}

	std::optional<LRESULT> WebviewCefPlugin::HandleTopLevelWindowProc(
		HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
		if (message == WM_ACTIVATE) {
			bool active = (LOWORD(wparam) != WA_INACTIVE);
			WebviewHandler::NotifyHostWindowActiveChanged(active);
		} else if (message == WM_DISPLAYCHANGE || message == WM_WINDOWPOSCHANGED) {
			UpdateDisplayRefreshRate(flutter_view_hwnd_ ? flutter_view_hwnd_ : hwnd);
		}
		return std::nullopt;
	}

	// static
	LRESULT CALLBACK WebviewCefPlugin::FlutterViewSubclassProc(
		HWND hwnd,
		UINT message,
		WPARAM wparam,
		LPARAM lparam,
		UINT_PTR subclass_id,
		DWORD_PTR ref_data) {
		auto* plugin = reinterpret_cast<WebviewCefPlugin*>(ref_data);
		if (plugin) {
			return plugin->HandleViewMessage(hwnd, message, wparam, lparam);
		}
		return ::DefSubclassProc(hwnd, message, wparam, lparam);
	}

	LRESULT WebviewCefPlugin::HandleViewMessage(
		HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
		if (message == kWmRunPlatformTask) {
			DrainPlatformTasks();
			return 0;
		}

		if (message == WM_NCDESTROY) {
			LRESULT res = ::DefSubclassProc(hwnd, message, wparam, lparam);
			CleanupWindowHooks();
			return res;
		}

		if (message == WM_KILLFOCUS) {
			WebviewHandler::NotifyHostWindowActiveChanged(false);
			return ::DefSubclassProc(hwnd, message, wparam, lparam);
		}

		if (message == WM_SETFOCUS) {
			WebviewHandler::NotifyHostWindowActiveChanged(true);
			return ::DefSubclassProc(hwnd, message, wparam, lparam);
		}

		if (canceling_ime_ &&
		    (message == WM_IME_COMPOSITION || message == WM_IME_ENDCOMPOSITION)) {
			return 0;
		}

		auto handler = WebviewHandler::CurrentFocusedHandler();
		if (!handler || !handler->IsFocused()) {
			return ::DefSubclassProc(hwnd, message, wparam, lparam);
		}

		switch (message) {
		case WM_LBUTTONDOWN:
		case WM_RBUTTONDOWN:
		case WM_MBUTTONDOWN:
		case WM_XBUTTONDOWN:
			if (ime_composing_) {
				CompleteSystemImeComposition(handler.get());
			}
			return ::DefSubclassProc(hwnd, message, wparam, lparam);
		case WM_IME_SETCONTEXT: {
			// Let CEF draw the composition string; keep the OS candidate window.
			LPARAM modified = lparam & ~ISC_SHOWUICOMPOSITIONWINDOW;
			return ::DefWindowProcW(hwnd, message, wparam, modified);
		}
		case WM_IME_STARTCOMPOSITION:
			ime_composing_ = true;
			composingText = true;
			UpdateImeCandidateWindow(handler.get());
			return 0;
		case WM_IME_COMPOSITION:
			HandleImeComposition(hwnd, lparam, handler.get());
			return 0;
		case WM_IME_ENDCOMPOSITION:
			if (ime_composing_) {
				ime_composing_ = false;
				composingText = false;
				handler->ImeFinishComposingText(false);
			}
			return 0;
		case WM_IME_CHAR: {
			CefKeyEvent event = BuildCefKeyEvent(WM_CHAR, wparam, lparam);
			handler->sendKeyEvent(event);
			return 0;
		}
		case WM_KEYDOWN:
		case WM_KEYUP:
		case WM_CHAR:
		case WM_SYSKEYDOWN:
		case WM_SYSKEYUP:
		case WM_SYSCHAR:
			HandleKeyMessage(hwnd, message, wparam, lparam, handler.get());
			return ::DefSubclassProc(hwnd, message, wparam, lparam);
		default:
			break;
		}

		return ::DefSubclassProc(hwnd, message, wparam, lparam);
	}

	void WebviewCefPlugin::HandleKeyMessage(
		HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, WebviewHandler* handler) {
		if (!handler) return;

		// Ignore keys consumed by IME or while IME composition is active.
		if (wparam == VK_PROCESSKEY || ime_composing_) {
			return;
		}

		// Prevent double handling when Flutter handles Ctrl +/- zoom shortcut.
		if (handler->IsAllowShortcutZoom() && IsZoomShortcutKey(message, wparam)) {
			return;
		}

		if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
			UINT vk = static_cast<UINT>(wparam);
			pressed_keys_[vk] = PressedKeyInfo{
				wparam,
				lparam,
				message == WM_SYSKEYDOWN,
			};
			handler->sendKeyEvent(BuildCefKeyEvent(message, wparam, lparam));
		} else if (message == WM_KEYUP || message == WM_SYSKEYUP) {
			UINT vk = static_cast<UINT>(wparam);
			auto it = pressed_keys_.find(vk);
			if (it == pressed_keys_.end()) {
				// Ignore orphan KEYUP (e.g. after IME commit or focus transfer).
				return;
			}
			pressed_keys_.erase(it);
			handler->sendKeyEvent(BuildCefKeyEvent(message, wparam, lparam));
		} else if (message == WM_CHAR || message == WM_SYSCHAR) {
			handler->sendKeyEvent(BuildCefKeyEvent(message, wparam, lparam));
		}
	}

	void WebviewCefPlugin::HandleImeComposition(
		HWND hwnd, LPARAM lparam, WebviewHandler* handler) {
		if (!handler) return;

		HIMC himc = ::ImmGetContext(hwnd);
		if (!himc) return;

		if (lparam == 0) {
			ime_composing_ = false;
			composingText = false;
			handler->ImeCancelComposition();
			::ImmReleaseContext(hwnd, himc);
			return;
		}

		bool has_result = (lparam & GCS_RESULTSTR) != 0;
		bool has_comp = (lparam & GCS_COMPSTR) != 0;

		if (has_result) {
			std::wstring result_str;
			if (GetImeString(himc, GCS_RESULTSTR, result_str) && !result_str.empty()) {
				handler->ImeCommitText(CefString(result_str),
				                       CefRange(UINT32_MAX, UINT32_MAX), 0);
			}
			if (!has_comp) {
				ime_composing_ = false;
				composingText = false;
			}
		}

		if (has_comp) {
			std::wstring comp_str;
			GetImeString(himc, GCS_COMPSTR, comp_str);
			if (comp_str.empty()) {
				ime_composing_ = false;
				composingText = false;
				if (!has_result) {
					handler->ImeCancelComposition();
				}
			} else {
				ime_composing_ = true;
				composingText = true;
				std::vector<CefCompositionUnderline> underlines;
				GetImeUnderlines(himc, comp_str.length(), underlines);

				uint32_t cursor_pos = static_cast<uint32_t>(comp_str.length());
				if (lparam & GCS_CURSORPOS) {
					LONG raw_pos = ::ImmGetCompositionStringW(himc, GCS_CURSORPOS, nullptr, 0);
					if (raw_pos >= 0) {
						cursor_pos = (std::min)(static_cast<uint32_t>(raw_pos),
						                        static_cast<uint32_t>(comp_str.length()));
					}
				}

				handler->ImeSetComposition(
					CefString(comp_str),
					underlines,
					CefRange(UINT32_MAX, UINT32_MAX),
					CefRange(cursor_pos, cursor_pos));
				UpdateImeCandidateWindow(handler);
			}
		}

		::ImmReleaseContext(hwnd, himc);
	}

	void WebviewCefPlugin::UpdateImeCandidateWindow(WebviewHandler* handler) {
		if (!flutter_view_hwnd_ || !handler || !handler->IsFocused() || !handler->HasImeCaretRect()) {
			return;
		}

		HIMC himc = ::ImmGetContext(flutter_view_hwnd_);
		if (!himc) return;

		CefRect rect = handler->GetImeCaretRectInDevicePixels();
		LONG caret_height = rect.height > 0 ? rect.height : 16;
		LONG caret_width = rect.width > 0 ? rect.width : 1;

		COMPOSITIONFORM comp_form = {};
		comp_form.dwStyle = CFS_POINT;
		comp_form.ptCurrentPos.x = rect.x;
		comp_form.ptCurrentPos.y = rect.y + caret_height;
		::ImmSetCompositionWindow(himc, &comp_form);

		CANDIDATEFORM cand_form = {};
		cand_form.dwIndex = 0;
		cand_form.dwStyle = CFS_EXCLUDE;
		cand_form.ptCurrentPos.x = rect.x;
		cand_form.ptCurrentPos.y = rect.y + caret_height;
		cand_form.rcArea.left = rect.x;
		cand_form.rcArea.top = rect.y;
		cand_form.rcArea.right = rect.x + caret_width;
		cand_form.rcArea.bottom = rect.y + caret_height;
		::ImmSetCandidateWindow(himc, &cand_form);

		::ImmReleaseContext(flutter_view_hwnd_, himc);
	}

	void WebviewCefPlugin::CompleteSystemImeComposition(WebviewHandler* handler) {
		if (!flutter_view_hwnd_ || !ime_composing_) return;

		HIMC himc = ::ImmGetContext(flutter_view_hwnd_);
		if (himc) {
			// Ask the IME to commit the active composition synchronously before
			// the mouse click moves focus/caret to another element.
			::ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_COMPLETE, 0);
		}

		// Fallback if the IME did not finish composition synchronously.
		if (ime_composing_) {
			ime_composing_ = false;
			composingText = false;
			if (himc) {
				canceling_ime_ = true;
				::ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
				canceling_ime_ = false;
			}
			// Discard any asynchronously posted composition/end messages from
			// CPS_COMPLETE so they do not commit the text a second time.
			MSG msg;
			while (::PeekMessageW(&msg, flutter_view_hwnd_,
			                      WM_IME_ENDCOMPOSITION, WM_IME_COMPOSITION,
			                      PM_REMOVE)) {
			}
			if (handler) {
				handler->ImeFinishComposingText(false);
			}
		}

		if (himc) {
			::ImmReleaseContext(flutter_view_hwnd_, himc);
		}
	}

	void WebviewCefPlugin::CancelSystemImeComposition() {
		if (!flutter_view_hwnd_) return;
		if (ime_composing_) {
			ime_composing_ = false;
			composingText = false;
			HIMC himc = ::ImmGetContext(flutter_view_hwnd_);
			if (himc) {
				canceling_ime_ = true;
				::ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
				canceling_ime_ = false;
				::ImmReleaseContext(flutter_view_hwnd_, himc);
			}
		}
	}

	void WebviewCefPlugin::ReleasePressedKeys(WebviewHandler* handler) {
		if (pressed_keys_.empty()) return;
		auto keys = std::move(pressed_keys_);
		pressed_keys_.clear();

		if (!handler) return;
		for (const auto& [vk, info] : keys) {
			UINT up_msg = info.is_system_key ? WM_SYSKEYUP : WM_KEYUP;
			LPARAM up_lparam = info.lparam | (1LL << 30) | (1LL << 31);
			handler->sendKeyEvent(BuildCefKeyEvent(up_msg, info.wparam, up_lparam));
		}
	}

	void WebviewCefPlugin::OnHandlerFocusLost(WebviewHandler* handler) {
		CefRefPtr<WebviewHandler> handler_ref(handler);
		PostPlatformTask([this, handler_ref]() {
			CancelSystemImeComposition();
			ReleasePressedKeys(handler_ref.get());
		});
	}

	void WebviewCefPlugin::HandleMethodCall(
		const flutter::MethodCall<flutter::EncodableValue>& method_call,
		std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
		if (method_call.method_name().compare("startCEF") == 0) {
			if (!init) {
				auto cefSettings = GetCefSettings(method_call);
				bool enable_gpu = true;
				cef_color_t background_color = CefColorSetARGB(255, 255, 255, 255);
				if (const auto* map = std::get_if<flutter::EncodableMap>(method_call.arguments())) {
					enable_gpu = GetOptionalValue<bool>(*map, "enableGpuAcceleration").value_or(true);
					const auto bg_it = map->find(flutter::EncodableValue("backgroundColor"));
					if (bg_it != map->end()) {
						if (const auto bg_val = bg_it->second.TryGetLongValue()) {
							background_color = static_cast<cef_color_t>(static_cast<uint32_t>(*bg_val));
						}
					}
				}
				const bool gpu_active = enable_gpu && D3D11SharedDevice::IsAvailable();
				if (app) {
					app->SetGpuAccelerationActive(gpu_active);
					app->SetBackgroundColor(background_color);
					app->SetHostHwnd(flutter_view_hwnd_);
				}
				int initial_refresh_rate = 60;
				if (gpu_active) {
					current_refresh_rate_ = QueryMonitorRefreshRate(flutter_view_hwnd_);
					initial_refresh_rate = current_refresh_rate_;
				}
				std::thread([cefSettings, initial_refresh_rate]() {
					startCEF(cefSettings, initial_refresh_rate);
				}).detach();
				init = true;
			}
			result->Success();
		} else if (method_call.method_name().compare("createBrowser") == 0) {
			const flutter::EncodableMap* map = std::get_if<flutter::EncodableMap>(method_call.arguments());
			if (!map) {
				result->Error("NoArguments");
				return;
			}

			const auto browser_id = GetOptionalValue<int>(*map, "browserID");
			if (!browser_id) {
				result->Error("InvalidArguments", "browserID");
				return;
			}

			const auto headless = GetOptionalValue<bool>(*map, "headless").value_or(false);
			const auto dpi = GetOptionalValue<double>(*map, "dpi").value_or(1);
			CefRefPtr<WebviewHandler> handler = new WebviewHandler(messenger, *browser_id, static_cast<float>(dpi));
			handler->SetUseGpuSharedTexture(app && app->IsGpuAccelerationActive());
			handler->SetHostHwnd(flutter_view_hwnd_);
			app->CreateBrowser(handler);
			if (headless) {
				result->Success();
			} else {
				auto const texture_id = handler->AttachView();
				result->Success(flutter::EncodableValue(texture_id));
			}
		} else if (method_call.method_name().compare("imeSetComposition") == 0) {
			auto handler = WebviewHandler::CurrentFocusedHandler();
			if (handler) {
				if (const auto* text = std::get_if<std::string>(method_call.arguments())) {
					CefString cTextStr(*text);

					std::vector<CefCompositionUnderline> underlines;
					CefCompositionUnderline underline;
					underline.range.from = 0;
					underline.range.to = static_cast<int>(cTextStr.length());
					underline.color = ColorUNDERLINE;
					underline.background_color = ColorBKCOLOR;
					underline.thick = 0;
					underline.style = CEF_CUS_DOT;
					underlines.push_back(underline);

					auto selection_range_end = static_cast<int>(cTextStr.length());
					CefRange selection_range = CefRange(selection_range_end, selection_range_end);
					handler->ImeSetComposition(cTextStr, underlines, CefRange(UINT32_MAX, UINT32_MAX), selection_range);
				}
			}
			result->Success();
		} else if (method_call.method_name().compare("imeCommitText") == 0) {
			auto handler = WebviewHandler::CurrentFocusedHandler();
			if (handler) {
				if (const auto* text = std::get_if<std::string>(method_call.arguments())) {
					CefString cTextStr(*text);
					handler->ImeCommitText(cTextStr,
					                       CefRange(UINT32_MAX, UINT32_MAX), 0);
				}
			}
			result->Success();
		} else if (method_call.method_name().compare("imeFinishComposingText") == 0) {
			auto handler = WebviewHandler::CurrentFocusedHandler();
			if (handler) {
				handler->ImeFinishComposingText(false);
			}
			result->Success();
		} else if (method_call.method_name().compare("imeCancelComposition") == 0) {
			auto handler = WebviewHandler::CurrentFocusedHandler();
			if (handler) {
				handler->ImeCancelComposition();
			}
			result->Success();
		} else {
			result->NotImplemented();
		}
	}

}  // namespace webview_cef
