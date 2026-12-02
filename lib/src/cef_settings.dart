part of webview;

/// Global [CefSettings], will applies to all webview instance.
/// Update this before you are initialing any [WebViewController]s.
final CefSettings GlobalCefSettings = CefSettings();

class CefSettings {
  /// The bundled CEF major version on Windows.
  static const String kCefVersion = '158';

  /// The location where data for the global browser cache will be stored on
  /// disk. If this value is non-empty then it must be an absolute path that is
  /// either equal to or a child directory of [CefSettings.rootCachePath]. If
  /// this value is empty then browsers will be created in "incognito mode" where
  /// in-memory caches are used for storage and no data is persisted to disk.
  /// HTML5 databases such as localStorage will only persist across sessions if a
  /// cache path is specified. Can be overridden for individual CefRequestContext
  /// instances via the CefRequestContextSettings.cache_path value. Any child
  /// directory value will be ignored and the "default" profile (also a child
  /// directory) will be used instead.
  String? cachePath;

  /// The root directory that all [CefSettings.cachePath] and
  /// CefRequestContextSettings.cache_path values must have in common. If this
  /// value is empty and [CefSettings.cachePath] is non-empty then it will
  /// default to the [CefSettings.cachePath] value. If this value is non-empty
  /// then it must be an absolute path. Failure to set this value correctly may
  /// result in the sandbox blocking read/write access to the [cachePath]
  /// directory.
  String? rootCachePath;

  /// Enables D3D11 shared texture GPU acceleration on Windows OSR when supported.
  /// Set to `false` before initializing any [WebViewController] to force the CPU
  /// pixel-buffer fallback path.
  bool enableGpuAcceleration = true;

  /// Default opaque white (0xFFFFFFFF) to avoid unnecessary alpha compositing in OSR.
  /// Set to 0x00000000 if transparent webpage background is required.
  int backgroundColor = 0xFFFFFFFF;
}