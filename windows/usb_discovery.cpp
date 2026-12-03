#include "usb_discovery.h"
#include "usb_error.h"

#include <windows.h>
#include <cfg.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <winioctl.h>
#include <initguid.h>
#include <devpkey.h>
#include <usbiodef.h>
#include <usb.h>
#include <usbioctl.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <system_error>
#include <utility>

namespace usb_host_proxy {
namespace {

struct CloseDeviceInfoSet {
  void operator()(HDEVINFO handle) const {
    if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle);
  }
};

struct CloseFile {
  void operator()(HANDLE handle) const {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  }
};

using DeviceInfoSet = std::unique_ptr<void, CloseDeviceInfoSet>;
using HubFile = std::unique_ptr<void, CloseFile>;

struct DevicePath {
  DEVINST node;
  std::wstring path;
};

[[noreturn]] void ThrowWindowsError(DWORD error, const char* source) {
  const auto message = error ? std::system_category().message(static_cast<int>(error))
                             : std::string("Windows USB discovery failed");
  throw NativeFailure(message.c_str(), source, error);
}

bool InterfaceDisappeared(DWORD error) {
  return error == ERROR_NO_SUCH_DEVICE_INTERFACE ||
         error == ERROR_NO_SUCH_DEVINST || error == ERROR_DEVICE_NOT_CONNECTED;
}

std::vector<DevicePath> EnumerateInterfaces(const GUID& class_guid) {
  DeviceInfoSet devices(SetupDiGetClassDevsW(
      &class_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));
  if (devices.get() == INVALID_HANDLE_VALUE) {
    ThrowWindowsError(GetLastError(), "SetupDiGetClassDevsW/GetLastError");
  }

  std::vector<DevicePath> result;
  for (DWORD index = 0;; ++index) {
    SP_DEVICE_INTERFACE_DATA interface_data{};
    interface_data.cbSize = sizeof(interface_data);
    if (!SetupDiEnumDeviceInterfaces(devices.get(), nullptr, &class_guid,
                                     index, &interface_data)) {
      const auto error = GetLastError();
      if (error == ERROR_NO_MORE_ITEMS) break;
      ThrowWindowsError(error, "SetupDiEnumDeviceInterfaces/GetLastError");
    }
    if ((interface_data.Flags & SPINT_ACTIVE) == 0) continue;

    DWORD length = 0;
    SetupDiGetDeviceInterfaceDetailW(devices.get(), &interface_data, nullptr, 0,
                                     &length, nullptr);
    const auto probe_error = GetLastError();
    if (InterfaceDisappeared(probe_error)) continue;
    if (probe_error != ERROR_INSUFFICIENT_BUFFER) {
      ThrowWindowsError(probe_error, "SetupDiGetDeviceInterfaceDetailW/GetLastError");
    }
    if (length < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
      throw NativeFailure("SetupDiGetDeviceInterfaceDetailW returned an invalid buffer size",
                          "SetupDiGetDeviceInterfaceDetailW/size");
    }
    auto bytes = std::make_unique<uint8_t[]>(length);
    auto* detail = new (bytes.get()) SP_DEVICE_INTERFACE_DETAIL_DATA_W{};
    detail->cbSize = sizeof(*detail);
    SP_DEVINFO_DATA device_data{};
    device_data.cbSize = sizeof(device_data);
    if (!SetupDiGetDeviceInterfaceDetailW(devices.get(), &interface_data,
                                         detail, length, nullptr, &device_data)) {
      const auto error = GetLastError();
      if (InterfaceDisappeared(error)) continue;
      ThrowWindowsError(error, "SetupDiGetDeviceInterfaceDetailW/GetLastError");
    }
    result.push_back({device_data.DevInst, detail->DevicePath});
  }
  return result;
}

std::optional<DEVINST> FindDeviceNode(const std::wstring& path,
                                     GUID* interface_class = nullptr) {
  DeviceInfoSet devices(SetupDiCreateDeviceInfoList(nullptr, nullptr));
  if (devices.get() == INVALID_HANDLE_VALUE) return std::nullopt;

  SP_DEVICE_INTERFACE_DATA interface_data{};
  interface_data.cbSize = sizeof(interface_data);
  if (!SetupDiOpenDeviceInterfaceW(devices.get(), path.c_str(), 0,
                                  &interface_data) ||
      (interface_data.Flags & SPINT_ACTIVE) == 0) {
    return std::nullopt;
  }
  SP_DEVINFO_DATA device_data{};
  device_data.cbSize = sizeof(device_data);
  SetupDiGetDeviceInterfaceDetailW(devices.get(), &interface_data, nullptr, 0,
                                   nullptr, &device_data);
  // With no path buffer, SetupAPI still fills DeviceInfoData for this interface.
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return std::nullopt;
  if (interface_class) *interface_class = interface_data.InterfaceClassGuid;
  return device_data.DevInst;
}

std::optional<DEVINST> ParentOf(DEVINST child) {
  DEVINST parent = 0;
  if (CM_Get_Parent(&parent, child, 0) != CR_SUCCESS) return std::nullopt;
  return parent;
}

std::wstring DeviceInstanceId(DEVINST node) {
  std::array<wchar_t, MAX_DEVICE_ID_LEN> id{};
  if (CM_Get_Device_IDW(node, id.data(), static_cast<ULONG>(id.size()), 0) !=
      CR_SUCCESS) {
    return {};
  }
  return id.data();
}

std::vector<std::wstring> PathsForInterfaceClass(
    GUID class_guid, std::wstring& instance_id) {
  constexpr ULONG flags = CM_GET_DEVICE_INTERFACE_LIST_PRESENT;
  auto* id = instance_id.data();
  for (;;) {
    ULONG length = 0;
    if (CM_Get_Device_Interface_List_SizeW(&length, &class_guid, id, flags) !=
            CR_SUCCESS ||
        length <= 1) {
      return {};
    }
    std::vector<wchar_t> buffer(length);
    const auto status = CM_Get_Device_Interface_ListW(
        &class_guid, id, buffer.data(), length, flags);
    if (status == CR_BUFFER_SMALL) continue;
    if (status != CR_SUCCESS) return {};

    std::vector<std::wstring> paths;
    for (const auto* entry = buffer.data(); *entry != L'\0';) {
      paths.emplace_back(entry);
      entry += paths.back().size() + 1;
    }
    return paths;
  }
}

std::optional<ULONG> HubPortOf(DEVINST node) {
  ULONG port = 0;
  ULONG size = sizeof(port);
  DEVPROPTYPE type = 0;
  // DEVPKEY_Device_Address is the hub port for a physical USB devnode.
  if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_Address, &type,
                             reinterpret_cast<PBYTE>(&port), &size, 0) !=
          CR_SUCCESS ||
      size != sizeof(port) || port == 0 || port == ULONG_MAX) {
    return std::nullopt;
  }
  return port;
}

