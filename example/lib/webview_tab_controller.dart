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
    _tabs.removeWhere((t) => t.id == id);
    notifyListeners();
  }
}

class WebViewTabController extends ChangeNotifier {
  static int _id = 0;

  final int id;
  bool _hidden = false;
  bool get hidden => _hidden;
  set hidden(v) {
    _hidden = v;
    notifyListeners();
  }

  String _title = '';
  String get title => _title;
  set title(v) {
    _title = v;
    notifyListeners();
  }

  WebViewTabController({
    bool hidden = false,
    required this.webViewController,
  }) : id = ++_id, _hidden = hidden;

  final WebViewController webViewController;
}
