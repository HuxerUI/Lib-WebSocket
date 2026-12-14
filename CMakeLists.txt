cmake_minimum_required(VERSION 3.20)

# CMake initializes Apple deployment defaults during the first project() call.
# Explicit settings and toolchains retain ownership of their target platform.
if (CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        AND NOT CMAKE_TOOLCHAIN_FILE AND "$ENV{CMAKE_TOOLCHAIN_FILE}" STREQUAL ""
        AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment target")
endif ()

project(lib_web_socket VERSION 0.1.0 LANGUAGES NONE)

include("${CMAKE_CURRENT_SOURCE_DIR}/HuxerUIProject.cmake")
if (HUXERUI_PROJECT_PLAN_ONLY)
    return()
endif ()

set(LIBRARY_SOURCE_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/rfc6455.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/websocket_client.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/websocket_reconnecting.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/websocket_timer.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/websocket_validation.cpp"
)

if (ANDROID)
    list(APPEND LIBRARY_SOURCE_FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/src/posix_tls_transport.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/websocket_android.cpp"
    )
elseif (WIN32)
    list(APPEND LIBRARY_SOURCE_FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/websocket_windows.cpp"
    )
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND LIBRARY_SOURCE_FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/src/posix_tls_transport.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/websocket_linux.cpp"
    )
elseif (APPLE AND NOT IOS)
    list(APPEND LIBRARY_SOURCE_FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/websocket_macos.mm"
    )
elseif (IOS)
    list(APPEND LIBRARY_SOURCE_FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/websocket_ios.mm"
    )
elseif (EMSCRIPTEN)
    list(APPEND LIBRARY_SOURCE_FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/websocket_web.cpp"
    )
endif ()

huxerui_add_library(huxerui_websocket
        SOURCES
            ${LIBRARY_SOURCE_FILES}
        RESOURCES
            resources
        RESOURCE_NAMESPACE
            huxerui_websocket
)

add_library(HuxerUI::WebSocket ALIAS huxerui_websocket)

if (HUXERUI_LIBRARY_GRAPH_ONLY)
    return()
endif ()

target_include_directories(huxerui_websocket PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:include>"
)

if (WIN32)
    target_compile_definitions(huxerui_websocket PRIVATE NOMINMAX)
    target_link_libraries(huxerui_websocket PRIVATE winhttp)
elseif (ANDROID)
    enable_language(C)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/WebSocketTls.cmake")
    huxerui_websocket_configure_tls()
    target_link_libraries(huxerui_websocket PRIVATE MbedTLS::mbedtls log)
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    enable_language(C)
    find_package(Threads REQUIRED)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/WebSocketTls.cmake")
    huxerui_websocket_configure_tls()
    target_link_libraries(huxerui_websocket PRIVATE MbedTLS::mbedtls Threads::Threads)
elseif (APPLE AND NOT IOS)
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/websocket_macos.mm"
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(huxerui_websocket PRIVATE "-framework Foundation" "-framework CFNetwork")
elseif (IOS)
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/websocket_ios.mm"
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(huxerui_websocket PRIVATE "-framework Foundation")
elseif (EMSCRIPTEN)
    target_link_options(huxerui_websocket PUBLIC "-lwebsocket.js")
endif ()

option(HUXERUI_WEBSOCKET_BUILD_TESTS "Build Lib-WebSocket tests" OFF)
if (HUXERUI_WEBSOCKET_BUILD_TESTS AND NOT EMSCRIPTEN AND NOT ANDROID AND NOT IOS)
    enable_testing()
    add_subdirectory(tests)
endif ()
