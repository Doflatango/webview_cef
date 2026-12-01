import 'dart:async';

import 'package:flutter/material.dart';
import 'package:webview_cef/webview_cef.dart';
import 'package:path_provider/path_provider.dart';
import 'package:path/path.dart';
import 'package:provider/provider.dart';

import 'webview_tab_controller.dart';

void main() {
  runApp(const MyApp());
}

class MyApp extends StatefulWidget {

  const MyApp({super.key});

  @override
  State<StatefulWidget> createState() => _MyAppState();
}

class TabTitle {
  static int _tabID = 0;

  final int tabID;
  final ValueNotifier<String> titleNotifier;

  TabTitle(String title)
    : tabID = ++_tabID,
    titleNotifier = ValueNotifier(title);
}

class _MyAppState extends State<MyApp> with SingleTickerProviderStateMixin {

  @override
  void initState() {
    super.initState();
  }

  @override
  build(BuildContext context) {
    return ChangeNotifierProvider.value(
      value: AppController.instance,
      builder: (context, _) {
        return MaterialApp(
          home: _buildWebviewTabs(),
        );
      },
    );
  }

  Widget _buildWebviewTabs() {
    return Consumer<AppController>(
      builder: (context, c, _) {
        final tabs = c.tabs;
        return DefaultTabController(
          length: tabs.length,
          child: Scaffold(
            appBar: AppBar(
              leading: PopupMenuButton(
                icon: const Icon(Icons.add_to_photos),
                itemBuilder: (BuildContext context) {
                  return [
                    PopupMenuItem(
                      child: const Text('New Tab'),
                      onTap: () => AppController.instance.newTab(),
                    ),
                    PopupMenuItem(
                      child: const Text('New Tab(Hidden)'),
                      onTap: () => AppController.instance.newTab(hidden: true),
                    ),
                  ];
                },
              ),
              title: TabBar(
                indicator: null,
                tabs: tabs.map((t) {
                  return ChangeNotifierProvider.value(
                    key: ValueKey(t.id),
                    value: t,
                    builder: (context, _) {
                      return Tab(
                        child: Row(
                          children: [
                            Expanded(
                              child: Selector<WebViewTabController, String>(
                                selector: (_, c) => c.title,
                                builder: (_, title, __) => Text(title),
                              )
                            ),
                            IconButton(
                              icon: const Icon(Icons.close),
                              onPressed: () => AppController.instance.closeTab(t.id),
                            ),
                          ],
                        ),
                      );
                    },
                  );
                }).toList(),
              ),
              // actions: [
              //   ,
              // ],
            ),
            body: TabBarView(
              children: tabs.map((t) {
                return ChangeNotifierProvider.value(
                  value: t,
                  builder: (context, child) {
                    return BrowserView(
                      key: ValueKey(t.id),
                      webViewTabController: t,
                    );
                  },
                );
              }).toList(),
            ),
          ),
        );
      },
    );
  }
}

class BrowserView extends StatefulWidget {
  final WebViewTabController webViewTabController;

  const BrowserView({
    super.key,
    required this.webViewTabController,
  });

  @override
  State<BrowserView> createState() => _BrowserViewState();
}

class _BrowserViewState extends State<BrowserView> with AutomaticKeepAliveClientMixin {
  @override
  bool get wantKeepAlive => true;

  WebViewController get _controller => widget.webViewTabController.webViewController;
  final _textController = TextEditingController();
  bool _pdfBackgroundsEnabled = true;

  // Paper sizes in microns (1 inch = 25400 microns, 1 mm = 1000 microns).
  static const int _a4WidthMicrons = 210000;
  static const int _a4HeightMicrons = 297000;
  // Mobile screen size (~390x844 CSS px @ 96 DPI).
  static const int _mobileWidthMicrons = 103188;
  static const int _mobileHeightMicrons = 223308;

  Future<void> _printToPDF({int? pageWidth, int? pageHeight}) async {
    final tempDir = await getTemporaryDirectory();
    final filepath = join(tempDir.path, 'a.pdf');
    final ok = await _controller.printToPDF(
      filepath: filepath,
      pageWidth: pageWidth,
      pageHeight: pageHeight,
      backgroundsEnabled: _pdfBackgroundsEnabled,
    );
    if (ok) {
      debugPrint('PDF file wrote at $filepath (backgroundsEnabled: $_pdfBackgroundsEnabled)');
    }
    if (!mounted) return;
    ScaffoldMessenger.of(this.context).showSnackBar(
      SnackBar(
        content: Text(ok ? 'PDF saved: $filepath' : 'Failed to export PDF'),
      ),
    );
  }

  @override
  void initState() {
    super.initState();
    initPlatformState();
  }

  @override
  dispose() {
    _controller.dispose();
    super.dispose();
  }

