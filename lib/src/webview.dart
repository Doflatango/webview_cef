library webview;

import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:ui';

import 'package:flutter/gestures.dart';
import 'package:flutter/material.dart';
import 'package:flutter/scheduler.dart';
import 'package:flutter/services.dart';

part 'cef_settings.dart';
part 'webview_cursor.dart';
part 'async_channel_message.dart';
part 'text_input.dart';
part 'webview_controller.dart';

// CEF cef_event_flags_t bitmask values.
const int _kCefEventFlagShiftDown = 1 << 1;
const int _kCefEventFlagControlDown = 1 << 2;
const int _kCefEventFlagAltDown = 1 << 3;
const int _kCefEventFlagLeftMouseButton = 1 << 4;
const int _kCefEventFlagMiddleMouseButton = 1 << 5;
const int _kCefEventFlagRightMouseButton = 1 << 6;
const int _kCefEventFlagCommandDown = 1 << 7;

// CEF cef_wheel_event_phase_t bitmask values.
const int _kCefWheelPhaseNone = 0;
const int _kCefWheelPhaseBegan = 1 << 0;
const int _kCefWheelPhaseChanged = 1 << 2;
const int _kCefWheelPhaseEnded = 1 << 3;

class WebView extends StatefulWidget {
  final WebViewController controller;

  const WebView(this.controller, {Key? key}) : super(key: key);

  @override
  WebViewState createState() => WebViewState();
}

class WebViewState extends State<WebView> with _WebViewTextInput {
  final GlobalKey _key = GlobalKey();
  final _focusNode = FocusNode(debugLabel: 'webview cef');

  // Track pointer button down -> up mapping and multi-click state.
  final Map<int, int> _pointerButtons = <int, int>{};
  final Map<int, int> _pointerClickCounts = <int, int>{};
  DateTime? _lastClickTime;
  Offset? _lastClickPosition;
  int _lastClickButton = -1;
  int _clickCount = 0;

  // Per-frame coalescing state for high-frequency precise (trackpad) scroll.
  Offset? _pendingScrollPos;
  double _pendingScrollDx = 0.0;
  double _pendingScrollDy = 0.0;
  int _pendingScrollModifiers = 0;
  int? _scrollFrameCallbackId;
  bool _panZoomBeganSent = false;

  static const Duration _kDoubleClickInterval = Duration(milliseconds: 500);
  static const double _kDoubleClickMaxDistance = 4.0;

  WebViewController get _controller => widget.controller;

  @override
  WebViewController get _imeController => _controller;

  void _onControllerChanged() {
    if (mounted) {
      setState(() {});
    }
  }

  void _bindController(WebViewController controller) {
    controller.addListener(_onControllerChanged);

    controller._onIMEComposionPositionChanged = (x, y, width, height) {
      final renderObject = _key.currentContext?.findRenderObject();
      if (renderObject is! RenderBox || !renderObject.attached) return;
      updateIMEComposionPosition(
        x,
        y,
        width,
        height,
        renderObject.localToGlobal(Offset.zero),
      );
    };

    controller._onFocusRequested = () {
      if (mounted && !_focusNode.hasFocus) {
        _focusNode.requestFocus();
      }
    };

    controller._onTakeFocus = (next) {
      if (!mounted || !_focusNode.hasFocus) return;
      if (next) {
        _focusNode.nextFocus();
      } else {
        _focusNode.previousFocus();
      }
    };
  }

  void _unbindController(WebViewController controller) {
    controller.removeListener(_onControllerChanged);
    controller._onIMEComposionPositionChanged = null;
    controller._onFocusRequested = null;
    controller._onTakeFocus = null;
  }

  @override
  void initState() {
    super.initState();

    _bindController(_controller);

    if (_controller.isHeadless) _controller.attachView();

    /// Update the widget once the browser being ready
    _controller.ready.then((_) {
      if (!mounted) return;
      WidgetsBinding.instance.addPostFrameCallback((_) {
        if (!mounted) return;
        _reportSurfaceSize(context);
        setState(() {});
      });
    });
  }

