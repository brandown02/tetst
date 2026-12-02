cmake_minimum_required(VERSION 3.16)
project(AirPlayStage2 C CXX RC)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENSSL REQUIRED openssl)
pkg_check_modules(PLIST REQUIRED libplist-2.0)

set(FFMPEG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ffmpeg_install")

file(GLOB UXPLAY_CORE     "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/*.c")
file(GLOB UXPLAY_PLAYFAIR "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/playfair/*.c")
file(GLOB UXPLAY_LLHTTP   "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/llhttp/*.c")

add_executable(AirPlayStage2
    src/main.cpp
    src/config.cpp
    src/dacp_client.cpp
    src/lyrics_client.cpp
    src/music_ui.cpp
    src/video_d3d11.cpp
    src/audio_wasapi.cpp
    src/mdns_shim.c
    src/app.rc
    ${UXPLAY_CORE}
    ${UXPLAY_PLAYFAIR}
    ${UXPLAY_LLHTTP}
)

set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/netutils.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/raop_rtp.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/raop_rtp_mirror.c"
    PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/win_udp_fix.h"
)

target_include_directories(AirPlayStage2 BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/playfair"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/llhttp"
    "${FFMPEG_DIR}/include"
    ${OPENSSL_INCLUDE_DIRS}
    ${PLIST_INCLUDE_DIRS}
)

target_compile_definitions(AirPlayStage2 PRIVATE
    WIN32
    _WIN32_WINNT=0x0600
    NOMINMAX
    LIBPLIST_STATIC
)

target_compile_options(AirPlayStage2 PRIVATE
    $<$<NOT:$<COMPILE_LANGUAGE:RC>>:${OPENSSL_STATIC_CFLAGS_OTHER}>
    $<$<NOT:$<COMPILE_LANGUAGE:RC>>:${PLIST_STATIC_CFLAGS_OTHER}>
)

target_link_directories(AirPlayStage2 PRIVATE
    ${OPENSSL_LIBRARY_DIRS}
    ${PLIST_LIBRARY_DIRS}
)

target_link_options(AirPlayStage2 PRIVATE
    -static
    -static-libgcc
    -static-libstdc++
)

target_link_libraries(AirPlayStage2 PRIVATE
    ${PLIST_STATIC_LIBRARIES}
    ${OPENSSL_STATIC_LIBRARIES}
    "${FFMPEG_DIR}/lib/libavcodec.a"
    "${FFMPEG_DIR}/lib/libswscale.a"
    "${FFMPEG_DIR}/lib/libswresample.a"
    "${FFMPEG_DIR}/lib/libavutil.a"
    d3d11
    dxgi
    d3dcompiler
    dwmapi
    gdiplus
    winhttp
    shell32
    ole32
    uuid
    winmm
    pthread
    ws2_32
    iphlpapi
    crypt32
    bcrypt
)