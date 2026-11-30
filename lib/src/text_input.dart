part of webview;

mixin _WebViewTextInput implements DeltaTextInputClient {
  String _composingText = '';

  @override
  TextEditingValue? currentTextEditingValue;

  @override
  AutofillScope? currentAutofillScope;

  TextInputConnection? _textInputConnection;

  attachTextInputClient(BuildContext context) {
    _textInputConnection?.close();
    _textInputConnection = TextInput.attach(this, TextInputConfiguration(viewId: View.of(context).viewId, enableDeltaModel: true));
  }

  detachTextInputClient() {
    _textInputConnection?.close();
  }

  updateIMEComposionPosition(double x, double y, Offset offset) {
    /// It always displays at the last position, which should be a bug in the Flutter engine.
    _textInputConnection?.setEditableSizeAndTransform(const Size(0, 0),
        Matrix4.translationValues(offset.dx + x, offset.dy + y, 0));
  }

  @override
  updateEditingValueWithDeltas(List<TextEditingDelta> textEditingDeltas) {
    /// Handles IME composition only
    for (var d in textEditingDeltas) {
      if (d is TextEditingDeltaInsertion) {
        // composing text
        if (d.composing.isValid) {
          if (d.selection.isCollapsed && d.selection.baseOffset == 0) {
            _pluginChannel.invokeMethod('imeCommitText', d.textInserted);
          } else {
            _composingText += d.textInserted;
            _pluginChannel.invokeMethod('imeSetComposition', _composingText);
          }
        }
      } else if (d is TextEditingDeltaReplacement) {
        if (d.composing.isValid) {
          // _composingText = d.replacementText;
          _pluginChannel.invokeMethod('imeSetComposition', d.replacementText);
        }
      } else if (d is TextEditingDeltaNonTextUpdate) {
        _pluginChannel.invokeMethod('imeFinishComposingText');
        if (_composingText.isNotEmpty) {
          _composingText = '';
        }
      } else if (d is TextEditingDeltaDeletion) {

      }
    }
  } 

  @override
  didChangeInputControl(TextInputControl? oldControl, TextInputControl? newControl) {}

  @override
  connectionClosed() {}

  @override
  insertTextPlaceholder(Size size) {}

  @override
  performAction(TextInputAction action) {}

  @override
  performPrivateCommand(String action, Map<String, dynamic> data) {}

  @override
  performSelector(String selectorName) {}

  @override
  removeTextPlaceholder() {}

  @override
  showAutocorrectionPromptRect(int start, int end) {}

  @override
  showToolbar() {}

  @override
  updateEditingValue(TextEditingValue value) {}

  @override
  updateFloatingCursor(RawFloatingCursorPoint point) {}

  @override
  void insertContent(KeyboardInsertedContent content) {}
}
