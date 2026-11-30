#ifndef USB_HOST_PROXY_USB_DISCOVERY_H_
#define USB_HOST_PROXY_USB_DISCOVERY_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace usb_host_proxy {

struct Endpoint {
  uint8_t address;
  uint8_t attributes;
  uint16_t max_packet_size;
  uint8_t interval;
};

struct Interface {
  uint8_t number;
  uint8_t alternate_setting;
  uint8_t interface_class;
  uint8_t subclass;
  uint8_t protocol;
  std::optional<std::string> name;
  std::vector<Endpoint> endpoints;
  uint8_t name_index = 0;
};

struct Configuration {
  uint8_t value;
  uint8_t attributes;
  int max_power_ma;
  std::optional<std::string> name;
  std::vector<Interface> interfaces;
  uint8_t name_index = 0;
};

struct ConfigurationSnapshot {
  std::optional<Configuration> descriptor;
  // Missing bytes can be retried. An empty vector records a malformed response.
  std::optional<std::vector<uint8_t>> raw;
};

struct Device {
  uint8_t device_class;
  uint8_t subclass;
  uint8_t protocol;
  uint16_t vendor_id;
  uint16_t product_id;
  uint16_t release;
  std::optional<std::string> manufacturer;
  std::optional<std::string> product;
  std::optional<std::string> serial;
  std::vector<ConfigurationSnapshot> configurations;
  std::vector<uint8_t> raw_device_descriptor;
  bool retry_descriptor_reads = false;
  uint8_t speed = 0;  // USB_DEVICE_SPEED as reported by the hub.

  std::optional<std::vector<uint8_t>> RawDescriptors() const {
    if (raw_device_descriptor.empty()) return std::nullopt;
    auto length = raw_device_descriptor.size();
    for (const auto& configuration : configurations) {
      if (!configuration.raw || configuration.raw->empty()) return std::nullopt;
      length += configuration.raw->size();
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(length);
    bytes.insert(bytes.end(), raw_device_descriptor.begin(),
                 raw_device_descriptor.end());
    for (const auto& configuration : configurations) {
      bytes.insert(bytes.end(), configuration.raw->begin(),
                   configuration.raw->end());
    }
    return bytes;
  }
};

struct WinUsbFunction {
  std::wstring instance_id;
  std::vector<std::wstring> paths;
  // A hint from USB hardware IDs. WinUSB determines actual membership.
  std::optional<uint8_t> first_interface;
};

bool EqualsPath(std::wstring_view left, std::wstring_view right);
std::string DeviceName(std::wstring_view path);
std::optional<Configuration> ParseConfigurationDescriptor(
    const std::vector<uint8_t>& bytes, bool super_speed,
    const std::function<std::optional<std::string>(uint8_t)>& get_string);
std::vector<std::wstring> EnumerateDevicePaths();
std::optional<Device> ReadDevice(const std::wstring& path,
                                 const Device* previous = nullptr);
std::optional<uint8_t> ReadActiveConfiguration(const std::wstring& path);
std::vector<WinUsbFunction> FindWinUsbFunctions(
    const std::wstring& physical_path, bool include_paths = true);

}  // namespace usb_host_proxy

#endif  // USB_HOST_PROXY_USB_DISCOVERY_H_
