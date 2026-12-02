cmake_minimum_required(VERSION 3.16)
project(AirPlayStage1 C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENSSL REQUIRED openssl)
pkg_check_modules(PLIST REQUIRED libplist-2.0)

file(GLOB UXPLAY_CORE     "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/*.c")
file(GLOB UXPLAY_PLAYFAIR "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/playfair/*.c")
file(GLOB UXPLAY_LLHTTP   "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/llhttp/*.c")

add_executable(AirPlayStage1
    src/main.c
    src/mdns_shim.c
    ${UXPLAY_CORE}
    ${UXPLAY_PLAYFAIR}
    ${UXPLAY_LLHTTP}
)

target_include_directories(AirPlayStage1 BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/playfair"
    "${CMAKE_CURRENT_SOURCE_DIR}/uxplay/lib/llhttp"
    ${OPENSSL_INCLUDE_DIRS}
    ${PLIST_INCLUDE_DIRS}
)

target_compile_definitions(AirPlayStage1 PRIVATE
    WIN32
    _WIN32_WINNT=0x0600
    NOMINMAX
    LIBPLIST_STATIC
)

target_compile_options(AirPlayStage1 PRIVATE
    ${OPENSSL_STATIC_CFLAGS_OTHER}
    ${PLIST_STATIC_CFLAGS_OTHER}
)

target_link_directories(AirPlayStage1 PRIVATE
    ${OPENSSL_LIBRARY_DIRS}
    ${PLIST_LIBRARY_DIRS}
)

target_link_options(AirPlayStage1 PRIVATE
    -static
    -static-libgcc
)

target_link_libraries(AirPlayStage1 PRIVATE
    ${PLIST_STATIC_LIBRARIES}
    ${OPENSSL_STATIC_LIBRARIES}
    pthread
    ws2_32
    iphlpapi
    crypt32
    bcrypt
)
