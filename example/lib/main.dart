import 'dart:async';

import 'package:flutter/material.dart';
import 'package:webview_cef/webview_cef.dart';
import 'package:path_provider/path_provider.dart';
import 'package:path/path.dart';
import 'package:provider/provider.dart';

import 'scroll_benchmark.dart';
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
                  key: ValueKey(t.id),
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
  final GlobalKey _webViewKey = GlobalKey();
  bool _pdfBackgroundsEnabled = true;
  bool _isBenchmarking = false;

  Future<void> _runScrollBenchmark(ScrollBenchmarkMode mode) async {
    if (_isBenchmarking) return;
    if (widget.webViewTabController.hidden) {
      ScaffoldMessenger.of(this.context).showSnackBar(
        const SnackBar(content: Text('请先 Attach WebView 再开始压测')),
      );
      return;
    }

    setState(() => _isBenchmarking = true);
    try {
      final renderBox = _webViewKey.currentContext?.findRenderObject() as RenderBox?;
      final viewportSize = (renderBox != null && renderBox.hasSize)
          ? renderBox.size
          : MediaQuery.of(this.context).size;
      final dpr = MediaQuery.of(this.context).devicePixelRatio;

      final result = await ScrollBenchmarkRunner.run(
        controller: _controller,
        viewportLogicalSize: viewportSize,
        devicePixelRatio: dpr,
        mode: mode,
      );

      debugPrint('[benchmark] Report written to ${result.reportPath}');
      if (!mounted) return;
      ScaffoldMessenger.of(this.context).showSnackBar(
        SnackBar(
          duration: const Duration(seconds: 8),
          content: Text(
            '压测完成 | Paint: ${result.paintFps.toStringAsFixed(1)} fps, '
            'Consume: ${result.consumeFps.toStringAsFixed(1)} fps, '
            'Flutter: ${result.flutterFps.toStringAsFixed(1)} fps, '
            'Raster P95: ${result.rasterP95Ms.toStringAsFixed(1)} ms, '
            'CPU: ${result.cpuPercent.toStringAsFixed(1)}%\n'
            '报告已保存: ${result.reportPath}',
          ),
        ),
      );
    } catch (e) {
      debugPrint('[benchmark] Failed: $e');
      if (!mounted) return;
      ScaffoldMessenger.of(this.context).showSnackBar(
        SnackBar(content: Text('压测失败: $e')),
      );
    } finally {
      if (mounted) {
        setState(() => _isBenchmarking = false);
      }
    }
  }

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

  void _bindUrlCallback(WebViewTabController tabController) {
    tabController.webViewController.onUrlChanged = (url) {
      tabController.currentUrl = url;
      if (mounted) {
        _textController.text = url;
      }
    };
  }

  @override
  void initState() {
    super.initState();
    initPlatformState();
  }

  @override
  void dispose() {
    widget.webViewTabController.webViewController.onUrlChanged = null;
    _textController.dispose();
    super.dispose();
  }

  @override
  void didUpdateWidget(covariant BrowserView oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.webViewTabController != widget.webViewTabController) {
      oldWidget.webViewTabController.webViewController.onUrlChanged = null;
      _textController.text = widget.webViewTabController.currentUrl;
      _bindUrlCallback(widget.webViewTabController);
    }
  }

  // Platform messages are asynchronous, so we initialize in an async method.
  Future<void> initPlatformState() async {
    _textController.text = widget.webViewTabController.currentUrl;
    _bindUrlCallback(widget.webViewTabController);

    // await _controller.initialize();
    await _controller.ready;
    if (!mounted) return;
    if (!widget.webViewTabController.initialLoadDone) {
      widget.webViewTabController.initialLoadDone = true;
      await _controller.loadUrl(_textController.text);
    }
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
              child: _isBenchmarking
                  ? const Padding(
                      padding: EdgeInsets.symmetric(horizontal: 14),
                      child: Center(
                        child: SizedBox(
                          width: 20,
                          height: 20,
                          child: CircularProgressIndicator(strokeWidth: 2),
                        ),
                      ),
                    )
                  : Row(
                      mainAxisSize: MainAxisSize.min,
                      children: [
                        IconButton(
                          tooltip: '一键滚动压测当前页面 (5s → benchmark/*.md)',
                          icon: const Icon(Icons.speed),
                          onPressed: () => _runScrollBenchmark(ScrollBenchmarkMode.currentPage),
                        ),
                        IconButton(
                          tooltip: '一键滚动压测内置高压测试页 (5s → benchmark/*.md)',
                          icon: const Icon(Icons.science),
                          onPressed: () => _runScrollBenchmark(ScrollBenchmarkMode.stressTestPage),
                        ),
                      ],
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
        if (!hidden) {
          return Expanded(
            child: SizedBox.expand(
              key: _webViewKey,
              child: WebView(_controller),
            ),
          );
        }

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
