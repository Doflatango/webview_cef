part of webview;

typedef TitleChangeCallback = void Function(String title);
typedef UrlChangeCallback = void Function(String url);
typedef CefQueryCallback = void Function({String? request});
typedef ScrollOffsetChangedCallback = void Function(double x, double y);
typedef LoadingProgressChangedCallback = void Function(double v);
typedef LoadingStateChangedCallback = void Function(bool isLoading);
typedef LoadStartCallback = void Function(String url);
typedef LoadEndCallback = void Function(int statusCode);
typedef LoadErrorCallback = void Function(int code, String text, String url);

const MethodChannel _pluginChannel = MethodChannel("webview_cef");
bool _hasCallStartCEF = false;
final _cefStarted = Completer();

_startCEF() async {
  if (!_hasCallStartCEF) {
    _hasCallStartCEF = true;

    _pluginChannel.setMethodCallHandler((call) async {
      if (call.method == 'onCEFInitialized' && !_cefStarted.isCompleted) {
        _cefStarted.complete();
      }
    });

    _pluginChannel.invokeMethod('startCEF', {
      'cachePath': GlobalCefSettings.cachePath,
      'rootCachePath': GlobalCefSettings.rootCachePath,
      'enableGpuAcceleration': GlobalCefSettings.enableGpuAcceleration,
      'backgroundColor': GlobalCefSettings.backgroundColor,
    });
  }

  await _cefStarted.future;
}

const _kEventTitleChanged = "titleChanged";
const _kEventURLChanged = "urlChanged";
const _kEventCursorChanged = "cursorChanged";
const _kEventScrollOffsetChanged = "scrollOffsetChanged";
const _kEventLoadingProgressChanged = "loadingProgressChanged";
const _kEventLoadingStateChanged = "loadingStateChanged";
const _kEventLoadStart = "loadStart";
const _kEventLoadEnd = "loadEnd";
const _kEventLoadError = "loadError";
const _kIMEComposionPositionChanged = "imeComposionPositionChanged";
const _kEventAsyncChannelMessage = 'asyncChannelMessage';
const _kEventTakeFocus = "takeFocus";
const _kEventTextInputModeChanged = "textInputModeChanged";

class WebViewController extends ChangeNotifier {
  static int _id = 0;

  final Completer<void> _creatingCompleter = Completer<void>();
  bool _isInitialized = false;
  bool _channelsReady = false;

  bool _headless = false;
  bool get isHeadless => _headless;

  late final int _browserID;
  int get browserID => _browserID;

  Completer<int> _textureIdCompleter = Completer();
  bool _isDisposed = false;
  late final MethodChannel _broswerChannel;
  late final EventChannel _eventChannel;
  StreamSubscription? _eventStreamSubscription;

  final ValueNotifier<CursorType> _cursorType = ValueNotifier(CursorType.pointer);

  Future<void> get ready => _creatingCompleter.future;

  TitleChangeCallback? onTitleChanged;
  UrlChangeCallback? onUrlChanged;

  ScrollOffsetChangedCallback? _onScrollOffsetChanged;
  ScrollOffsetChangedCallback? get onScrollOffsetChanged => _onScrollOffsetChanged;
  set onScrollOffsetChanged(ScrollOffsetChangedCallback? callback) {
    final wasEnabled = _onScrollOffsetChanged != null;
    final isEnabled = callback != null;
    _onScrollOffsetChanged = callback;
    if (wasEnabled != isEnabled && _channelsReady && !_isDisposed) {
      unawaited(_broswerChannel.invokeMethod('setScrollOffsetTrackingEnabled', isEnabled));
    }
  }

  /// Called when the overall page loading progress has changed.
  /// progress ranges from 0.0 to 1.0.
  LoadingProgressChangedCallback? onLoadingProgressChanged;

  /// Called when the loading state has changed. This callback will be executed
  /// twice -- once when loading is initiated either programmatically or by user
  /// action, and once when loading is terminated due to completion, cancellation
  /// of failure. It will be called before any calls to OnLoadStart and after all
  /// calls to OnLoadError and/or OnLoadEnd.
  LoadingStateChangedCallback? onLoadingStateChanged;

  LoadStartCallback? onLoadStart;
  LoadEndCallback? onLoadEnd;
  LoadErrorCallback? onLoadError;
  CefQueryCallback? onCefQuery;

  WebViewController({
    bool headless = false,
    bool allowDragging = true,
  })  : _headless = headless,
        _allowDragging = allowDragging;

