import 'dart:async';
import 'dart:io';
import 'dart:math' as math;
import 'dart:ui';

import 'package:flutter/foundation.dart';
import 'package:flutter/scheduler.dart';
import 'package:path/path.dart' as p;
import 'package:path_provider/path_provider.dart';
import 'package:webview_cef/webview_cef.dart';

enum ScrollBenchmarkMode {
  currentPage,
  stressTestPage,
}

class ScrollBenchmarkResult {
  final String reportPath;
  final String scenarioLabel;
  final double paintFps;
  final double consumeFps;
  final double flutterFps;
  final double rasterP95Ms;
  final double paintTotalP95Ms;
  final double cpuPercent;
  final int scrollEventsSent;
  final double scrollPeakY;

  const ScrollBenchmarkResult({
    required this.reportPath,
    required this.scenarioLabel,
    required this.paintFps,
    required this.consumeFps,
    required this.flutterFps,
    required this.rasterP95Ms,
    required this.paintTotalP95Ms,
    required this.cpuPercent,
    required this.scrollEventsSent,
    required this.scrollPeakY,
  });
}

class ScrollBenchmarkRunner {
  static const Duration defaultDuration = Duration(seconds: 5);
  static const Duration scrollTickInterval = Duration(milliseconds: 16);
  static const int scrollDeltaPerTick = 60;