struct HubConnection {
  USB_DEVICE_DESCRIPTOR descriptor;
  uint8_t active_configuration;
  uint8_t speed;
};

struct HubPort {
  DEVINST node;
  ULONG number;
  HubFile file;
};

std::optional<HubPort> OpenParentHubFor(const std::wstring& path) {
  const auto node = FindDeviceNode(path);
  if (!node) return std::nullopt;
  const auto parent = ParentOf(*node);
  const auto port = HubPortOf(*node);
  if (!parent || !port) return std::nullopt;
  auto parent_id = DeviceInstanceId(*parent);
  if (parent_id.empty()) return std::nullopt;
  const auto hubs = PathsForInterfaceClass(GUID_DEVINTERFACE_USB_HUB, parent_id);
  for (const auto& hub : hubs) {
    HubFile file(CreateFileW(hub.c_str(), GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr));
    if (file.get() != INVALID_HANDLE_VALUE) {
      return HubPort{*node, *port, std::move(file)};
    }
  }
  return std::nullopt;
}

std::optional<HubConnection> ReadHubConnection(HANDLE hub, ULONG port) {
  constexpr size_t header_size = offsetof(USB_NODE_CONNECTION_INFORMATION_EX,
                                           PipeList);
  // A USB device can have at most 15 non-control endpoint addresses per way.
  std::array<uint8_t, header_size + 30 * sizeof(USB_PIPE_INFO)> buffer{};
  std::memcpy(buffer.data() + offsetof(USB_NODE_CONNECTION_INFORMATION_EX,
                                      ConnectionIndex), &port, sizeof(port));
  DWORD returned = 0;
  if (!DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
                       buffer.data(), static_cast<DWORD>(buffer.size()),
                       buffer.data(), static_cast<DWORD>(buffer.size()),
                       &returned, nullptr) ||
      returned < header_size) {
    return std::nullopt;
  }
  USB_CONNECTION_STATUS status;
  std::memcpy(&status, buffer.data() + offsetof(USB_NODE_CONNECTION_INFORMATION_EX,
                                               ConnectionStatus), sizeof(status));
  HubConnection result{{}, buffer[offsetof(USB_NODE_CONNECTION_INFORMATION_EX,
                                         CurrentConfigurationValue)],
                       buffer[offsetof(USB_NODE_CONNECTION_INFORMATION_EX,
                                       Speed)]};
  std::memcpy(&result.descriptor,
              buffer.data() + offsetof(USB_NODE_CONNECTION_INFORMATION_EX,
                                      DeviceDescriptor),
              sizeof(result.descriptor));
  if (status == NoDeviceConnected ||
      result.descriptor.bLength != sizeof(USB_DEVICE_DESCRIPTOR) ||
      result.descriptor.bDescriptorType != USB_DEVICE_DESCRIPTOR_TYPE) {
    return std::nullopt;
  }
  return result;
}