  /// Initializes the underlying platform view.
  Future<void> initialize() async {
    assert(!_isDisposed);

    if (_isDisposed || _isInitialized) return;
    _isInitialized = true;

    await _startCEF();
    if (_isDisposed) return;

    try {
      _browserID = ++_id;
      _broswerChannel = MethodChannel('webview_cef/$_browserID');
      _broswerChannel.setMethodCallHandler(_methodCallhandler);

      final createBrowserArgs = {
        'browserID': _browserID,
        'headless': _headless,
        'dpi': PlatformDispatcher.instance.implicitView?.devicePixelRatio,
      };
      final textureId = await _pluginChannel.invokeMethod<int>('createBrowser', createBrowserArgs) ?? 0;
      if (_isDisposed) {
        await _creatingCompleter.future;
        await _broswerChannel.invokeMethod('dispose');
        return;
      }
      if (textureId != 0 && !_textureIdCompleter.isCompleted) {
        _textureIdCompleter.complete(textureId);
      }
      _eventChannel = EventChannel('webview_cef/$_browserID/events');
      _eventStreamSubscription = _eventChannel.receiveBroadcastStream().listen(_handleBrowserEvents);
      _channelsReady = true;

      if (_allowShortcutZoom) {
        unawaited(_broswerChannel.invokeMethod('setAllowShortcutZoom', true));
      }
      if (!_allowDragging) {
        unawaited(_broswerChannel.invokeMethod('setAllowDragging', false));
      }
      if (_onScrollOffsetChanged != null) {
        unawaited(_broswerChannel.invokeMethod('setScrollOffsetTrackingEnabled', true));
      }
      if (_pendingNativeFocus) {
        _pendingNativeFocus = false;
        unawaited(_broswerChannel.invokeMethod('focus'));
      }
    } on PlatformException catch (e) {
      if (!_creatingCompleter.isCompleted) {
        _creatingCompleter.completeError(e);
      }
    }
    if (!_isDisposed) {
      notifyListeners();
    }

    return _creatingCompleter.future;
  }

  Future<void> deattachView() async {
    if (_isDisposed || _headless) return;

    _headless = true;
    _textureIdCompleter = Completer();
    if (_channelsReady) {
      await _broswerChannel.invokeMethod<int>('deattachView');
    }
    if (!_isDisposed) {
      notifyListeners();
    }
  }

  Future<void> attachView() async {
    if (_isDisposed || !_headless) return;

    _headless = false;
    if (_channelsReady) {
      final tid = await _broswerChannel.invokeMethod<int>('attachView');
      if (tid != null && !_textureIdCompleter.isCompleted) {
        _textureIdCompleter.complete(tid);
      }
    }
    if (!_isDisposed) {
      notifyListeners();
    }
  }

  Future<void> invalidate() async {
    if (_isDisposed || !_channelsReady) return;
    await _broswerChannel.invokeMethod<int>('invalidate');
  }

  /// Starts native C++ OSR render benchmark instrumentation on this browser.
  Future<void> startRenderBenchmark() async {
    if (!_isBrowserReady) return;
    await _broswerChannel.invokeMethod('startRenderBenchmark');
  }

  /// Stops native C++ OSR render benchmark instrumentation and returns
  /// collected paint/consume FPS, lock wait, copy, upload hold, and process metrics.
  Future<Map<String, dynamic>?> stopRenderBenchmark() async {
    if (!_isBrowserReady) return null;
    final raw = await _broswerChannel.invokeMethod<dynamic>('stopRenderBenchmark');
    if (raw is! Map) return null;
    return _deepConvertMap(raw);
  }

  /// Dispatches a mouse-wheel scroll delta through the same native OSR path
  /// used by user scroll interactions.
  Future<void> sendScrollDelta(
    Offset position,
    int dx,
    int dy, {
    int modifiers = 0,
  }) =>
      _setScrollDelta(
        position,
        dx.toDouble(),
        dy.toDouble(),
        modifiers: modifiers,
      );

  static Map<String, dynamic> _deepConvertMap(Map<dynamic, dynamic> input) {
    final result = <String, dynamic>{};
    input.forEach((key, value) {
      result[key.toString()] = _deepConvertValue(value);
    });
    return result;
  }

  static dynamic _deepConvertValue(dynamic value) {
    if (value is Map) {
      return _deepConvertMap(value);
    }
    if (value is List) {
      return value.map(_deepConvertValue).toList();
    }
    return value;
  }

  Future<dynamic> _methodCallhandler(MethodCall call) async {
    switch (call.method) {
      case 'onBrowserCreated':
        if (!_creatingCompleter.isCompleted) {
          _creatingCompleter.complete();
        }
        return null;
      case 'onCefQuery':
        if (!_isDisposed) {
          onCefQuery?.call(request: call.arguments);
        }
        return null;
    }

    return null;
  }

