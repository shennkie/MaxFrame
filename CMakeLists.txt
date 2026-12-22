cmake_minimum_required(VERSION 3.24)
project(ZeroCap VERSION 0.7.4 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Keep MSVC /MD (default) locally so bundled libdav1d.a links cleanly without LNK2038.
set(ZEROCAP_COMMON_DEFS
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A00000C
    ZEROCAP_VERSION_WIDE=L"${PROJECT_VERSION}"
)

set(ZEROCAP_COMMON_OPTS
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /EHsc /utf-8 /bigobj $<$<CONFIG:Release>:/O2 /Os /GL>>
)

set(ZEROCAP_CORE_LIBS
    d3d11.lib
    dxgi.lib
    dxguid.lib
    d3dcompiler.lib
    mfplat.lib
    mf.lib
    mfreadwrite.lib
    mfuuid.lib
    windowsapp.lib
    dwmapi.lib
    ole32.lib
    user32.lib
    mmdevapi.lib
    winmm.lib
    avrt.lib
    winhttp.lib
    bcrypt.lib
    wintrust.lib
    crypt32.lib
)

add_library(zerocap_core STATIC
    src/core/dxgi_adapter.cpp
    src/core/capture_wgc.cpp
    src/core/capture_dda.cpp
    src/core/video_processor.cpp
    src/core/nvenc_encoder.cpp
    src/core/nvdec_decoder.cpp
    src/core/muxer_fmp4.cpp
    src/core/audio_dsp.cpp
    src/core/audio_resampler.cpp
    src/core/audio_wasapi.cpp
    src/core/ring_buffer.cpp
    src/core/watchdog.cpp
    src/clip_manager/trimmer.cpp
    src/clip_manager/discord_export.cpp
    src/updater/github_updater.cpp
    src/ui/hotkey_manager.cpp
    src/ui/game_detector.cpp
)

# Bundled VideoLAN dav1d 1.5.1 static library (zero external DLLs, 8/10-bit AVX2/AVX-512 SIMD)
# Used only as automatic AV1 decode fallback on RTX 20-series GPUs without hardware AV1 NVDEC.
set(DAV1D_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dav1d/dav1d-1.5.1)
set(DAV1D_BUILD_DIR ${DAV1D_SRC_DIR}/build_msvc)
set(DAV1D_LIB ${DAV1D_BUILD_DIR}/src/libdav1d.a)

target_include_directories(zerocap_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvcodec
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${DAV1D_SRC_DIR}/include
    ${DAV1D_BUILD_DIR}/include
)
target_compile_definitions(zerocap_core PUBLIC ${ZEROCAP_COMMON_DEFS} ZEROCAP_HAS_DAV1D=1)
target_compile_options(zerocap_core PRIVATE ${ZEROCAP_COMMON_OPTS})
target_link_libraries(zerocap_core PUBLIC ${ZEROCAP_CORE_LIBS} ${DAV1D_LIB})

# Console CLI executable (benchmarking, scripting, automated testing)
add_executable(zerocap_cli
    src/main.cpp
)
set_target_properties(zerocap_cli PROPERTIES OUTPUT_NAME "maxframe_cli")
target_compile_options(zerocap_cli PRIVATE ${ZEROCAP_COMMON_OPTS})
target_link_options(zerocap_cli PRIVATE
    $<$<AND:$<CXX_COMPILER_ID:MSVC>,$<CONFIG:Release>>:/LTCG /OPT:REF /OPT:ICF>
)
target_link_libraries(zerocap_cli PRIVATE zerocap_core)

# Thin Win32 Tray + On-Demand Edge WebView2 GUI executable
set(WEBVIEW2_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2/build/native)
add_executable(ZeroCap WIN32
    src/ui/app_main.cpp
    src/ui/recorder_service.cpp
    src/ui/webview_host.cpp
    src/ui/overlay_hud.cpp
    src/ui/zerocap.rc
    src/ui/zerocap.manifest
)
set_target_properties(ZeroCap PROPERTIES OUTPUT_NAME "MaxFrame")
target_include_directories(ZeroCap PRIVATE
    ${WEBVIEW2_DIR}/include
)
target_compile_options(ZeroCap PRIVATE ${ZEROCAP_COMMON_OPTS})
target_link_options(ZeroCap PRIVATE
    $<$<AND:$<CXX_COMPILER_ID:MSVC>,$<CONFIG:Release>>:/LTCG /OPT:REF /OPT:ICF>
)
target_link_libraries(ZeroCap PRIVATE
    zerocap_core
    ${WEBVIEW2_DIR}/x64/WebView2LoaderStatic.lib
    gdiplus.lib
    gdi32.lib
    shell32.lib
    shlwapi.lib
    comdlg32.lib
    advapi32.lib
)