std::optional<bool> ReadSuperSpeed(HANDLE hub, ULONG port) {
  USB_NODE_CONNECTION_INFORMATION_EX_V2 extended{};
  extended.ConnectionIndex = port;
  extended.Length = sizeof(extended);
  extended.SupportedUsbProtocols.Usb300 = 1;
  DWORD returned = 0;
  if (DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2,
                      &extended, sizeof(extended), &extended, sizeof(extended),
                      &returned, nullptr) &&
      returned >= sizeof(extended)) {
    return extended.Flags.DeviceIsOperatingAtSuperSpeedOrHigher ||
           extended.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher;
  }
  return std::nullopt;
}

std::optional<std::vector<uint8_t>> GetDescriptor(
    HANDLE hub, ULONG port, uint8_t type, uint8_t index, uint16_t language,
    uint16_t length) {
  constexpr size_t header_size = offsetof(USB_DESCRIPTOR_REQUEST, Data);
  std::vector<uint8_t> buffer(header_size + length);
  std::memcpy(buffer.data() + offsetof(USB_DESCRIPTOR_REQUEST, ConnectionIndex),
              &port, sizeof(port));
  // The USB hub fills bmRequest and bRequest for its GET_DESCRIPTOR request.
  const uint16_t setup[] = {0, static_cast<uint16_t>((type << 8) | index),
                            language, length};
  std::memcpy(buffer.data() + offsetof(USB_DESCRIPTOR_REQUEST, SetupPacket),
              setup, sizeof(setup));
  DWORD returned = 0;
  if (!DeviceIoControl(hub, IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION,
                       buffer.data(), static_cast<DWORD>(buffer.size()),
                       buffer.data(), static_cast<DWORD>(buffer.size()),
                       &returned, nullptr) ||
      returned < header_size || returned > buffer.size()) {
    return std::nullopt;
  }
  return std::vector<uint8_t>(buffer.begin() + header_size,
                              buffer.begin() + returned);
}

