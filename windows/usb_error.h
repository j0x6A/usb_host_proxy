#ifndef USB_HOST_PROXY_USB_ERROR_H_
#define USB_HOST_PROXY_USB_ERROR_H_

#include <cstdint>
#include <stdexcept>

namespace usb_host_proxy {

struct NativeFailure final : std::runtime_error {
  NativeFailure(const char* message, const char* source, int64_t value = 0)
      : std::runtime_error(message), source(source), value(value) {}

  const char* const source;  // A string literal, also valid after serialization.
  const int64_t value;
};

}  // namespace usb_host_proxy

#endif  // USB_HOST_PROXY_USB_ERROR_H_
