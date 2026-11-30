#include "../usb_discovery.h"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

void Check(bool condition, const char* message) {
  if (condition) return;
  std::cerr << message << '\n';
  std::exit(1);
}

std::optional<std::string> ReadString(uint8_t index) {
  if (index == 0) return std::nullopt;
  return "USB string " + std::to_string(index);
}

std::vector<uint8_t> TestConfiguration() {
  return {
      9, 2, 67, 0, 2, 7, 1, 0xe0, 25,             // Configuration
      8, 11, 3, 2, 0xff, 0, 0, 0,                 // Interface association
      9, 4, 3, 0, 0, 0xff, 2, 4, 2,              // Interface 3, alternate 0
      9, 4, 3, 2, 1, 0xff, 2, 4, 3,              // Interface 3, alternate 2
      3, 0x24, 0,                                  // Class-specific descriptor
      7, 5, 0x81, 2, 0x34, 0x12, 4,              // IN endpoint
      6, 0x30, 0, 0, 0, 0,                         // Endpoint companion
      9, 4, 4, 0, 1, 0xff, 0, 0, 0,              // Interface 4, alternate 0
      7, 5, 0x02, 3, 64, 0, 5,                    // OUT endpoint
  };
}

void DescriptorHierarchy() {
  const auto bytes = TestConfiguration();
  auto config = usb_host_proxy::ParseConfigurationDescriptor(
      bytes, false, ReadString);
  Check(config.has_value(), "Composite configuration did not parse");
  Check(config->value == 7 && config->attributes == 0xe0 &&
            config->max_power_ma == 50 && config->name == "USB string 1",
        "Configuration fields changed");
  Check(config->interfaces.size() == 3,
        "All interface alternates must remain distinct");

  const auto& first = config->interfaces[0];
  const auto& alternate = config->interfaces[1];
  const auto& last = config->interfaces[2];
  Check(first.number == 3 && first.alternate_setting == 0 &&
            first.endpoints.empty() && first.name == "USB string 2",
        "The default setting has incorrect fields or endpoints");
  Check(alternate.number == 3 && alternate.alternate_setting == 2 &&
            alternate.interface_class == 0xff && alternate.subclass == 2 &&
            alternate.protocol == 4 && alternate.name == "USB string 3" &&
            alternate.endpoints.size() == 1,
        "The non-default setting is missing or was flattened");
  const auto& in = alternate.endpoints[0];
  Check(in.address == 0x81 && in.attributes == 2 &&
            in.max_packet_size == 0x1234 && in.interval == 4,
        "The IN endpoint's descriptor fields changed");
  Check(last.number == 4 && !last.name && last.endpoints.size() == 1 &&
            last.endpoints[0].address == 0x02,
        "The OUT endpoint was assigned to an incorrect interface");

  config = usb_host_proxy::ParseConfigurationDescriptor(bytes, true, ReadString);
  Check(config && config->max_power_ma == 200,
        "SuperSpeed configuration power must use eight-milliamp units");
}

void RejectMalformedDescriptors() {
  auto bytes = TestConfiguration();
  bytes[9] = 0;
  Check(!usb_host_proxy::ParseConfigurationDescriptor(bytes, false, ReadString),
        "A zero-length nested descriptor was accepted");
  bytes = TestConfiguration();
  bytes.pop_back();
  Check(!usb_host_proxy::ParseConfigurationDescriptor(bytes, false, ReadString),
        "A configuration shorter than wTotalLength was accepted");
  bytes[2] = static_cast<uint8_t>(bytes.size());
  Check(!usb_host_proxy::ParseConfigurationDescriptor(bytes, false, ReadString),
        "A truncated nested descriptor was accepted");

  const std::vector<uint8_t> orphan_endpoint{
      9, 2, 16, 0, 0, 1, 0, 0x80, 0,
      7, 5, 0x81, 2, 64, 0, 1,
  };
  Check(!usb_host_proxy::ParseConfigurationDescriptor(orphan_endpoint, false,
                                                      ReadString),
        "An endpoint with no interface was accepted");
}

}  // namespace

int main() {
  DescriptorHierarchy();
  RejectMalformedDescriptors();
  return 0;
}