  @override
  void didUpdateWidget(covariant WebView oldWidget) {
    super.didUpdateWidget(oldWidget);

    if (_controller != oldWidget.controller) {
      _clearPendingScroll();
      final hadFocus = _focusNode.hasFocus;
      _unbindController(oldWidget.controller);
      if (hadFocus) {
        unawaited(oldWidget.controller._unfocus());
      }
      unawaited(oldWidget.controller.deattachView());

      _bindController(_controller);
      if (_controller.isHeadless) {
        unawaited(_controller.attachView());
      }
      if (hadFocus) {
        unawaited(_controller._focusNative());
      }
      WidgetsBinding.instance.addPostFrameCallback((_) {
        if (mounted) _reportSurfaceSize(context);
      });
    }
  }

  @override
  void dispose() {
    _clearPendingScroll();
    detachTextInputClient();
    _unbindController(_controller);
    unawaited(_controller._unfocus());
    if (!_controller.isHeadless) {
      unawaited(_controller.deattachView());
    }
    _focusNode.dispose();
    super.dispose();
  }

  int _currentModifiers([int pointerButtons = 0]) {
    int mods = 0;
    final keyboard = HardwareKeyboard.instance;
    if (keyboard.isShiftPressed) mods |= _kCefEventFlagShiftDown;
    if (keyboard.isControlPressed) mods |= _kCefEventFlagControlDown;
    if (keyboard.isAltPressed) mods |= _kCefEventFlagAltDown;
    if (keyboard.isMetaPressed) mods |= _kCefEventFlagCommandDown;

    if ((pointerButtons & kPrimaryMouseButton) != 0) {
      mods |= _kCefEventFlagLeftMouseButton;
    }
    if ((pointerButtons & kMiddleMouseButton) != 0) {
      mods |= _kCefEventFlagMiddleMouseButton;
    }
    if ((pointerButtons & kSecondaryMouseButton) != 0) {
      mods |= _kCefEventFlagRightMouseButton;
    }
    return mods;
  }

  int _resolveMouseButton(int buttons) {
    if ((buttons & kSecondaryMouseButton) != 0) return 1; // MBT_RIGHT
    if ((buttons & kMiddleMouseButton) != 0) return 2; // MBT_MIDDLE
    return 0; // MBT_LEFT
  }

  int _computeClickCount(int button, Offset position) {
    final now = DateTime.now();
    if (_lastClickTime != null &&
        _lastClickPosition != null &&
        _lastClickButton == button &&
        now.difference(_lastClickTime!) <= _kDoubleClickInterval &&
        (position - _lastClickPosition!).distance <= _kDoubleClickMaxDistance) {
      _clickCount = (_clickCount % 3) + 1;
    } else {
      _clickCount = 1;
    }
    _lastClickTime = now;
    _lastClickPosition = position;
    _lastClickButton = button;
    return _clickCount;
  }

  void _clearPendingScroll() {
    if (_scrollFrameCallbackId != null) {
      SchedulerBinding.instance.cancelFrameCallbackWithId(_scrollFrameCallbackId!);
      _scrollFrameCallbackId = null;
    }
    _pendingScrollPos = null;
    _pendingScrollDx = 0.0;
    _pendingScrollDy = 0.0;
    _pendingScrollModifiers = 0;
    _panZoomBeganSent = false;
  }

  void _enqueuePreciseScrollDelta(
    Offset pos,
    double dx,
    double dy, {
    int modifiers = 0,
  }) {
    if (dx == 0.0 && dy == 0.0) return;

    if ((_pendingScrollDx != 0.0 || _pendingScrollDy != 0.0) &&
        modifiers != _pendingScrollModifiers) {
      _flushPendingPreciseScroll();
    }

    _pendingScrollPos = pos;
    _pendingScrollDx += dx;
    _pendingScrollDy += dy;
    _pendingScrollModifiers = modifiers;

    if (_scrollFrameCallbackId == null) {
      _scrollFrameCallbackId = SchedulerBinding.instance.scheduleFrameCallback((_) {
        _scrollFrameCallbackId = null;
        _flushPendingPreciseScroll();
      });
      SchedulerBinding.instance.scheduleFrame();
    }
  }

