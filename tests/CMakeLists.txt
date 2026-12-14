set(HUXERUI_TEST_CORE_TARGET "")
if (EMSCRIPTEN OR IOS OR ANDROID)
    if (TARGET HuxerUI::huxerui_static)
        set(HUXERUI_TEST_CORE_TARGET HuxerUI::huxerui_static)
    elseif (TARGET HuxerUI::huxerui)
        set(HUXERUI_TEST_CORE_TARGET HuxerUI::huxerui)
    endif ()
else ()
    if (TARGET HuxerUI::huxerui)
        set(HUXERUI_TEST_CORE_TARGET HuxerUI::huxerui)
    elseif (TARGET HuxerUI::huxerui_static)
        set(HUXERUI_TEST_CORE_TARGET HuxerUI::huxerui_static)
    endif ()
endif ()

if (EMSCRIPTEN)
    add_library(websocket_web_test_env INTERFACE)
    target_link_options(websocket_web_test_env INTERFACE -sENVIRONMENT=web,node)
endif ()

# Cross-platform protocol, validation, and capability unit tests (all 6 platforms).
add_executable(websocket_unit_tests
        rfc6455_test.cpp
)
target_compile_features(websocket_unit_tests PRIVATE cxx_std_20)
target_link_libraries(websocket_unit_tests PRIVATE HuxerUI::WebSocket ${HUXERUI_TEST_CORE_TARGET})
if (EMSCRIPTEN)
    target_link_libraries(websocket_unit_tests PRIVATE websocket_web_test_env)
endif ()
target_include_directories(websocket_unit_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

if (EMSCRIPTEN)
    target_compile_options(websocket_unit_tests PRIVATE -fexceptions)
    target_link_options(websocket_unit_tests PRIVATE -fexceptions -sALLOW_MEMORY_GROWTH=1)
    set_target_properties(websocket_unit_tests PROPERTIES SUFFIX ".js")
    find_program(WEBSOCKET_NODE_EXECUTABLE node)
    if (WEBSOCKET_NODE_EXECUTABLE)
        add_test(NAME websocket_unit_tests
                COMMAND "${WEBSOCKET_NODE_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/web_test_runner.cjs"
                --unit
                "$<TARGET_FILE:websocket_unit_tests>")
    endif ()
elseif (WIN32)
    if (TARGET HuxerUI::huxerui)
        add_custom_command(TARGET websocket_unit_tests POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:HuxerUI::huxerui>"
                "$<TARGET_FILE_DIR:websocket_unit_tests>"
        )
    endif ()
    add_test(NAME websocket_unit_tests COMMAND websocket_unit_tests)
elseif (NOT ANDROID AND NOT IOS)
    add_test(NAME websocket_unit_tests COMMAND websocket_unit_tests)
endif ()

# Native loopback integration tests (Windows, Linux, macOS, iOS, Android).
if (NOT EMSCRIPTEN)
    add_executable(websocket_integration_tests
            integration_test.cpp
    )
    target_compile_features(websocket_integration_tests PRIVATE cxx_std_20)
    target_link_libraries(websocket_integration_tests PRIVATE
            HuxerUI::WebSocket
            ${HUXERUI_TEST_CORE_TARGET}
    )
    target_include_directories(websocket_integration_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
    if (WIN32)
        target_link_libraries(websocket_integration_tests PRIVATE ws2_32)
        if (TARGET HuxerUI::huxerui)
            add_custom_command(TARGET websocket_integration_tests POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:HuxerUI::huxerui>"
                    "$<TARGET_FILE_DIR:websocket_integration_tests>"
            )
        endif ()
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
        find_package(Threads REQUIRED)
        target_link_libraries(websocket_integration_tests PRIVATE Threads::Threads)
    endif ()
    if (NOT ANDROID AND NOT IOS)
        add_test(NAME websocket_integration_tests COMMAND websocket_integration_tests)
        set_tests_properties(websocket_integration_tests PROPERTIES TIMEOUT 60)
    endif ()
endif ()

# Dedicated macOS NSURLSessionWebSocketTask test target.
if (APPLE AND NOT IOS)
    add_executable(websocket_macos_tests
            macos_platform_test.mm
    )
    target_compile_features(websocket_macos_tests PRIVATE cxx_std_20)
    set_target_properties(websocket_macos_tests PROPERTIES OBJCXX_STANDARD 20)
    set_source_files_properties(macos_platform_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(websocket_macos_tests PRIVATE
            HuxerUI::WebSocket
            ${HUXERUI_TEST_CORE_TARGET}
            "-framework Foundation"
            "-framework CFNetwork"
    )
    target_include_directories(websocket_macos_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
    add_test(NAME websocket_macos_tests COMMAND websocket_macos_tests)
    set_tests_properties(websocket_macos_tests PROPERTIES TIMEOUT 60)
endif ()

# Dedicated iOS NSURLSessionWebSocketTask test target.
if (IOS)
    add_executable(websocket_ios_tests
            ios_platform_test.mm
    )
    target_compile_features(websocket_ios_tests PRIVATE cxx_std_20)
    set_target_properties(websocket_ios_tests PROPERTIES OBJCXX_STANDARD 20)
    set_source_files_properties(ios_platform_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(websocket_ios_tests PRIVATE
            HuxerUI::WebSocket
            ${HUXERUI_TEST_CORE_TARGET}
            "-framework Foundation"
    )
    target_include_directories(websocket_ios_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
endif ()

# Web Emscripten integration test target (runs in Node 22+ or browser).
if (EMSCRIPTEN)
    add_executable(websocket_web_tests
            web_test.cpp
    )
    target_compile_features(websocket_web_tests PRIVATE cxx_std_20)
    target_compile_options(websocket_web_tests PRIVATE -fexceptions)
    target_link_libraries(websocket_web_tests PRIVATE
            HuxerUI::WebSocket
            ${HUXERUI_TEST_CORE_TARGET}
            websocket_web_test_env
    )
    target_link_options(websocket_web_tests PRIVATE
            -fexceptions
            -sALLOW_MEMORY_GROWTH=1
    )
    set_target_properties(websocket_web_tests PROPERTIES SUFFIX ".js")
    configure_file(web_test.html "${CMAKE_CURRENT_BINARY_DIR}/web_test.html" COPYONLY)
    find_program(WEBSOCKET_NODE_EXECUTABLE node)
    if (WEBSOCKET_NODE_EXECUTABLE)
        add_test(NAME websocket_web_tests
                COMMAND "${WEBSOCKET_NODE_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/web_test_runner.cjs"
                --integration
                "$<TARGET_FILE:websocket_web_tests>")
        set_tests_properties(websocket_web_tests PROPERTIES TIMEOUT 60)
    endif ()
endif ()