uint16_t ReadWord(const uint8_t* bytes) {
  return static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
}

std::string ToUtf8(std::wstring_view value) {
  if (value.empty()) return {};
  const auto length = static_cast<int>(value.size());
  const auto bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), length,
                                         nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) return {};
  std::string result(bytes, '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), length, result.data(), bytes,
                      nullptr, nullptr);
  return result;
}

std::optional<std::vector<uint8_t>> GetConfiguration(HANDLE hub, ULONG port,
                                                      uint8_t index) {
  constexpr uint16_t header_size = sizeof(USB_CONFIGURATION_DESCRIPTOR);
  auto header = GetDescriptor(hub, port, USB_CONFIGURATION_DESCRIPTOR_TYPE,
                              index, 0, header_size);
  if (!header || header->size() < header_size) return std::nullopt;
  if ((*header)[0] < header_size ||
      (*header)[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE) {
    return std::vector<uint8_t>{};
  }

  const auto length = ReadWord(header->data() + 2);
  if (length < (*header)[0]) return std::vector<uint8_t>{};
  if (length == header_size) return header;
  auto bytes = GetDescriptor(hub, port, USB_CONFIGURATION_DESCRIPTOR_TYPE,
                             index, 0, length);
  if (!bytes || bytes->size() < length) return std::nullopt;
  if ((*bytes)[0] < header_size || (*bytes)[0] > length ||
      (*bytes)[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE ||
      ReadWord(bytes->data() + 2) != length) {
    return std::vector<uint8_t>{};
  }
  return bytes;
}

class StringDescriptors {
 public:
  StringDescriptors(HANDLE hub, ULONG port) : hub_(hub), port_(port) {}

  std::optional<std::string> Read(uint8_t index) {
    if (index == 0) return std::nullopt;
    auto [entry, inserted] = strings_.try_emplace(index);
    if (!inserted) return entry->second;

    if (!languages_) {
      languages_.emplace();
      const auto bytes = Descriptor(0, 0);
      if (!bytes) retry_reads_ = true;
      if (bytes) {
        for (size_t offset = 2; offset < bytes->size(); offset += 2) {
          languages_->push_back(ReadWord(bytes->data() + offset));
        }
      }
    }
    bool failed = false;
    for (const auto language : *languages_) {
      const auto bytes = Descriptor(index, language);
      if (!bytes) {
        failed = true;
        continue;
      }
      if (bytes->empty()) continue;
      std::wstring value;
      for (size_t offset = 2; offset < bytes->size(); offset += 2) {
        value.push_back(static_cast<wchar_t>(ReadWord(bytes->data() + offset)));
      }
      entry->second = ToUtf8(value);
      return entry->second;
    }
    retry_reads_ = retry_reads_ || failed;
    return entry->second;
  }

  bool NeedsRetry() const { return retry_reads_; }

 private:
  std::optional<std::vector<uint8_t>> Descriptor(uint8_t index,
                                                  uint16_t language) const {
    auto bytes = GetDescriptor(hub_, port_, USB_STRING_DESCRIPTOR_TYPE, index,
                               language, 255);
    if (!bytes || bytes->size() < 2) return std::nullopt;
    const auto length = (*bytes)[0];
    if (length < 2 || length % 2 != 0 || length < bytes->size() ||
        (*bytes)[1] != USB_STRING_DESCRIPTOR_TYPE) {
      return std::vector<uint8_t>{};
    }
    if (length > bytes->size()) return std::nullopt;
    return bytes;
  }

  HANDLE hub_;
  ULONG port_;
  std::optional<std::vector<uint16_t>> languages_;
  std::map<uint8_t, std::optional<std::string>> strings_;
  bool retry_reads_ = false;
};

std::wstring ShortServiceName(DEVINST node) {
  // Only the names WinUSB, USBHUB and USBHUB3 are queried by this backend.
  std::array<wchar_t, 8> value{};
  DEVPROPTYPE type = 0;
  ULONG size = sizeof(value);
  if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_Service, &type,
                             reinterpret_cast<PBYTE>(value.data()), &size, 0) !=
          CR_SUCCESS ||
      type != DEVPROP_TYPE_STRING || size < sizeof(wchar_t) ||
      size > sizeof(value) || size % sizeof(wchar_t) != 0) {
    return {};
  }
  return std::wstring(value.data(), size / sizeof(wchar_t) - 1);
}