  @override
  didUpdateWidget(covariant BrowserView oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.webViewTabController != widget.webViewTabController) {
      _controller.onTitleChanged = (s) => widget.webViewTabController.title = s;
    }
  }

  // Platform messages are asynchronous, so we initialize in an async method.
  Future<void> initPlatformState() async {
    _textController.text = 'https://baidu.com';

    _controller.onTitleChanged = (s) => widget.webViewTabController.title = s;
    _controller.onUrlChanged = (url) => _textController.text = url;

    // await _controller.initialize();
    await _controller.ready;
    await _controller.loadUrl(_textController.text);
    // If the widget was removed from the tree while the asynchronous platform
    // message was in flight, we want to discard the reply rather than calling
    // setState to update our non-existent appearance.
    if (!mounted) return;
    setState(() {});
  }

  @override
  Widget build(BuildContext context) {
    super.build(context);
    return Column(
      children: [
        Row(
          children: [
            SizedBox(
              height: 48,
              child: MaterialButton(
                onPressed: () {
                  // _controller.invalidate();
                  _controller.deattachView();
                  widget.webViewTabController.hidden = true;
                },
                child: const Icon(Icons.access_alarm),
              ),
            ),

            SizedBox(
              height: 48,
              child: MaterialButton(
                onPressed: () {
                  _controller.reload();
                },
                child: const Icon(Icons.refresh),
              ),
            ),
            SizedBox(
              height: 48,
              child: MaterialButton(
                onPressed: () {
                  _controller.goBack();
                },
                child: const Icon(Icons.arrow_left),
              ),
            ),
            SizedBox(
              height: 48,
              child: MaterialButton(
                onPressed: () {
                  _controller.goForward();
                },
                child: const Icon(Icons.arrow_right),
              ),
            ),
            SizedBox(
              height: 48,
              child: MaterialButton(
                onPressed: () {
                  _controller.openDevTools();
                },
                child: const Icon(Icons.developer_mode),
              ),
            ),
            Expanded(
              child: TextField(
                controller: _textController,
                onSubmitted: (url) {
                  if (url.startsWith('http://')) {
                    _textController.text = url;
                    _controller.loadUrl(url);
                  } else if (url.startsWith('https://')) {
                    _textController.text = url;
                    _controller.loadUrl(url);
                  } else if (url.startsWith('chrome://')) {
                    _textController.text = url;
                    _controller.loadUrl(url);
                  } else if (url.startsWith('www.')) {
                    _textController.text = 'https://$url';
                    _controller.loadUrl('https://$url');
                  } else {
                    _textController.text = url;
                    _controller.loadUrl('https://google.com/search?q=$url');
                  }
                },
              ),
            ),
            SizedBox(
              height: 48,
              child: PopupMenuButton<String>(
                tooltip: 'Print to PDF',
                icon: const Icon(Icons.picture_as_pdf),
                onSelected: (value) {
                  switch (value) {
                    case 'default':
                      _printToPDF();
                      break;
                    case 'a4':
                      _printToPDF(
                        pageWidth: _a4WidthMicrons,
                        pageHeight: _a4HeightMicrons,
                      );
                      break;
                    case 'mobile':
                      _printToPDF(
                        pageWidth: _mobileWidthMicrons,
                        pageHeight: _mobileHeightMicrons,
                      );
                      break;
                  }
                },
                itemBuilder: (BuildContext context) {
                  return [
                    const PopupMenuItem<String>(
                      value: 'default',
                      child: Text('默认'),
                    ),
                    const PopupMenuItem<String>(
                      value: 'a4',
                      child: Text('A4 纸尺寸 (210×297mm)'),
                    ),
                    const PopupMenuItem<String>(
                      value: 'mobile',
                      child: Text('手机屏幕尺寸 (390×844)'),
                    ),
                    const PopupMenuDivider(),
                    PopupMenuItem<String>(
                      enabled: false,
                      child: StatefulBuilder(
                        builder: (context, setMenuState) {
                          return Row(
                            mainAxisAlignment: MainAxisAlignment.spaceBetween,
                            children: [
                              const Text(
                                '打印背景',
                                style: TextStyle(color: Colors.black87),
                              ),
                              Switch(
                                value: _pdfBackgroundsEnabled,
                                onChanged: (val) {
                                  setState(() => _pdfBackgroundsEnabled = val);
                                  setMenuState(() {});
                                },
                              ),
                            ],
                          );
                        },
                      ),
                    ),
                  ];
                },
              ),
            ),
          ],
        ),
        _buildMainView(),
      ],
    );
  }

  Widget _buildMainView() {
    return Selector<WebViewTabController, bool>(
      selector: (_, t) => t.hidden,
      builder: (context, hidden, _) {
        if (!hidden) return Expanded(child: WebView(_controller));

        return TextButton(
          child: const Text('Attachs to the headless WebView'),
          onPressed: () async {
            widget.webViewTabController.webViewController.attachView();
            widget.webViewTabController.hidden = false;
          },
        );
      },
    );
  }
}
