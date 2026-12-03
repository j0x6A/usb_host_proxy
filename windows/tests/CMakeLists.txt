cmake_minimum_required(VERSION 3.14)
project(usb_host_proxy_windows_tests LANGUAGES C CXX)

set(DART_SDK_DIR "" CACHE PATH "Path to the Dart SDK bundled with Flutter")
if(NOT EXISTS "${DART_SDK_DIR}/include/dart_api_dl.c")
  message(FATAL_ERROR "Set DART_SDK_DIR to Flutter's bin/cache/dart-sdk directory")
endif()

enable_testing()
add_executable(usb_discovery_test usb_discovery_test.cpp ../usb_discovery.cpp)
target_link_libraries(usb_discovery_test PRIVATE cfgmgr32 setupapi)

add_executable(usb_session_test usb_session_test.cpp usb_fixture.cpp ../usb_session.cpp
  "${DART_SDK_DIR}/include/dart_api_dl.c")
target_include_directories(usb_session_test PRIVATE "${DART_SDK_DIR}/include")
target_compile_definitions(usb_session_test PRIVATE _CFGMGR32_)
target_link_libraries(usb_session_test PRIVATE mincore)

foreach(test IN ITEMS usb_discovery_test usb_session_test)
  target_compile_features(${test} PRIVATE cxx_std_17)
  target_compile_definitions(${test} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endforeach()

add_test(NAME usb_discovery_test COMMAND usb_discovery_test)
set_tests_properties(usb_discovery_test PROPERTIES TIMEOUT 60)

foreach(scenario IN ITEMS grouped_claims_and_lifetime detach_during_operation
    descriptors_and_power_policies partial_snapshot_recovery transfer_routing_and_drain
    independent_devices_and_functions notification_during_enumeration
    detach_cancels_both_connections failed_bind_unregisters_notifications)
  add_test(NAME usb_session_${scenario} COMMAND usb_session_test ${scenario})
  set_tests_properties(usb_session_${scenario} PROPERTIES TIMEOUT 60)
endforeach()