  static Future<ScrollBenchmarkResult> run({
    required WebViewController controller,
    required Size viewportLogicalSize,
    required double devicePixelRatio,
    required ScrollBenchmarkMode mode,
    Duration duration = defaultDuration,
  }) async {
    await controller.ready;

    String scenarioLabel;
    if (mode == ScrollBenchmarkMode.stressTestPage) {
      scenarioLabel = 'Built-in Offline Stress Page (5s Auto-Scroll)';
      final htmlFile = await _ensureStressTestHtmlFile();
      await _loadUrlAndWait(controller, Uri.file(htmlFile.path).toString());
      // Let initial layout & first paints settle before measuring.
      await Future<void>.delayed(const Duration(milliseconds: 500));
    } else {
      scenarioLabel = 'Current Page (5s Auto-Scroll)';
    }

    final url = (await controller.getUrl()) ?? '';

    final scrollableHeight = await _safeEvalDouble(
      controller,
      'Math.max(0, document.documentElement.scrollHeight - window.innerHeight)',
    );

    // Start slightly below y=0 (when page is tall enough) to leave top cushion
    // so upward bounce legs never stall early at y=0.
    final initialTargetY = scrollableHeight > 800 ? 400.0 : 0.0;
    await _safeEvalDouble(
      controller,
      '(() => { window.scrollTo(0, ${initialTargetY.toInt()}); return window.scrollY; })()',
    );
    await Future<void>.delayed(const Duration(milliseconds: 200));

    final scrollStartY = await _safeEvalDouble(controller, 'window.scrollY');

    // Compute oscillation leg duration so the viewport continuously scrolls
    // back and forth for the full 5s without hitting top/bottom boundaries.
    const double estimatedPxPerSec =
        scrollDeltaPerTick * (1000.0 / 16.0) * 0.9;
    final double usableTravel = math.max(0.0, scrollableHeight - initialTargetY * 1.5);
    final int legDurationMs = usableTravel > 0
        ? ((usableTravel * 0.75) / estimatedPxPerSec * 1000.0)
            .round()
            .clamp(400, 1250)
        : 1250;

    // Collect Flutter FrameTiming during the benchmark window.
    final frameTimings = <FrameTiming>[];
    void onTimings(List<FrameTiming> timings) {
      frameTimings.addAll(timings);
    }

    final scrollPoint = Offset(
      math.max(16.0, viewportLogicalSize.width / 2),
      math.max(16.0, viewportLogicalSize.height / 2),
    );
    // Match WebView's wheel sign convention: on Windows, negative dy scrolls down.
    final int downDy = Platform.isMacOS ? scrollDeltaPerTick : -scrollDeltaPerTick;
    final int upDy = -downDy;

    SchedulerBinding.instance.addTimingsCallback(onTimings);
    await controller.startRenderBenchmark();

    final stopwatch = Stopwatch()..start();
    int scrollEventsSent = 0;
    bool capturedFirstTurnY = false;
    double scrollTurnY = scrollStartY;

    final completer = Completer<void>();
    Timer? timer;
    timer = Timer.periodic(scrollTickInterval, (_) {
      final elapsedMs = stopwatch.elapsedMilliseconds;
      if (elapsedMs >= duration.inMilliseconds) {
        timer?.cancel();
        if (!completer.isCompleted) {
          completer.complete();
        }
        return;
      }

      if (!capturedFirstTurnY && elapsedMs >= legDurationMs) {
        capturedFirstTurnY = true;
        unawaited(
          _safeEvalDouble(controller, 'window.scrollY').then((v) {
            scrollTurnY = v;
          }),
        );
      }

      final int legIndex = elapsedMs ~/ legDurationMs;
      final int dy = (legIndex % 2 == 0) ? downDy : upDy;
      scrollEventsSent++;
      unawaited(controller.sendScrollDelta(scrollPoint, 0, dy));
    });

    await completer.future;
    stopwatch.stop();

    // Give in-flight FrameTimings a tiny grace window, then stop native stats.
    final nativeStats = (await controller.stopRenderBenchmark()) ?? <String, dynamic>{};
    await Future<void>.delayed(const Duration(milliseconds: 50));
    SchedulerBinding.instance.removeTimingsCallback(onTimings);

    final scrollEndY = await _safeEvalDouble(controller, 'window.scrollY');
    final scrollPeakY = math.max(scrollStartY, math.max(scrollTurnY, scrollEndY));

    final double durationMs = _asDouble(nativeStats['durationMs']) > 0
        ? _asDouble(nativeStats['durationMs'])
        : stopwatch.elapsedMilliseconds.toDouble();
    final double durationSec = durationMs > 0 ? durationMs / 1000.0 : 1.0;

    final int monitorRefreshHz = math.max(24, _asInt(nativeStats['monitorRefreshHz'], fallback: 60));
    final double frameBudgetMs = 1000.0 / monitorRefreshHz;

    final buildDurationsMs = frameTimings
        .map((t) => t.buildDuration.inMicroseconds / 1000.0)
        .toList(growable: false);
    final rasterDurationsMs = frameTimings
        .map((t) => t.rasterDuration.inMicroseconds / 1000.0)
        .toList(growable: false);
    final totalSpansMs = frameTimings
        .map((t) => t.totalSpan.inMicroseconds / 1000.0)
        .toList(growable: false);

    final buildStats = _SeriesStats.from(buildDurationsMs);
    final rasterStats = _SeriesStats.from(rasterDurationsMs);
    final totalSpanStats = _SeriesStats.from(totalSpansMs);

    final int jank16Count = totalSpansMs.where((ms) => ms > 16.67).length;
    final double jank16Pct = totalSpansMs.isNotEmpty
        ? (jank16Count * 100.0) / totalSpansMs.length
        : 0.0;
    final int jankBudgetCount = totalSpansMs.where((ms) => ms > frameBudgetMs).length;
    final double jankBudgetPct = totalSpansMs.isNotEmpty
        ? (jankBudgetCount * 100.0) / totalSpansMs.length
        : 0.0;
    final double flutterFps = frameTimings.length / durationSec;

    final now = DateTime.now();
    final reportFile = await _resolveReportFile(mode: mode, url: url);
    final markdown = _buildMarkdownReport(
      timestamp: now,
      scenarioLabel: scenarioLabel,
      url: url,
      viewportLogicalSize: viewportLogicalSize,
      devicePixelRatio: devicePixelRatio,
      durationMs: durationMs,
      scrollEventsSent: scrollEventsSent,
      legDurationMs: legDurationMs,
      scrollableHeight: scrollableHeight,
      scrollStartY: scrollStartY,
      scrollMidY: scrollTurnY,
      scrollEndY: scrollEndY,
      nativeStats: nativeStats,
      flutterFrameCount: frameTimings.length,
      flutterFps: flutterFps,
      frameBudgetMs: frameBudgetMs,
      monitorRefreshHz: monitorRefreshHz,
      buildStats: buildStats,
      rasterStats: rasterStats,
      totalSpanStats: totalSpanStats,
      jank16Count: jank16Count,
      jank16Pct: jank16Pct,
      jankBudgetCount: jankBudgetCount,
      jankBudgetPct: jankBudgetPct,
    );

    await reportFile.parent.create(recursive: true);
    await reportFile.writeAsString(markdown);

    final paintTotalMap = _asMap(nativeStats['paintTotalMs']);
    return ScrollBenchmarkResult(
      reportPath: reportFile.path,
      scenarioLabel: scenarioLabel,
      paintFps: _asDouble(nativeStats['paintFps']),
      consumeFps: _asDouble(nativeStats['consumeFps']),
      flutterFps: flutterFps,
      rasterP95Ms: rasterStats.p95,
      paintTotalP95Ms: _asDouble(paintTotalMap['p95']),
      cpuPercent: _asDouble(nativeStats['cpuPercent']),
      scrollEventsSent: scrollEventsSent,
      scrollPeakY: scrollPeakY,
    );
  }

