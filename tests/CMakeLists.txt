set(HUXERUI_TEST_CORE_TARGET "")
if (TARGET HuxerUI::huxerui)
    set(HUXERUI_TEST_CORE_TARGET HuxerUI::huxerui)
elseif (TARGET HuxerUI::huxerui_static)
    set(HUXERUI_TEST_CORE_TARGET HuxerUI::huxerui_static)
endif ()

add_executable(websocket_unit_tests
        rfc6455_test.cpp
)
target_compile_features(websocket_unit_tests PRIVATE cxx_std_20)
target_link_libraries(websocket_unit_tests PRIVATE HuxerUI::WebSocket ${HUXERUI_TEST_CORE_TARGET})
target_include_directories(websocket_unit_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
if (WIN32 AND TARGET HuxerUI::huxerui)
    add_custom_command(TARGET websocket_unit_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:HuxerUI::huxerui>"
            "$<TARGET_FILE_DIR:websocket_unit_tests>"
    )
endif ()
add_test(NAME websocket_unit_tests COMMAND websocket_unit_tests)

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
endif ()
add_test(NAME websocket_integration_tests COMMAND websocket_integration_tests)
