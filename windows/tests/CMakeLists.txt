cmake_minimum_required(VERSION 3.14)
project(usb_host_proxy_windows_tests LANGUAGES C CXX)

set(DART_SDK_DIR "" CACHE PATH "Path to the Dart SDK bundled with Flutter")
if(NOT EXISTS "${DART_SDK_DIR}/include/dart_api_dl.c")
  message(FATAL_ERROR "Set DART_SDK_DIR to Flutter's bin/cache/dart-sdk directory")
endif()

enable_testing()
add_executable(usb_discovery_test usb_discovery_test.cpp ../usb_discovery.cpp)
target_link_libraries(usb_discovery_test PRIVATE cfgmgr32 setupapi)

add_executable(usb_session_test usb_session_test.cpp ../usb_session.cpp
  "${DART_SDK_DIR}/include/dart_api_dl.c")
target_include_directories(usb_session_test PRIVATE "${DART_SDK_DIR}/include")
target_link_libraries(usb_session_test PRIVATE cfgmgr32 mincore)

foreach(test IN ITEMS usb_discovery_test usb_session_test)
  target_compile_features(${test} PRIVATE cxx_std_17)
  target_compile_definitions(${test} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME ${test} COMMAND ${test})
endforeach()