  void _handleBrowserEvents(dynamic event) {
    if (_isDisposed) return;
    final m = event as Map<dynamic, dynamic>;
    switch (m['type']) {
      case _kEventURLChanged:
        onUrlChanged?.call(m['value'] as String);
        return;
      case _kEventTitleChanged:
        onTitleChanged?.call(m['value'] as String);
        return;
      case _kEventCursorChanged:
        final idx = m['value'] as int;
        if (idx >= 0 && idx < CursorType.values.length) {
          _cursorType.value = CursorType.values[idx];
        }
        return;
      case _kEventScrollOffsetChanged:
        final offset = m['value'] as Map<dynamic, dynamic>;
        onScrollOffsetChanged?.call(offset['x'] as double, offset['y'] as double);
        return;
      case _kEventLoadingProgressChanged:
        onLoadingProgressChanged?.call(m['value'] as double);
        return;
      case _kEventLoadingStateChanged:
        onLoadingStateChanged?.call(m['value'] as bool);
        return;
      case _kEventLoadStart:
        onLoadStart?.call(m['value'] as String);
        return;
      case _kEventLoadEnd:
        onLoadEnd?.call(m['value'] as int);
        return;
      case _kEventLoadError:
        final data = m['value'] as Map<dynamic, dynamic>;
        onLoadError?.call(
          data['errorCode'] as int,
          data['errorText'] as String,
          data['failedUrl'] as String,
        );
        return;
      case _kIMEComposionPositionChanged:
        final pos = m['value'] as Map<dynamic, dynamic>;
        _onIMEComposionPositionChanged?.call(
          (pos['x'] as int).toDouble(),
          (pos['y'] as int).toDouble(),
          ((pos['width'] as int?) ?? 1).toDouble(),
          ((pos['height'] as int?) ?? 16).toDouble(),
        );
        return;
      case _kEventTakeFocus:
        _onTakeFocus?.call(m['value'] as bool);
        return;
      case _kEventTextInputModeChanged:
        _onTextInputModeChanged?.call(m['value'] as bool);
        return;
      case _kEventAsyncChannelMessage:
        _AsyncChannelMessageManager.handleChannelEvents(m['value']);
        return;
      default:
    }
  }

  void Function(double x, double y, double width, double height)? _onIMEComposionPositionChanged;
  void Function(bool next)? _onTakeFocus;
  void Function(bool editable)? _onTextInputModeChanged;
  VoidCallback? _onFocusRequested;
  bool _pendingNativeFocus = false;

  @override
  Future<void> dispose() async {
    if (_isDisposed) return;
    _isDisposed = true;
    if (_channelsReady) {
      await _creatingCompleter.future;
      await _broswerChannel.invokeMethod('dispose');
    }
    await _eventStreamSubscription?.cancel();
    _cursorType.dispose();
    super.dispose();
  }