  static Future<void> _loadUrlAndWait(WebViewController controller, String url) async {
    final prevCallback = controller.onLoadEnd;
    final completer = Completer<void>();

    controller.onLoadEnd = (statusCode) {
      prevCallback?.call(statusCode);
      if (!completer.isCompleted) {
        completer.complete();
      }
    };

    try {
      await controller.loadUrl(url);
      await completer.future.timeout(
        const Duration(seconds: 6),
        onTimeout: () {},
      );
    } finally {
      controller.onLoadEnd = prevCallback;
    }
  }

  static Future<double> _safeEvalDouble(WebViewController controller, String js) async {
    try {
      final res = await controller
          .evaluateJavaScript(js)
          .timeout(const Duration(seconds: 2), onTimeout: () => 0);
      if (res is num) return res.toDouble();
      if (res is String) return double.tryParse(res) ?? 0.0;
    } catch (_) {}
    return 0.0;
  }

  static Future<File> _resolveReportFile({
    required ScrollBenchmarkMode mode,
    required String url,
  }) async {
    const modeDir = kReleaseMode
        ? 'release'
        : (kProfileMode ? 'profile' : 'debug');
    final pageName = _resolvePageName(mode, url);
    final filename = 'phase_$pageName.md';

    final baseDir = _findWorkspaceRoot() ?? Directory.current;
    return File(p.join(baseDir.path, 'benchmark', modeDir, filename));
  }

  static String _resolvePageName(ScrollBenchmarkMode mode, String url) {
    if (mode == ScrollBenchmarkMode.stressTestPage) {
      return 'custom_page';
    }
    String raw = '';
    final uri = Uri.tryParse(url);
    if (uri != null) {
      if (uri.host.isNotEmpty) {
        raw = uri.host;
      } else if (uri.pathSegments.isNotEmpty) {
        raw = p.basenameWithoutExtension(uri.pathSegments.last);
      } else if (uri.scheme.isNotEmpty) {
        raw = uri.scheme;
      }
    }
    final sanitized = raw
        .trim()
        .replaceAll(RegExp(r'[<>:"/\\|?*\s]+'), '_')
        .replaceAll(RegExp(r'^_+|_+$'), '');
    return sanitized.isEmpty ? 'page' : sanitized;
  }

  static Directory? _findWorkspaceRoot() {
    final candidates = <Directory>[
      Directory.current,
      File(Platform.resolvedExecutable).parent,
    ];
    for (final start in candidates) {
      Directory dir = start.absolute;
      for (int depth = 0; depth < 10; depth++) {
        final hasPubspec = File(p.join(dir.path, 'pubspec.yaml')).existsSync();
        final hasCommon = Directory(p.join(dir.path, 'common')).existsSync();
        final hasWindows = Directory(p.join(dir.path, 'windows')).existsSync();
        if (hasPubspec && hasCommon && hasWindows) {
          return dir;
        }
        final parent = dir.parent;
        if (parent.path == dir.path) break;
        dir = parent;
      }
    }
    return null;
  }

