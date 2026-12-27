cmake_minimum_required(VERSION 3.15...3.23)

project(CmakeConfigPackageTests LANGUAGES CXX)

function(add_catch_test)
  cmake_parse_arguments(TEST_ARG "" "NAME;PREFIX" "SOURCES;LIBS" ${ARGN})

  if(NOT TEST_ARG_NAME)
    message(FATAL_ERROR "add_catch_test requires NAME")
  endif()

  if(NOT TEST_ARG_SOURCES)
    message(FATAL_ERROR "add_catch_test requires SOURCES")
  endif()

  if(NOT TEST_ARG_PREFIX)
    set(TEST_ARG_PREFIX "unittests")
  endif()

  add_executable(${TEST_ARG_NAME} ${TEST_ARG_SOURCES})

  target_link_libraries(
    ${TEST_ARG_NAME}
    PRIVATE radix_relay::radix_relay_warnings
            radix_relay::radix_relay_options
            radix_relay::core
            Catch2::Catch2WithMain
            ${TEST_ARG_LIBS})

  catch_discover_tests(
    ${TEST_ARG_NAME}
    TEST_PREFIX
    "${TEST_ARG_PREFIX}."
    REPORTER
    XML
    OUTPUT_DIR
    .
    OUTPUT_PREFIX
    "${TEST_ARG_PREFIX}."
    OUTPUT_SUFFIX
    .xml)
endfunction()

# ---- Test as standalone project the exported config package ----

if(PROJECT_IS_TOP_LEVEL OR TEST_INSTALLED_VERSION)
  enable_testing()

  find_package(radix_relay CONFIG REQUIRED) # for intro, project_options, ...

  if(NOT TARGET radix_relay_options)
    message(FATAL_ERROR "Required config package not found!")
    return() # be strictly paranoid for Template Janitor github action! CK
  endif()
endif()

# ---- Dependencies ----

include(${Catch2_SOURCE_DIR}/extras/Catch.cmake)

# Include integration tests for the main CLI executable
include(main_cli_tests.cmake)

add_catch_test(NAME async_queue_tests SOURCES async_queue_tests.cpp)
add_catch_test(NAME cli_parser_integration_tests SOURCES cli_parser_integration_tests.cpp)
add_catch_test(NAME cli_utils_tests SOURCES cli_utils_tests.cpp LIBS radix_relay::platform;radix_relay::signal)
add_catch_test(NAME command_handler_tests SOURCES command_handler_tests.cpp LIBS radix_relay::platform;radix_relay::signal;nlohmann_json::nlohmann_json)
add_catch_test(NAME command_parser_tests SOURCES command_parser_tests.cpp)
add_catch_test(NAME connection_monitor_tests SOURCES connection_monitor_tests.cpp)
add_catch_test(NAME coroutine_lifecycle_tests SOURCES coroutine_lifecycle_tests.cpp)
add_catch_test(NAME display_filter_tests SOURCES display_filter_tests.cpp)
add_catch_test(NAME event_handler_tests SOURCES event_handler_tests.cpp)
add_catch_test(NAME event_system_tests SOURCES event_system_tests.cpp)
add_catch_test(NAME node_identity_tests SOURCES node_identity_tests.cpp LIBS radix_relay::platform;radix_relay::signal)
add_catch_test(NAME nostr_message_handler_tests SOURCES nostr_message_handler_tests.cpp LIBS radix_relay::nostr;radix_relay::signal)
add_catch_test(NAME nostr_protocol_tests SOURCES nostr_protocol_tests.cpp LIBS radix_relay::nostr)
add_catch_test(NAME nostr_request_tracker_tests SOURCES nostr_request_tracker_tests.cpp LIBS radix_relay::nostr)
add_catch_test(NAME nostr_signing_tests SOURCES nostr_signing_tests.cpp LIBS radix_relay::nostr;radix_relay::platform;radix_relay::signal)
add_catch_test(NAME nostr_transport_tests SOURCES nostr_transport_tests.cpp LIBS radix_relay::nostr;radix_relay::transport)
add_catch_test(NAME periodic_event_tests SOURCES periodic_event_tests.cpp)
add_catch_test(NAME reconnect_backoff_tests SOURCES reconnect_backoff_tests.cpp)
add_catch_test(NAME platform_time_utils_tests SOURCES platform_time_utils_tests.cpp LIBS radix_relay::platform)
add_catch_test(NAME raw_signal_bridge_tests SOURCES raw_signal_bridge_tests.cpp LIBS radix_relay::platform;signal_bridge_cxx PREFIX signal)
add_catch_test(NAME semver_utils_tests SOURCES semver_utils_tests.cpp LIBS radix_relay::nostr;semver::semver)
add_catch_test(NAME session_orchestrator_tests SOURCES session_orchestrator_tests.cpp LIBS radix_relay::nostr;radix_relay::signal)
add_catch_test(NAME signal_bridge_tests SOURCES signal_bridge_tests.cpp LIBS radix_relay::platform;radix_relay::signal;nlohmann_json::nlohmann_json PREFIX signal)
add_catch_test(NAME standard_processor_tests SOURCES standard_processor_tests.cpp)
add_catch_test(NAME presentation_handler_tests SOURCES presentation_handler_tests.cpp)
add_catch_test(NAME gui_processor_tests SOURCES gui_processor_tests.cpp LIBS radix_relay::signal;radix_relay::gui)
add_catch_test(NAME gui_contact_list_tests SOURCES gui_contact_list_tests.cpp LIBS radix_relay::signal;radix_relay::gui)
add_catch_test(NAME tui_processor_tests SOURCES tui_processor_tests.cpp LIBS radix_relay::signal;radix_relay::tui)

add_catch_test(NAME websocket_stream_tests SOURCES websocket_stream_tests.cpp LIBS radix_relay::nostr;radix_relay::transport)

if(MSVC)
  target_compile_options(websocket_stream_tests PRIVATE /bigobj)
  target_compile_options(session_orchestrator_tests PRIVATE /bigobj)
endif()


# Disable static analysis for generated CXX bridge code
set_target_properties(signal_bridge_tests PROPERTIES
  CXX_CLANG_TIDY ""
  CXX_CPPCHECK "")

# Integration test for beast_websocket_stream (not in ALL target, requires network)
# Build with: cmake --build <build-dir> --target beast_websocket_integration_test
# Run with: ./test/beast_websocket_integration_test
add_executable(beast_websocket_integration_test EXCLUDE_FROM_ALL beast_websocket_integration_test.cpp)
target_link_libraries(
  beast_websocket_integration_test
  PRIVATE radix_relay::radix_relay_warnings
          radix_relay::radix_relay_options
          radix_relay::transport
          Catch2::Catch2WithMain)

# Integration test for SimpleBLE with BlueZ (not in ALL target, requires BLE hardware or virtual HCI)
# Build with: cmake --build <build-dir> --target simpleble_bluez_integration_test
# Run with: ./test/simpleble_bluez_integration_test
add_executable(simpleble_bluez_integration_test EXCLUDE_FROM_ALL simpleble_bluez_integration_test.cpp)
target_link_libraries(
  simpleble_bluez_integration_test
  PRIVATE radix_relay::radix_relay_warnings
          radix_relay::radix_relay_options
          radix_relay::transport
          Catch2::Catch2WithMain)