  /// Loads the given [url].
  Future<void> loadUrl(String url) async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    return _broswerChannel.invokeMethod('loadUrl', url);
  }

  Future<String?> getUrl() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return null;

    return _broswerChannel.invokeMethod('getUrl');
  }

  Future<void> stopLoad() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    return _broswerChannel.invokeMethod('stopLoad');
  }

  /// Reloads the current document.
  Future<void> reload() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    return _broswerChannel.invokeMethod('reload');
  }

  Future<bool> canGoForward() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return false;

    return await _broswerChannel.invokeMethod('canGoForward');
  }

  Future<void> goForward() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    return _broswerChannel.invokeMethod('goForward');
  }

  Future<bool> canGoBack() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return false;

    return await _broswerChannel.invokeMethod('canGoBack');
  }

  Future<void> goBack() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    return _broswerChannel.invokeMethod('goBack');
  }

  Future<dynamic> evaluateJavaScript(String code, [bool throwEvalError = false]) async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    final message = EvaluateJavaScriptMessage(code, throwEvalError: throwEvalError);
    return _AsyncChannelMessageManager.invokeMethod(_broswerChannel, message);
  }

  /// If true, allows "Ctrl + +/-" and "Ctrl + mouse wheel" to control page scaling
  bool _allowShortcutZoom = false;
  bool get allowShortcutZoom => _allowShortcutZoom;
  set allowShortcutZoom(bool value) {
    if (_allowShortcutZoom == value) return;
    _allowShortcutZoom = value;
    if (_channelsReady && !_isDisposed) {
      unawaited(_broswerChannel.invokeMethod('setAllowShortcutZoom', value));
    }
  }

  /// If false, disables HTML5 / element drag-and-drop inside the WebView
  /// (text selection and scrollbar dragging remain unaffected).
  bool _allowDragging = true;
  bool get allowDragging => _allowDragging;
  set allowDragging(bool value) {
    if (_allowDragging == value) return;
    _allowDragging = value;
    if (_channelsReady && !_isDisposed) {
      unawaited(_broswerChannel.invokeMethod('setAllowDragging', value));
    }
  }

  double _zoomLevel = 1.0;
  Future<double?> getZoomLevel() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return null;

    final v = await _broswerChannel.invokeMethod<double>('getZoomLevel');
    if (v != null) _zoomLevel = v;
    return v;
  }

  Future<void> setZoomLevel(double level) async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    await _broswerChannel.invokeMethod('setZoomLevel', level);
    _zoomLevel = level;
  }

  Future<void> _increaseZoomLevel(double dz) => setZoomLevel(_zoomLevel + dz);

  Future<void> openDevTools() async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return;

    return _broswerChannel.invokeMethod('openDevTools');
  }

  /// Prints current page as PDF file.
  /// If successes, returns true and file will be saved at [filepath].
  /// The output paper size can be specified by [pageWidth] and [pageHeight] in
  /// microns, if either of these values is less than or equal to zero then the
  /// default paper size (Letter, 8.5 x 11 inches) will be used.
  /// Set [backgroundsEnabled] to true to print background graphics or false to
  /// not print background graphics.
  Future<bool> printToPDF({
    required String filepath,
    int? pageWidth,
    int? pageHeight,
    bool backgroundsEnabled = true,
  }) async {
    assert(!_isDisposed);
    if (_isDisposed || !_channelsReady) return false;

    return (await _broswerChannel.invokeMethod<bool>('printToPDF', {
      'path': filepath,
      'pageWidth': pageWidth,
      'pageHeight': pageHeight,
      'backgroundsEnabled': backgroundsEnabled,
    })) ?? false;
  }

  /// Requests focus on the attached WebView widget (keeping Flutter and CEF focus in sync).
  Future<void> focus() async {
    assert(!_isDisposed);
    if (_isDisposed) return;

    if (_onFocusRequested != null) {
      _onFocusRequested!.call();
      return;
    }
    return _focusNative();
  }

  Future<void> _focusNative() async {
    if (_isDisposed) return;
    if (!_channelsReady) {
      _pendingNativeFocus = true;
      return;
    }

    return _broswerChannel.invokeMethod('focus');
  }

  Future<void> _unfocus() async {
    _pendingNativeFocus = false;
    if (_isDisposed || !_channelsReady) return;

    return _broswerChannel.invokeMethod('unfocus');
  }

  bool get _isBrowserReady =>
      !_isDisposed && _channelsReady && _creatingCompleter.isCompleted;

  /// Moves the virtual cursor to [position].
  Future<void> _cursorMove(Offset position, {int modifiers = 0}) async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod(
      'cursorMove',
      [position.dx.round(), position.dy.round(), modifiers],
    );
  }

  Future<void> _cursorDragging(Offset position, {int modifiers = 0}) async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod(
      'cursorDragging',
      [position.dx.round(), position.dy.round(), modifiers],
    );
  }

  Future<void> _cursorLeave(Offset position, {int modifiers = 0}) async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod(
      'cursorLeave',
      [position.dx.round(), position.dy.round(), modifiers],
    );
  }

  Future<void> _cursorCancel() async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod('cursorCancel');
  }

  Future<void> _cursorClickDown(
    Offset position, {
    int button = 0,
    int clickCount = 1,
    int modifiers = 0,
  }) async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod(
      'cursorClickDown',
      [position.dx.round(), position.dy.round(), button, clickCount, modifiers],
    );
  }

  Future<void> _cursorClickUp(
    Offset position, {
    int button = 0,
    int clickCount = 1,
    int modifiers = 0,
  }) async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod(
      'cursorClickUp',
      [position.dx.round(), position.dy.round(), button, clickCount, modifiers],
    );
  }

  /// Sets the horizontal and vertical scroll delta.
  Future<void> _setScrollDelta(
    Offset position,
    double dx,
    double dy, {
    int modifiers = 0,
    bool isPrecise = false,
    int phase = 0,
  }) async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod(
      'setScrollDelta',
      [position.dx, position.dy, dx, dy, modifiers, isPrecise, phase],
    );
  }

  /// Sets the surface size to the provided [size].
  Future<void> _setSize(double dpi, Size size, Offset viewOffset) async {
    if (!_isBrowserReady) return;

    return _broswerChannel.invokeMethod(
      'setSize',
      [dpi, size.width, size.height, viewOffset.dx, viewOffset.dy],
    );
  }

  Future<void> _imeSetComposition(String text) async {
    if (!_isBrowserReady) return;
    return _broswerChannel.invokeMethod('imeSetComposition', text);
  }

  Future<void> _imeCommitText(String text) async {
    if (!_isBrowserReady) return;
    return _broswerChannel.invokeMethod('imeCommitText', text);
  }

  Future<void> _imeFinishComposingText() async {
    if (!_isBrowserReady) return;
    return _broswerChannel.invokeMethod('imeFinishComposingText');
  }

  Future<void> _imeCancelComposition() async {
    if (!_isBrowserReady) return;
    return _broswerChannel.invokeMethod('imeCancelComposition');
  }
}