  static Future<File> _ensureStressTestHtmlFile() async {
    final tempDir = await getTemporaryDirectory();
    final file = File(p.join(tempDir.path, 'webview_cef_scroll_benchmark_v1.html'));
    if (!await file.exists()) {
      await file.writeAsString(_generateStressTestHtml());
    }
    return file;
  }

  static String _generateStressTestHtml() {
    final buffer = StringBuffer();
    buffer.writeln('''<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8" />
<title>webview_cef OSR High-Resolution Scroll Benchmark</title>
<style>
  * { box-sizing: border-box; }
  body {
    margin: 0;
    padding: 24px;
    font-family: "Segoe UI", system-ui, -apple-system, sans-serif;
    background: linear-gradient(180deg, #0f172a 0%, #1e293b 50%, #0f172a 100%);
    color: #e2e8f0;
  }
  header {
    padding: 24px 28px;
    border-radius: 16px;
    margin-bottom: 24px;
    background: linear-gradient(135deg, #2563eb, #7c3aed, #db2777);
    box-shadow: 0 12px 32px rgba(0, 0, 0, 0.35);
  }
  header h1 { margin: 0 0 8px 0; font-size: 28px; }
  header p { margin: 0; opacity: 0.9; font-size: 14px; }
  .grid {
    display: grid;
    grid-template-columns: repeat(auto-fill, minmax(340px, 1fr));
    gap: 18px;
  }
  .card {
    border-radius: 14px;
    padding: 18px;
    background: linear-gradient(145deg, rgba(30, 41, 59, 0.96), rgba(15, 23, 42, 0.96));
    border: 1px solid rgba(148, 163, 184, 0.25);
    box-shadow: 0 10px 24px rgba(0, 0, 0, 0.32);
  }
  .banner {
    height: 110px;
    border-radius: 10px;
    margin-bottom: 12px;
    display: flex;
    align-items: flex-end;
    padding: 12px;
    font-weight: 700;
    font-size: 18px;
    color: #ffffff;
    text-shadow: 0 2px 6px rgba(0, 0, 0, 0.5);
  }
  .meta {
    display: flex;
    gap: 8px;
    margin-bottom: 10px;
    flex-wrap: wrap;
  }
  .pill {
    font-size: 12px;
    padding: 3px 10px;
    border-radius: 999px;
    background: rgba(56, 189, 248, 0.16);
    border: 1px solid rgba(56, 189, 248, 0.35);
    color: #7dd3fc;
  }
  .desc {
    font-size: 13px;
    line-height: 1.55;
    color: #cbd5e1;
    margin: 0 0 12px 0;
  }
  .bar-bg {
    height: 8px;
    border-radius: 4px;
    background: rgba(148, 163, 184, 0.2);
    overflow: hidden;
  }
  .bar-fill {
    height: 100%;
    border-radius: 4px;
  }
</style>
</head>
<body>
  <header>
    <h1>webview_cef OSR High-Resolution Scroll Benchmark</h1>
    <p>Deterministic offline page (240 complex cards, gradients, shadows, SVG) for before/after OSR comparison.</p>
  </header>
  <div class="grid">''');

    for (int i = 0; i < 240; i++) {
      final h1 = (i * 37) % 360;
      final h2 = (h1 + 55) % 360;
      final pct = 25 + ((i * 19) % 75);
      buffer.writeln('''
    <article class="card">
      <div class="banner" style="background: linear-gradient(135deg, hsl($h1, 72%, 44%), hsl($h2, 78%, 36%));">
        Card #${i + 1} &mdash; High-Density Composite Layer
      </div>
      <div class="meta">
        <span class="pill">Index ${i + 1}</span>
        <span class="pill">Hue $h1&deg;</span>
        <span class="pill">Load $pct%</span>
      </div>
      <p class="desc">
        High-resolution off-screen rendering stress content with typography, multi-stop gradients,
        rounded borders, and drop shadows to ensure every scrolled frame mutates the full viewport.
      </p>
      <div class="bar-bg">
        <div class="bar-fill" style="width: $pct%; background: linear-gradient(90deg, hsl($h1, 80%, 55%), hsl($h2, 85%, 60%));"></div>
      </div>
    </article>''');
    }

    buffer.writeln('''
  </div>
</body>
</html>''');
    return buffer.toString();
  }