  void _flushPendingPreciseScroll() {
    if (_scrollFrameCallbackId != null) {
      SchedulerBinding.instance.cancelFrameCallbackWithId(_scrollFrameCallbackId!);
      _scrollFrameCallbackId = null;
    }
    final pos = _pendingScrollPos;
    final dx = _pendingScrollDx;
    final dy = _pendingScrollDy;
    final modifiers = _pendingScrollModifiers;
    _pendingScrollPos = null;
    _pendingScrollDx = 0.0;
    _pendingScrollDy = 0.0;
    _pendingScrollModifiers = 0;

    if (!mounted || pos == null || (dx == 0.0 && dy == 0.0)) return;
    final phase = _panZoomBeganSent ? _kCefWheelPhaseChanged : _kCefWheelPhaseBegan;
    _panZoomBeganSent = true;
    unawaited(_controller._setScrollDelta(
      pos,
      dx,
      dy,
      modifiers: modifiers,
      isPrecise: true,
      phase: phase,
    ));
  }

  @override
  Widget build(BuildContext context) {
    return SizedBox.expand(key: _key, child: _buildInner());
  }

  Widget _buildInner() {
    return NotificationListener<SizeChangedLayoutNotification>(
      onNotification: (notification) {
        _reportSurfaceSize(context);
        return true;
      },
      child: SizeChangedLayoutNotifier(
        child: Focus(
          debugLabel: 'webview cef',
          focusNode: _focusNode,
          autofocus: false,
          onFocusChange: (focused) {
            if (focused) {
              _reportSurfaceSize(context);
              attachTextInputClient(context);
              unawaited(_controller._focusNative());
            } else {
              detachTextInputClient();
              unawaited(_controller._unfocus());
            }
          },
          onKeyEvent: _handleKeyEvent,
          child: Listener(
            behavior: HitTestBehavior.opaque,
            onPointerHover: (ev) {
              _controller._cursorMove(
                ev.localPosition,
                modifiers: _currentModifiers(ev.buttons),
              );
            },
            onPointerDown: (ev) {
              // Apply focus synchronously before this PointerDownEvent bubbles
              // to TapRegionSurface (e.g. TextField.onTapOutside -> unfocus()),
              // otherwise the previous TextField's unfocus() would overwrite
              // FocusManager._markedForFocus and force a second click.
              // Applying synchronously also guarantees native focus() is sent
              // strictly before cursorClickDown().
              if (!_focusNode.hasFocus) {
                _focusNode.requestFocus();
                FocusManager.instance.applyFocusChangesIfNeeded();
              }
              final button = _resolveMouseButton(ev.buttons);
              final clickCount = _computeClickCount(button, ev.localPosition);
              _pointerButtons[ev.pointer] = button;
              _pointerClickCounts[ev.pointer] = clickCount;
              _controller._cursorClickDown(
                ev.localPosition,
                button: button,
                clickCount: clickCount,
                modifiers: _currentModifiers(ev.buttons),
              );
            },
            onPointerUp: (ev) {
              final button = _pointerButtons.remove(ev.pointer) ?? 0;
              final clickCount = _pointerClickCounts.remove(ev.pointer) ?? 1;
              _controller._cursorClickUp(
                ev.localPosition,
                button: button,
                clickCount: clickCount,
                modifiers: _currentModifiers(ev.buttons),
              );
            },
            onPointerCancel: (ev) {
              _pointerButtons.remove(ev.pointer);
              _pointerClickCounts.remove(ev.pointer);
              _controller._cursorCancel();
            },
            onPointerMove: (ev) {
              _controller._cursorDragging(
                ev.localPosition,
                modifiers: _currentModifiers(ev.buttons),
              );
            },
            onPointerSignal: (signal) {
              if (signal is PointerScrollEvent) {
                var dx = signal.scrollDelta.dx;
                var dy = signal.scrollDelta.dy;
                if (_shouldUpdateZoomLevel()) {
                  if (dy != 0.0) {
                    _controller._increaseZoomLevel(
                      dy > 0 ? -kZoomLevelUnit : kZoomLevelUnit,
                    );
                  }
                  return;
                }

                // Flutter Windows divides WM_MOUSEWHEEL pixel offsets by DPR in
                // PointerEventConverter; multiply back so 1 wheel notch matches
                // Chrome's CSS pixel scroll distance across all DPI scales.
                if (Platform.isWindows) {
                  final dpr = MediaQuery.maybeOf(context)?.devicePixelRatio ??
                      PlatformDispatcher.instance.implicitView?.devicePixelRatio ??
                      1.0;
                  dx *= dpr;
                  dy *= dpr;
                }

                if (!Platform.isMacOS) {
                  dx = -dx;
                  dy = -dy;
                }
                if (dx != 0.0 || dy != 0.0) {
                  unawaited(_controller._setScrollDelta(
                    signal.localPosition,
                    dx,
                    dy,
                    modifiers: _currentModifiers(signal.buttons),
                    isPrecise: false,
                    phase: _kCefWheelPhaseNone,
                  ));
                }
              }
            },
            onPointerPanZoomStart: (event) {
              _flushPendingPreciseScroll();
              _panZoomBeganSent = false;
            },
            onPointerPanZoomUpdate: (event) {
              _enqueuePreciseScrollDelta(
                event.localPosition,
                event.panDelta.dx,
                event.panDelta.dy,
                modifiers: _currentModifiers(),
              );
            },
            onPointerPanZoomEnd: (event) {
              _flushPendingPreciseScroll();
              if (_panZoomBeganSent) {
                _panZoomBeganSent = false;
                unawaited(_controller._setScrollDelta(
                  event.localPosition,
                  0.0,
                  0.0,
                  modifiers: _currentModifiers(),
                  isPrecise: true,
                  phase: _kCefWheelPhaseEnded,
                ));
              }
            },
            child: ValueListenableBuilder<CursorType>(
              valueListenable: _controller._cursorType,
              child: FutureBuilder(
                future: _controller._textureIdCompleter.future,
                builder: (context, snapshot) {
                  return snapshot.hasData
                      ? RepaintBoundary(child: Texture(textureId: snapshot.data!))
                      : Container();
                },
              ),
              builder: (context, value, child) {
                return MouseRegion(
                  cursor: value.transform,
                  onExit: (ev) {
                    _controller._cursorLeave(
                      ev.localPosition,
                      modifiers: _currentModifiers(ev.buttons),
                    );
                  },
                  child: child,
                );
              },
            ),
          ),
        ),
      ),
    );
  }

