# Expected CEF Windows x64 version matching windows/third/cef/include/.
set(WEBVIEW_CEF_WINDOWS_VERSION "158.0.6+g23f1736+chromium-158.0.8127.89")

function(preparePrebuiltFiles)
    set(required_files
        "debug/libcef.lib"
        "debug/libcef_dll_wrapper.lib"
        "debug/bin/libcef.dll"
        "release/libcef.lib"
        "release/libcef_dll_wrapper.lib"
        "release/bin/libcef.dll"
        "resources/icudtl.dat"
        "resources/resources.pak"
    )

    set(missing_files "")
    foreach(rel_path IN LISTS required_files)
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cefbins/${rel_path}")
            list(APPEND missing_files "${rel_path}")
        endif()
    endforeach()

    if(missing_files)
        string(JOIN ", " missing_list ${missing_files})
        message(FATAL_ERROR
            "Missing prebuilt CEF files in ${CMAKE_CURRENT_SOURCE_DIR}/cefbins/ (${missing_list}). "
            "Please download CEF ${WEBVIEW_CEF_WINDOWS_VERSION} (windows64 Standard Distribution) "
            "from https://cef-builds.spotifycdn.com/index.html, build libcef_dll_wrapper "
            "(Debug=/MDd, Release=/MD, USE_SANDBOX=OFF, api_version=15800), and populate "
            "windows/cefbins/{debug,release,resources}/.")
    endif()
endfunction()
