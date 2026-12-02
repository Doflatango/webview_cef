import 'dart:collection';

import 'package:flutter/material.dart';
import 'package:webview_cef/webview_cef.dart';

class AppController extends ChangeNotifier {
  static final instance = AppController();

  final List<WebViewTabController> _tabs = [];
  List<WebViewTabController> get tabs => UnmodifiableListView(_tabs);

  AppController();

  newTab({
    bool hidden = false,
  }) {
    _tabs.add(WebViewTabController(
      hidden: hidden,
      webViewController: WebViewController(headless: hidden)..initialize(),
    ));
    notifyListeners();
  }

  closeTab(int id) {
    final index = _tabs.indexWhere((t) => t.id == id);
    if (index == -1) return;
    final removed = _tabs.removeAt(index);
    notifyListeners();
    WidgetsBinding.instance.addPostFrameCallback((_) {
      removed.dispose();
    });
  }
}

class WebViewTabController extends ChangeNotifier {
  static int _id = 0;

  final int id;
  bool _isDisposed = false;
  bool initialLoadDone = false;
  String currentUrl = 'https://flutter.dev';

  bool _hidden = false;
  bool get hidden => _hidden;
  set hidden(bool v) {
    if (_isDisposed || _hidden == v) return;
    _hidden = v;
    notifyListeners();
  }

  String _title = '';
  String get title => _title;
  set title(String v) {
    if (_isDisposed || _title == v) return;
    _title = v;
    notifyListeners();
  }

  WebViewTabController({
    bool hidden = false,
    required this.webViewController,
  })  : id = ++_id,
        _hidden = hidden {
    webViewController.onTitleChanged = (s) => title = s;
  }

  final WebViewController webViewController;

  @override
  void dispose() {
    if (_isDisposed) return;
    _isDisposed = true;
    webViewController.onTitleChanged = null;
    webViewController.onUrlChanged = null;
    webViewController.dispose();
    super.dispose();
  }
}
