cmake_minimum_required(VERSION 3.14)
set(PROJECT_NAME "usb_host_proxy")
project(${PROJECT_NAME} LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR CMAKE_GENERATOR_PLATFORM MATCHES "^[Aa][Rr][Mm]")
  message(FATAL_ERROR "usb_host_proxy supports Windows x64 only")
endif()

set(PLUGIN_NAME "usb_host_proxy_plugin")
if(NOT DEFINED FLUTTER_ROOT)
  get_target_property(FLUTTER_WINDOWS_DIR flutter SOURCE_DIR)
  include("${FLUTTER_WINDOWS_DIR}/ephemeral/generated_config.cmake")
endif()
set(DART_INCLUDE_DIR "${FLUTTER_ROOT}/bin/cache/dart-sdk/include")
# The SDK loader intentionally converts data pointers into function pointers.
set_source_files_properties("${DART_INCLUDE_DIR}/dart_api_dl.c"
  PROPERTIES COMPILE_OPTIONS "/wd4152")
add_library(${PLUGIN_NAME} SHARED
  "usb_discovery.cpp"
  "usb_host_proxy_plugin.cpp"
  "usb_session.cpp"
  "${DART_INCLUDE_DIR}/dart_api_dl.c"
)
apply_standard_settings(${PLUGIN_NAME})
target_compile_definitions(${PLUGIN_NAME} PRIVATE
  USB_HOST_PROXY_PLUGIN_IMPL NOMINMAX WIN32_LEAN_AND_MEAN
)
target_include_directories(${PLUGIN_NAME}
  INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${DART_INCLUDE_DIR}"
)
target_link_libraries(${PLUGIN_NAME} PRIVATE
  flutter flutter_wrapper_plugin cfgmgr32 setupapi winusb mincore
)

set(usb_host_proxy_bundled_libraries "" PARENT_SCOPE)