  static String _buildMarkdownReport({
    required DateTime timestamp,
    required String scenarioLabel,
    required String url,
    required Size viewportLogicalSize,
    required double devicePixelRatio,
    required double durationMs,
    required int scrollEventsSent,
    required int legDurationMs,
    required double scrollableHeight,
    required double scrollStartY,
    required double scrollMidY,
    required double scrollEndY,
    required Map<String, dynamic> nativeStats,
    required int flutterFrameCount,
    required double flutterFps,
    required double frameBudgetMs,
    required int monitorRefreshHz,
    required _SeriesStats buildStats,
    required _SeriesStats rasterStats,
    required _SeriesStats totalSpanStats,
    required int jank16Count,
    required double jank16Pct,
    required int jankBudgetCount,
    required double jankBudgetPct,
  }) {
    const buildMode = kReleaseMode
        ? 'Release'
        : (kProfileMode ? 'Profile' : 'Debug');

    final backend = (nativeStats['backend'] ?? 'unknown').toString();
    final texW = _asInt(nativeStats['textureWidth']);
    final texH = _asInt(nativeStats['textureHeight']);
    final paintCount = _asInt(nativeStats['paintCount']);
    final consumeCount = _asInt(nativeStats['consumeCount']);
    final droppedFrames = _asInt(nativeStats['droppedFrames']);
    final paintFps = _asDouble(nativeStats['paintFps']);
    final consumeFps = _asDouble(nativeStats['consumeFps']);
    final droppedPct = paintCount > 0 ? (droppedFrames * 100.0) / paintCount : 0.0;

    final lockWait = _asMap(nativeStats['lockWaitMs']);
    final paintCopy = _asMap(nativeStats['paintCopyMs']);
    final paintTotal = _asMap(nativeStats['paintTotalMs']);
    final uploadHold = _asMap(nativeStats['uploadHoldMs']);

    final processCount = _asInt(nativeStats['processCount']);
    final cpuCores = _asInt(nativeStats['cpuCores'], fallback: 1);
    final cpuPercent = _asDouble(nativeStats['cpuPercent']);
    final cpuCoresUsed = _asDouble(nativeStats['cpuCoresUsed']);
    final workingSetMb = _asDouble(nativeStats['workingSetMb']);
    final privateCommitMb = _asDouble(nativeStats['privateCommitMb']);
    final monitorW = _asInt(nativeStats['monitorWidth']);
    final monitorH = _asInt(nativeStats['monitorHeight']);
    final gpuAdapter = (nativeStats['gpuAdapter'] ?? 'N/A').toString();
    final perSecond = (nativeStats['perSecond'] as List?) ?? const [];

    final singleFrameMb = (texW > 0 && texH > 0) ? (texW * texH * 4) / (1024.0 * 1024.0) : 0.0;
    final paintBandwidthMBps = singleFrameMb * paintFps;

    String f(double v, [int digits = 2]) => v.toStringAsFixed(digits);

    final sb = StringBuffer();
    sb.writeln('# OSR Scroll Benchmark Report');
    sb.writeln();
    sb.writeln('## 1. Test Environment');
    sb.writeln();
    sb.writeln('| Field | Value |');
    sb.writeln('| :--- | :--- |');
    sb.writeln('| **Timestamp** | `${timestamp.toIso8601String()}` |');
    sb.writeln('| **Build Mode** | `$buildMode` |');
    sb.writeln('| **Scenario** | $scenarioLabel |');
    sb.writeln('| **URL** | `$url` |');
    sb.writeln('| **Render Backend** | `$backend` |');
    sb.writeln('| **CEF Version** | `${CefSettings.kCefVersion}` |');
    sb.writeln('| **Viewport (Logical)** | `${viewportLogicalSize.width.round()} × ${viewportLogicalSize.height.round()}` (DPR `${f(devicePixelRatio)}`) |');
    sb.writeln('| **Texture (Physical)** | `$texW × $texH` (`${f(singleFrameMb)} MB/frame`, `${f(paintBandwidthMBps, 1)} MB/s` @ Paint FPS) |');
    sb.writeln('| **Monitor** | `$monitorW × $monitorH` @ `$monitorRefreshHz Hz` (budget `${f(frameBudgetMs)} ms`) |');
    sb.writeln('| **GPU Adapter** | `$gpuAdapter` |');
    sb.writeln('| **CPU Logical Cores** | `$cpuCores` |');
    sb.writeln();

    sb.writeln('## 2. Core Summary');
    sb.writeln();
    sb.writeln('| Metric | Value |');
    sb.writeln('| :--- | :--- |');
    sb.writeln('| **Duration** | `${f(durationMs / 1000.0)} s` (`${f(durationMs, 1)} ms`) |');
    sb.writeln('| **Scroll Events Sent** | `$scrollEventsSent` (interval `${scrollTickInterval.inMilliseconds} ms`, delta `±$scrollDeltaPerTick`, bounce leg `$legDurationMs ms`) |');
    sb.writeln('| **Scroll Travel (Y)** | `${f(scrollStartY, 0)} → ${f(scrollMidY, 0)} → ${f(scrollEndY, 0)} px` (scrollable `${f(scrollableHeight, 0)} px`) |');
    sb.writeln('| **CEF Paint FPS** | **${f(paintFps)} fps** (`$paintCount` frames) |');
    sb.writeln('| **Flutter Consume FPS** | **${f(consumeFps)} fps** (`$consumeCount` frames) |');
    sb.writeln('| **Dropped / Overwritten Frames** | `$droppedFrames` (`${f(droppedPct, 1)}%`) |');
    sb.writeln('| **Flutter FrameTiming FPS** | **${f(flutterFps)} fps** (`$flutterFrameCount` frames) |');
    sb.writeln('| **Flutter Jank (> ${f(frameBudgetMs)} ms @ ${monitorRefreshHz}Hz)** | `$jankBudgetCount / $flutterFrameCount` (`${f(jankBudgetPct, 1)}%`) |');
    if (monitorRefreshHz != 60) {
      sb.writeln('| **Flutter Jank (> 16.67 ms @ 60Hz)** | `$jank16Count / $flutterFrameCount` (`${f(jank16Pct, 1)}%`) |');
    }
    sb.writeln('| **Process-Group CPU** | **${f(cpuPercent, 1)}%** (`${f(cpuCoresUsed)} / $cpuCores` cores across `$processCount` processes) |');
    sb.writeln('| **Process-Group Memory** | Working Set `${f(workingSetMb, 1)} MB` / Private Commit `${f(privateCommitMb, 1)} MB` |');
    sb.writeln();

    sb.writeln('## 3. Frame Latency Breakdown (ms)');
    sb.writeln();
    sb.writeln('| Stage | Count | Avg | P50 | P95 | P99 | Max |');
    sb.writeln('| :--- | ---: | ---: | ---: | ---: | ---: | ---: |');
    sb.writeln(_fmtNativeRow('C++ `lock_wait_ms` (CEF waiting on mutex)', lockWait));
    sb.writeln(_fmtNativeRow('C++ `paint_copy_ms` (BGRA→RGBA / GPU copy)', paintCopy));
    sb.writeln(_fmtNativeRow('C++ `paint_total_ms` (Full `OnPaint` callback)', paintTotal));
    sb.writeln(_fmtNativeRow('C++ `upload_hold_ms` (CopyPixelBuffer → release)', uploadHold));
    sb.writeln(_fmtDartRow('Flutter `buildDuration` (UI thread)', buildStats));
    sb.writeln(_fmtDartRow('Flutter `rasterDuration` (Raster thread)', rasterStats));
    sb.writeln(_fmtDartRow('Flutter `totalSpan` (End-to-end frame)', totalSpanStats));
    sb.writeln();

    if (perSecond.isNotEmpty) {
      sb.writeln('## 4. Per-Second Breakdown');
      sb.writeln();
      sb.writeln('| Sec | Paint FPS | Consume FPS | Avg Lock Wait (ms) | Avg Copy (ms) | Avg Paint Total (ms) | Avg Upload Hold (ms) |');
      sb.writeln('| ---: | ---: | ---: | ---: | ---: | ---: | ---: |');
      for (final item in perSecond) {
        if (item is! Map) continue;
        sb.writeln(
          '| ${_asInt(item['second'])} '
          '| ${_asInt(item['paintCount'])} '
          '| ${_asInt(item['consumeCount'])} '
          '| ${f(_asDouble(item['avgLockWaitMs']))} '
          '| ${f(_asDouble(item['avgPaintCopyMs']))} '
          '| ${f(_asDouble(item['avgPaintTotalMs']))} '
          '| ${f(_asDouble(item['avgUploadHoldMs']))} |',
        );
      }
      sb.writeln();
    }

    if (scrollableHeight <= 10.0) {
      sb.writeln('> **Warning**: `scrollableHeight` was `${f(scrollableHeight, 0)} px`, so the page may not have scrolled significantly. Use the built-in stress page for reliable comparison.');
      sb.writeln();
    }

    return sb.toString();
  }

