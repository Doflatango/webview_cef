part of webview;

mixin _WebViewTextInput implements DeltaTextInputClient {
  String _composingText = '';

  WebViewController get _imeController;

  @override
  TextEditingValue? currentTextEditingValue;

  @override
  AutofillScope? currentAutofillScope;

  TextInputConnection? _textInputConnection;

  void attachTextInputClient(BuildContext context) {
    detachTextInputClient();
    currentTextEditingValue = TextEditingValue.empty;
    _textInputConnection = TextInput.attach(
      this,
      TextInputConfiguration(
        viewId: View.of(context).viewId,
        enableDeltaModel: true,
      ),
    );
    _textInputConnection!.setEditingState(TextEditingValue.empty);
    _textInputConnection!.show();
  }

  void detachTextInputClient() {
    if (_composingText.isNotEmpty) {
      _composingText = '';
      if (!Platform.isWindows) {
        _imeController._imeCancelComposition();
      }
    }
    _textInputConnection?.close();
    _textInputConnection = null;
    currentTextEditingValue = null;
  }

  void updateIMEComposionPosition(
    double x,
    double y,
    double width,
    double height,
    Offset offset,
  ) {
    final connection = _textInputConnection;
    if (connection == null || !connection.attached) return;

    final caretWidth = width > 0 ? width : 1.0;
    final caretHeight = height > 0 ? height : 16.0;
    final top = (y - caretHeight).clamp(0.0, double.infinity);

    connection.setEditableSizeAndTransform(
      Size(caretWidth, caretHeight),
      Matrix4.translationValues(offset.dx, offset.dy, 0),
    );
    final caretRect = Rect.fromLTWH(x, top, caretWidth, caretHeight);
    connection.setComposingRect(caretRect);
    connection.setCaretRect(caretRect);
  }

  void _resetPlatformEditingState() {
    currentTextEditingValue = TextEditingValue.empty;
    final connection = _textInputConnection;
    if (connection != null && connection.attached) {
      connection.setEditingState(TextEditingValue.empty);
    }
  }

  @override
  void updateEditingValueWithDeltas(List<TextEditingDelta> textEditingDeltas) {
    // On Windows, keyboard and IME events (WM_IME_* / WM_CHAR) are handled
    // natively in FlutterViewSubclassProc and forwarded directly to CEF.
    // We keep the TextInputConnection alive so the Flutter engine keeps the
    // HWND's IMM context enabled, and reset the engine buffer to prevent growth.
    if (Platform.isWindows) {
      _resetPlatformEditingState();
      return;
    }

    var value = currentTextEditingValue ?? TextEditingValue.empty;
    for (final d in textEditingDeltas) {
      final wasComposing = _composingText.isNotEmpty;
      value = d.apply(value);
      currentTextEditingValue = value;

      if (value.composing.isValid && !value.composing.isCollapsed) {
        final composing = value.composing.textInside(value.text);
        _composingText = composing;
        _imeController._imeSetComposition(composing);
      } else if (d is TextEditingDeltaInsertion) {
        if (d.textInserted.isNotEmpty) {
          _composingText = '';
          _imeController._imeCommitText(d.textInserted);
          _resetPlatformEditingState();
          value = TextEditingValue.empty;
        }
      } else if (d is TextEditingDeltaReplacement) {
        if (d.replacementText.isNotEmpty) {
          _composingText = '';
          _imeController._imeCommitText(d.replacementText);
          _resetPlatformEditingState();
          value = TextEditingValue.empty;
        } else if (wasComposing) {
          _composingText = '';
          _imeController._imeCancelComposition();
          _resetPlatformEditingState();
          value = TextEditingValue.empty;
        }
      } else if (d is TextEditingDeltaDeletion) {
        if (wasComposing) {
          _composingText = '';
          _imeController._imeCancelComposition();
          _resetPlatformEditingState();
          value = TextEditingValue.empty;
        }
      } else if (d is TextEditingDeltaNonTextUpdate) {
        if (wasComposing) {
          _composingText = '';
          _imeController._imeFinishComposingText();
          _resetPlatformEditingState();
          value = TextEditingValue.empty;
        }
      }
    }
  }

  @override
  void didChangeInputControl(TextInputControl? oldControl, TextInputControl? newControl) {}

  @override
  void connectionClosed() {
    _textInputConnection = null;
    currentTextEditingValue = null;
    if (_composingText.isNotEmpty) {
      _composingText = '';
      if (!Platform.isWindows) {
        _imeController._imeCancelComposition();
      }
    }
  }

  @override
  void insertTextPlaceholder(Size size) {}

  @override
  void performAction(TextInputAction action) {}

  @override
  void performPrivateCommand(String action, Map<String, dynamic> data) {}

  @override
  void performSelector(String selectorName) {}

  @override
  void removeTextPlaceholder() {}

  @override
  void showAutocorrectionPromptRect(int start, int end) {}

  @override
  void showToolbar() {}

  @override
  void updateEditingValue(TextEditingValue value) {}

  @override
  void updateFloatingCursor(RawFloatingCursorPoint point) {}

  @override
  void insertContent(KeyboardInsertedContent content) {}
}