bool IsSystemHubService(std::wstring_view service) {
  return EqualsPath(service, L"USBHUB") || EqualsPath(service, L"USBHUB3");
}

std::optional<uint8_t> FirstInterfaceHint(std::wstring_view instance_id) {
  // USB's composite function IDs may contain MI_zz in their hardware-ID part.
  const auto first_slash = instance_id.find(L'\\');
  if (first_slash == std::wstring_view::npos) return std::nullopt;
  const auto rest = instance_id.substr(first_slash + 1);
  const auto hardware_id = rest.substr(0, rest.find(L'\\'));
  if (hardware_id.size() < 6 ||
      !EqualsPath(hardware_id.substr(hardware_id.size() - 6, 4), L"&MI_")) {
    return std::nullopt;
  }
  const auto hex_digit = [](wchar_t digit) {
    if (digit >= L'0' && digit <= L'9') return digit - L'0';
    if (digit >= L'A' && digit <= L'F') return digit - L'A' + 10;
    if (digit >= L'a' && digit <= L'f') return digit - L'a' + 10;
    return -1;
  };
  const auto high = hex_digit(hardware_id[hardware_id.size() - 2]);
  const auto low = hex_digit(hardware_id.back());
  if (high < 0 || low < 0) return std::nullopt;
  return static_cast<uint8_t>((high << 4) | low);
}

}  // namespace

bool EqualsPath(std::wstring_view left, std::wstring_view right) {
  if (left.size() != right.size()) return false;
  if (left.empty()) return true;
  return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                              right.data(), static_cast<int>(right.size()),
                              TRUE) == CSTR_EQUAL;
}

std::string DeviceName(std::wstring_view path) {
  return ToUtf8(path);
}