  static String _fmtNativeRow(String label, Map<String, dynamic> m) {
    String f(double v) => v.toStringAsFixed(2);
    return '| $label '
        '| ${_asInt(m['count'])} '
        '| ${f(_asDouble(m['avg']))} '
        '| ${f(_asDouble(m['p50']))} '
        '| ${f(_asDouble(m['p95']))} '
        '| ${f(_asDouble(m['p99']))} '
        '| ${f(_asDouble(m['max']))} |';
  }

  static String _fmtDartRow(String label, _SeriesStats s) {
    String f(double v) => v.toStringAsFixed(2);
    return '| $label '
        '| ${s.count} '
        '| ${f(s.avg)} '
        '| ${f(s.p50)} '
        '| ${f(s.p95)} '
        '| ${f(s.p99)} '
        '| ${f(s.max)} |';
  }

  static Map<String, dynamic> _asMap(dynamic v) {
    if (v is Map<String, dynamic>) return v;
    if (v is Map) {
      return v.map((k, val) => MapEntry(k.toString(), val));
    }
    return const {};
  }

  static int _asInt(dynamic v, {int fallback = 0}) {
    if (v is int) return v;
    if (v is num) return v.toInt();
    return fallback;
  }

  static double _asDouble(dynamic v, {double fallback = 0.0}) {
    if (v is double) return v;
    if (v is num) return v.toDouble();
    return fallback;
  }
}

class _SeriesStats {
  final int count;
  final double avg;
  final double p50;
  final double p95;
  final double p99;
  final double max;

  const _SeriesStats({
    required this.count,
    required this.avg,
    required this.p50,
    required this.p95,
    required this.p99,
    required this.max,
  });

  factory _SeriesStats.from(List<double> input) {
    if (input.isEmpty) {
      return const _SeriesStats(count: 0, avg: 0, p50: 0, p95: 0, p99: 0, max: 0);
    }
    final sorted = List<double>.from(input)..sort();
    final sum = sorted.fold<double>(0.0, (a, b) => a + b);
    double pct(double p) {
      final idx = p * (sorted.length - 1);
      final lo = idx.floor();
      final hi = idx.ceil();
      if (lo == hi) return sorted[lo];
      final frac = idx - lo;
      return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
    }

    return _SeriesStats(
      count: sorted.length,
      avg: sum / sorted.length,
      p50: pct(0.50),
      p95: pct(0.95),
      p99: pct(0.99),
      max: sorted.last,
    );
  }
}