  KeyEventResult _handleKeyEvent(FocusNode node, KeyEvent event) {
    final keyboard = HardwareKeyboard.instance;

    // Allow OS-level window close / quit shortcuts to propagate normally.
    if (Platform.isWindows &&
        keyboard.isAltPressed &&
        event.logicalKey == LogicalKeyboardKey.f4) {
      return KeyEventResult.ignored;
    }
    if (Platform.isMacOS &&
        keyboard.isMetaPressed &&
        event.logicalKey == LogicalKeyboardKey.keyQ) {
      return KeyEventResult.ignored;
    }

    if (_shouldUpdateZoomLevel()) {
      final isZoomIn = event.logicalKey == LogicalKeyboardKey.equal ||
          event.logicalKey == LogicalKeyboardKey.add ||
          event.logicalKey == LogicalKeyboardKey.numpadAdd;
      final isZoomOut = event.logicalKey == LogicalKeyboardKey.minus ||
          event.logicalKey == LogicalKeyboardKey.numpadSubtract;

      if (isZoomIn) {
        if (event is KeyDownEvent || event is KeyRepeatEvent) {
          _controller._increaseZoomLevel(kZoomLevelUnit);
        }
        return KeyEventResult.handled;
      }
      if (isZoomOut) {
        if (event is KeyDownEvent || event is KeyRepeatEvent) {
          _controller._increaseZoomLevel(-kZoomLevelUnit);
        }
        return KeyEventResult.handled;
      }
    }

    // Consume keys while WebView is focused so Flutter does not steal Tab focus
    // traversal, trigger conflicting Shortcuts/Actions, or dispatch duplicate
    // WM_CHAR events to TextInputPlugin.
    if (Platform.isWindows) {
      return KeyEventResult.handled;
    }

    return KeyEventResult.ignored;
  }

  static const kZoomLevelUnit = 0.25;
  bool _shouldUpdateZoomLevel() =>
      _controller.allowShortcutZoom &&
      HardwareKeyboard.instance.isControlPressed &&
      !HardwareKeyboard.instance.isAltPressed;

  void _reportSurfaceSize(BuildContext context) async {
    final box = _key.currentContext?.findRenderObject() as RenderBox?;
    if (box != null && box.attached) {
      final dpi = MediaQuery.of(context).devicePixelRatio;
      await _controller.ready;
      if (!mounted || !box.attached) return;
      final translation = box.getTransformTo(null).getTranslation();
      unawaited(_controller._setSize(
        dpi,
        Size(box.size.width, box.size.height),
        Offset(translation.x, translation.y),
      ));
    }
  }
}