std::optional<Configuration> ParseConfigurationDescriptor(
    const std::vector<uint8_t>& bytes, bool super_speed,
    const std::function<std::optional<std::string>(uint8_t)>& get_string) {
  if (bytes.size() < sizeof(USB_CONFIGURATION_DESCRIPTOR) ||
      bytes[0] < sizeof(USB_CONFIGURATION_DESCRIPTOR) ||
      bytes[0] > bytes.size() || bytes[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE ||
      ReadWord(bytes.data() + 2) != bytes.size()) {
    return std::nullopt;
  }

  Configuration config{bytes[5], bytes[7], bytes[8] * (super_speed ? 8 : 2),
                       get_string(bytes[6]), {}, bytes[6]};
  Interface* interface = nullptr;
  for (size_t offset = bytes[0]; offset < bytes.size();) {
    const auto* descriptor = bytes.data() + offset;
    const auto length = descriptor[0];
    if (length < 2 || length > bytes.size() - offset) return std::nullopt;
    if (descriptor[1] == USB_INTERFACE_DESCRIPTOR_TYPE) {
      if (length < sizeof(USB_INTERFACE_DESCRIPTOR)) return std::nullopt;
      config.interfaces.push_back({descriptor[2], descriptor[3], descriptor[5],
                                   descriptor[6], descriptor[7],
                                   get_string(descriptor[8]), {}, descriptor[8]});
      interface = &config.interfaces.back();
    } else if (descriptor[1] == USB_ENDPOINT_DESCRIPTOR_TYPE) {
      if (!interface || length < sizeof(USB_ENDPOINT_DESCRIPTOR)) {
        return std::nullopt;
      }
      interface->endpoints.push_back({descriptor[2], descriptor[3],
                                      ReadWord(descriptor + 4), descriptor[6]});
    }
    offset += length;
  }
  return config;
}

std::vector<std::wstring> EnumerateDevicePaths() {
  auto devices = EnumerateInterfaces(GUID_DEVINTERFACE_USB_DEVICE);
  auto hubs = EnumerateInterfaces(GUID_DEVINTERFACE_USB_HUB);
  const auto is_hub = [&](DEVINST node) {
    return std::any_of(hubs.begin(), hubs.end(), [&](const DevicePath& hub) {
      return hub.node == node;
    });
  };
  std::vector<std::wstring> paths;
  for (auto& device : devices) {
    // An external hub is listed under the hub class, which supplies its events.
    const auto parent = ParentOf(device.node);
    if (!parent || !is_hub(*parent) || is_hub(device.node)) continue;
    // The hub class may not yet be active during installation of its driver.
    if (IsSystemHubService(ShortServiceName(device.node))) {
      ULONG status = 0;
      ULONG problem = 0;
      if (CM_Get_DevNode_Status(&status, &problem, device.node, 0) != CR_SUCCESS ||
          (status & DN_HAS_PROBLEM) == 0) {
        continue;
      }
    }
    paths.push_back(std::move(device.path));
  }
  for (auto& hub : hubs) {
    const auto parent = ParentOf(hub.node);
    // A root hub's parent is a host controller rather than another USB hub.
    if (parent && is_hub(*parent)) {
      paths.push_back(std::move(hub.path));
    }
  }
  return paths;
}

std::optional<Device> ReadDevice(const std::wstring& path,
                                 const Device* previous) {
  const auto port = OpenParentHubFor(path);
  if (!port) return std::nullopt;
  const auto hub = port->file.get();
  const auto info = ReadHubConnection(hub, port->number);
  if (!info) return std::nullopt;

  const auto& descriptor = info->descriptor;
  const auto* first = reinterpret_cast<const uint8_t*>(&descriptor);
  const auto* end = first + sizeof(descriptor);
  if (previous &&
      !std::equal(previous->raw_device_descriptor.begin(),
                  previous->raw_device_descriptor.end(), first, end)) {
    return std::nullopt;
  }
  Device device = previous
      ? *previous
      : Device{descriptor.bDeviceClass, descriptor.bDeviceSubClass,
               descriptor.bDeviceProtocol, descriptor.idVendor,
               descriptor.idProduct, descriptor.bcdDevice, {}, {}, {},
               std::vector<ConfigurationSnapshot>(descriptor.bNumConfigurations),
               {first, end}};

  const auto operating_at_super_speed = ReadSuperSpeed(hub, port->number);
  // A descriptor retry can retain the earlier speed when the V2 query fails.
  if (operating_at_super_speed.has_value() || !previous) {
    device.speed = operating_at_super_speed.value_or(false)
                       ? static_cast<uint8_t>(UsbSuperSpeed)
                       : info->speed;
  }
  // Preserve the descriptor-based fallback for interpreting bMaxPower.
  const bool super_speed = operating_at_super_speed.value_or(
      info->speed >= UsbSuperSpeed || descriptor.bcdUSB >= 0x0300);

  StringDescriptors strings(hub, port->number);
  if (!device.manufacturer) {
    device.manufacturer = strings.Read(descriptor.iManufacturer);
  }
  if (!device.product) device.product = strings.Read(descriptor.iProduct);
  if (!device.serial) device.serial = strings.Read(descriptor.iSerialNumber);
  device.retry_descriptor_reads = false;
  for (size_t index = 0; index < device.configurations.size(); ++index) {
    auto& configuration = device.configurations[index];
    if (configuration.raw) {
      // Existing bytes are kept at their original ordinal. Only fill names
      // the earlier snapshot did not obtain.
      if (auto& parsed = configuration.descriptor) {
        if (!parsed->name) parsed->name = strings.Read(parsed->name_index);
        for (auto& interface : parsed->interfaces) {
          if (!interface.name) interface.name = strings.Read(interface.name_index);
        }
      }
      continue;
    }
    configuration.raw = GetConfiguration(hub, port->number,
                                         static_cast<uint8_t>(index));
    if (!configuration.raw) {
      device.retry_descriptor_reads = true;
      continue;
    }
    if (configuration.raw->empty()) continue;
    configuration.descriptor = ParseConfigurationDescriptor(
        *configuration.raw, super_speed, [&](uint8_t string_index) {
          return strings.Read(string_index);
        });
  }
  device.retry_descriptor_reads =
      device.retry_descriptor_reads || strings.NeedsRetry();
  // A different device can arrive on the same hub port while reads are running.
  if (FindDeviceNode(path) != port->node) return std::nullopt;
  return device;
}

std::optional<uint8_t> ReadActiveConfiguration(const std::wstring& path) {
  const auto port = OpenParentHubFor(path);
  if (!port) return std::nullopt;
  const auto info = ReadHubConnection(port->file.get(), port->number);
  if (!info || FindDeviceNode(path) != port->node) return std::nullopt;
  return info->active_configuration;
}

std::vector<WinUsbFunction> FindWinUsbFunctions(
    const std::wstring& physical_path, bool include_paths) {
  GUID interface_class{};
  const auto physical = FindDeviceNode(physical_path, &interface_class);
  if (!physical) return {};
  if (IsSystemHubService(ShortServiceName(*physical))) return {};

  std::vector<WinUsbFunction> functions;
  const auto add_if_winusb = [&](DEVINST node) {
    if (!EqualsPath(ShortServiceName(node), L"WinUSB")) return;
    auto id = DeviceInstanceId(node);
    if (id.empty()) return;
    const auto hint = FirstInterfaceHint(id);
    functions.push_back({std::move(id), {}, hint});
  };
  add_if_winusb(*physical);

  // Composite USB functions are direct children of the USB generic parent.
  // A hub's attached devices are physically separate and must never count here.
  if (!IsEqualGUID(interface_class, GUID_DEVINTERFACE_USB_HUB)) {
    DEVINST child = 0;
    if (CM_Get_Child(&child, *physical, 0) == CR_SUCCESS) {
      do {
        add_if_winusb(child);
      } while (CM_Get_Sibling(&child, child, 0) == CR_SUCCESS);
    }
  }

  if (!include_paths || functions.empty()) return functions;
  // WinUSB function installations can use custom interface GUIDs. Limit the
  // search to the actual WinUSB devnodes, prioritizing their function links.
  const auto add_paths = [&](const GUID& guid) {
    for (auto& function : functions) {
      auto paths = PathsForInterfaceClass(guid, function.instance_id);
      for (auto& path : paths) {
        function.paths.push_back(std::move(path));
      }
    }
  };
  for (ULONG index = 0;; ++index) {
    GUID guid{};
    const auto status =
        CM_Enumerate_Classes(index, &guid, CM_ENUMERATE_CLASSES_INTERFACE);
    if (status == CR_INVALID_DATA) continue;
    if (status != CR_SUCCESS) break;
    if (IsEqualGUID(guid, GUID_DEVINTERFACE_USB_DEVICE) ||
        IsEqualGUID(guid, GUID_DEVINTERFACE_USB_HUB)) {
      continue;
    }
    add_paths(guid);
  }
  add_paths(GUID_DEVINTERFACE_USB_DEVICE);
  add_paths(GUID_DEVINTERFACE_USB_HUB);
  return functions;
}

}  // namespace usb_host_proxy
