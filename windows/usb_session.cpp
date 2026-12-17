#include "usb_session.h"
#include "usb_error.h"

#include <winusb.h>
#include <realtimeapiset.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <condition_variable>
#include <cstddef>
#include <limits>
#include <list>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "dart_api_dl.h"

#ifdef USB_HOST_PROXY_FFI_TEST
namespace usb_fixture {
void RecordWaitRegistration() noexcept;
}  // namespace usb_fixture
#endif

namespace usb_host_proxy {
namespace {

constexpr GUID kUsbDevice = {0xa5dcbf10, 0x6530, 0x11d2,
                             {0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed}};
constexpr GUID kUsbHub = {0xf18a0e88, 0xc30c, 0x11d0,
                          {0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8}};
enum class Message : int64_t { reply, attached, detached, ended, connection_closed };

Dart_CObject DartInt(int64_t value) {
  Dart_CObject object{};
  object.type = Dart_CObject_kInt64;
  object.value.as_int64 = value;
  return object;
}

template <size_t N>
bool Post(int64_t port, Dart_CObject* (&values)[N]) {
  Dart_CObject message{};
  message.type = Dart_CObject_kArray;
  message.value.as_array.length = static_cast<intptr_t>(N);
  message.value.as_array.values = values;
  return Dart_PostCObject_DL(port, &message);
}

bool PostReply(int64_t port, int64_t id, Status code, int64_t number,
                const uint8_t* bytes, size_t size, int64_t token = 0,
                const char* error_source = nullptr,
                std::optional<DWORD> win32_error = std::nullopt,
                int64_t transferred = -1) {
  auto kind = DartInt(static_cast<int64_t>(Message::reply));
  auto request = DartInt(id);
  auto status = DartInt(static_cast<int32_t>(code));
  auto value = DartInt(number);
  auto transfer = DartInt(token);
  Dart_CObject data{};
  data.type = Dart_CObject_kNull;
  if (size) {
    data.type = Dart_CObject_kTypedData;
    data.value.as_typed_data.type = Dart_TypedData_kUint8;
    data.value.as_typed_data.length = static_cast<intptr_t>(size);
    data.value.as_typed_data.values = bytes;
  }
  Dart_CObject source{};
  source.type = Dart_CObject_kNull;
  if (error_source) {
    source.type = Dart_CObject_kString;
    source.value.as_string = const_cast<char*>(error_source);
  }
  Dart_CObject native_error{};
  native_error.type = Dart_CObject_kNull;
  if (win32_error) native_error = DartInt(*win32_error);
  Dart_CObject byte_count{};
  byte_count.type = Dart_CObject_kNull;
  if (transferred >= 0) byte_count = DartInt(transferred);
  Dart_CObject* values[] = {&kind, &request, &status, &value, &data, &transfer,
                           &source, &native_error, &byte_count};
  return Post(port, values);
}

bool PostReply(int64_t port, int64_t id, const Reply& reply) {
  return PostReply(port, id, reply.status, reply.value, reply.data.data(),
                    reply.data.size(), 0, reply.error_source, reply.win32_error,
                    reply.transferred);
}

Reply Number(int64_t value) { return {Status::ok, value, {}}; }
Reply Win32Diagnostic(Reply reply, const char* source, DWORD code) {
  reply.error_source = source;
  reply.win32_error = code;
  return reply;
}
Reply Win32Boolean(BOOL success, const char* source) {
  if (success) return Number(true);
  const auto code = GetLastError();
  return Win32Diagnostic(Number(false), source, code);
}
Reply Text(const std::optional<std::string>& value) {
  if (!value) return {Status::absent};
  return {Status::ok, 0, {value->begin(), value->end()}};
}

template <typename T>
const T* At(const std::vector<T>& items, int32_t index) {
  return index >= 0 && static_cast<size_t>(index) < items.size()
      ? &items[index] : nullptr;
}

void AppendLittleEndian(std::vector<uint8_t>& data, uint64_t value,
                        size_t length) {
  for (size_t i = 0; i < length; ++i) {
    data.push_back(static_cast<uint8_t>(value));
    value >>= 8;
  }
}

struct CloseFile {
  void operator()(HANDLE handle) const { CloseHandle(handle); }
};
struct FreeInterface {
  void operator()(WINUSB_INTERFACE_HANDLE handle) const { WinUsb_Free(handle); }
};
using File = std::unique_ptr<void, CloseFile>;
using InterfaceHandle = std::unique_ptr<void, FreeInterface>;

struct CloseWait {
  void operator()(PTP_WAIT wait) const { CloseThreadpoolWait(wait); }
};
struct CloseTimer {
  void operator()(PTP_TIMER timer) const { CloseThreadpoolTimer(timer); }
};

uint64_t ActiveTime() {
  ULONGLONG ticks = 0;
  QueryUnbiasedInterruptTimePrecise(&ticks);
  return ticks;
}

uint64_t Remaining(int64_t timeout, uint64_t start, uint64_t now) {
  const uint64_t elapsed = (now - start) / 10000;
  const auto duration = static_cast<uint64_t>(timeout);
  return elapsed < duration ? duration - elapsed : 0;
}

FILETIME RelativeTime(uint64_t milliseconds) {
  constexpr uint64_t max_ms = std::numeric_limits<int64_t>::max() / 10000;
  const auto ticks = uint64_t{0} - std::min(milliseconds, max_ms) * 10000;
  return {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
}

UCHAR CurrentAlternate(WINUSB_INTERFACE_HANDLE handle) {
  UCHAR setting = 0;
  if (!WinUsb_GetCurrentAlternateSetting(handle, &setting)) {
    throw NativeFailure("Could not read the WinUSB alternate setting",
                        "WinUsb_GetCurrentAlternateSetting/GetLastError", GetLastError());
  }
  return setting;
}

// A complete configuration snapshot names every alternate. With only one
// setting for this interface there is no alternate to disambiguate.
const Interface& ActiveInterface(const Configuration& config, UCHAR number,
                                 WINUSB_INTERFACE_HANDLE handle) {
  const Interface* first = nullptr;
  for (const auto& intf : config.interfaces) {
    if (intf.number != number) continue;
    if (first) {
      const auto alternate = CurrentAlternate(handle);
      for (const auto& candidate : config.interfaces) {
        if (candidate.number == number &&
            candidate.alternate_setting == alternate) {
          return candidate;
        }
      }
      const auto message = "Active WinUSB alternate setting " + std::to_string(alternate) +
                           " is missing from the USB configuration descriptor";
      throw NativeFailure(message.c_str(), "ActiveInterface");
    }
    first = &intf;
  }
  if (!first) throw NativeFailure("Could not locate the active USB interface", "ActiveInterface");
  return *first;
}

int InterfaceNumber(WINUSB_INTERFACE_HANDLE handle, Reply& failure) {
  USB_INTERFACE_DESCRIPTOR descriptor{};
  if (WinUsb_QueryInterfaceSettings(handle, 0, &descriptor)) {
    return descriptor.bInterfaceNumber;
  }
  const auto code = GetLastError();
  failure = Win32Diagnostic(Number(false), "WinUsb_QueryInterfaceSettings/GetLastError", code);
  return -1;
}

// Associated handles are freed before the primary handle, then the file closes.
struct Function {
  struct Associated {
    uint8_t number;
    UCHAR index;
    InterfaceHandle handle;
  };

  std::wstring instance_id;
  uint8_t configuration = 0;
  File file;
  InterfaceHandle primary;
  int primary_number = -1;
  unsigned next_associated = 0;
  std::vector<Associated> associated;
  std::bitset<256> claimed;
  std::optional<uint8_t> releasing;

  bool Retiring() const { return releasing && claimed.count() == 1; }

  bool IsClaimed(uint8_t number) const {
    return claimed.test(number) && releasing != number;
  }

  WINUSB_INTERFACE_HANDLE Handle(uint8_t number) const {
    if (primary_number == number) return primary.get();
    for (const auto& item : associated) {
      if (item.number == number) return item.handle.get();
    }
    return nullptr;
  }

  bool Acquire(uint8_t number, Reply& failure) {
    if (Handle(number)) return true;
    for (auto& item : associated) {
      if (item.number != number) continue;
      WINUSB_INTERFACE_HANDLE handle = nullptr;
      if (!WinUsb_GetAssociatedInterface(primary.get(), item.index, &handle)) {
        const auto code = GetLastError();
        failure = Win32Diagnostic(Number(false), "WinUsb_GetAssociatedInterface/GetLastError", code);
        return false;
      }
      item.handle.reset(handle);
      return true;
    }
    // Associated indexes are ordinals. Only the handle's descriptor identifies
    // its physical interface, including for vendor-defined Windows groups.
    while (next_associated < 255) {
      const auto index = static_cast<UCHAR>(next_associated);
      WINUSB_INTERFACE_HANDLE handle = nullptr;
      if (!WinUsb_GetAssociatedInterface(primary.get(), index, &handle)) {
        const auto code = GetLastError();
        if (code == ERROR_NO_MORE_ITEMS) {
          next_associated = 255;
        } else {
          failure = Win32Diagnostic(Number(false), "WinUsb_GetAssociatedInterface/GetLastError", code);
        }
        break;
      }
      InterfaceHandle owned(handle);
      const int member = InterfaceNumber(handle, failure);
      if (member < 0) break;
      associated.push_back({static_cast<uint8_t>(member), index,
                            member == number ? std::move(owned) : nullptr});
      ++next_associated;
      if (member == number) return true;
    }
    return false;
  }

  void Release(uint8_t number) {
    claimed.reset(number);
    for (auto& item : associated) {
      if (item.number == number) item.handle.reset();
    }
  }
};

std::optional<Function> OpenFunction(const WinUsbFunction& candidate,
                                     uint8_t configuration, Reply& failure) {
  for (const auto& path : candidate.paths) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      const auto code = GetLastError();
      failure = Win32Diagnostic(Number(false), "CreateFileW/GetLastError", code);
      continue;
    }
    Function function;
    function.file.reset(handle);
    WINUSB_INTERFACE_HANDLE primary = nullptr;
    if (!WinUsb_Initialize(handle, &primary)) {
      const auto code = GetLastError();
      failure = Win32Diagnostic(Number(false), "WinUsb_Initialize/GetLastError", code);
      continue;
    }
    function.primary.reset(primary);
    function.instance_id = candidate.instance_id;
    function.configuration = configuration;
    function.primary_number = InterfaceNumber(primary, failure);
    if (function.primary_number < 0) continue;
    return function;
  }
  return std::nullopt;
}

Reply ReadDescriptor(const Device& device, Operation op, int32_t a, int32_t b,
                     int32_t c, int32_t d) {
  if (op == Operation::device_int) {
    switch (a) {
      case 1: return Number(device.device_class);
      case 2: return Number(device.subclass);
      case 3: return Number(device.protocol);
      case 4: return Number(device.vendor_id);
      case 5: return Number(device.product_id);
      case 6: return Number(device.release);
      case 7: return Number(device.configurations.size());
      case 8: break;
      case 9: return Number(device.speed);
      default: throw std::logic_error("Unknown device descriptor field");
    }
  }
  if (op == Operation::device_string) {
    switch (a) {
      case 0: return Text(device.manufacturer);
      case 1: return Text(device.product);
      default: throw std::logic_error("Unknown device string descriptor field");
    }
  }
  if (op == Operation::device_int || op == Operation::interface_position) {
    if (op == Operation::interface_position && a < 0) return {Status::range};
    int64_t count = 0;
    for (size_t index = 0; index < device.configurations.size(); ++index) {
      const auto& configuration = device.configurations[index].descriptor;
      if (!configuration) {
        throw NativeFailure("USB configuration descriptor unavailable", "ReadDescriptor");
      }
      const auto size = static_cast<int64_t>(configuration->interfaces.size());
      if (op == Operation::interface_position && a < count + size) {
        return Number((static_cast<int64_t>(index) << 32) | (a - count));
      }
      count += size;
    }
    return op == Operation::device_int ? Number(count) : Reply{Status::range};
  }
  const auto* configuration = At(device.configurations, a);
  if (!configuration) return {Status::range};
  if (!configuration->descriptor) {
    throw NativeFailure("USB configuration descriptor unavailable", "ReadDescriptor");
  }
  const auto& config = *configuration->descriptor;
  if (op == Operation::configuration_int) {
    switch (b) {
      case 0: return Number(config.value);
      case 1: return Number(config.attributes);
      case 2: return Number(config.max_power_ma);
      case 3: return Number(config.interfaces.size());
      default: throw std::logic_error("Unknown configuration descriptor field");
    }
  }
  if (op == Operation::configuration_name) return Text(config.name);
  const auto* interface = At(config.interfaces, b);
  if (!interface) return {Status::range};
  if (op == Operation::interface_int) {
    switch (c) {
      case 0: return Number(interface->number);
      case 1: return Number(interface->alternate_setting);
      case 2: return Number(interface->interface_class);
      case 3: return Number(interface->subclass);
      case 4: return Number(interface->protocol);
      case 5: return Number(interface->endpoints.size());
      default: throw std::logic_error("Unknown interface descriptor field");
    }
  }
  if (op == Operation::interface_name) return Text(interface->name);
  const auto* endpoint = At(interface->endpoints, c);
  if (!endpoint) return {Status::range};
  switch (d) {
    case 0: return Number(endpoint->address);
    case 1: return Number(endpoint->attributes);
    case 2: return Number(endpoint->max_packet_size);
    case 3: return Number(endpoint->interval);
    default: throw std::logic_error("Unknown endpoint descriptor field");
  }
}

}  // namespace

DWORD Win32ErrorCode(const std::exception& error) noexcept {
  const auto* system = dynamic_cast<const std::system_error*>(&error);
  if (!system || system->code().category() != std::system_category()) return ERROR_SUCCESS;
  return static_cast<DWORD>(system->code().value());
}

Reply ExceptionReply(const std::exception& error, const char* boundary) {
  Reply reply{Status::native_error, 0, {}, boundary};
  if (const auto* failure = dynamic_cast<const NativeFailure*>(&error)) {
    reply.value = failure->value;
    reply.error_source = failure->source;
  } else if (const auto* system = dynamic_cast<const std::system_error*>(&error)) {
    const auto& code = system->code();
    if (code.category() == std::system_category()) {
      reply.value = static_cast<DWORD>(code.value());
      reply.error_source = "std::system_error/Win32";
    } else {
      reply.value = code.value();
      reply.error_source = code.category().name();
    }
  } else if (dynamic_cast<const std::logic_error*>(&error)) {
    reply.status = Status::internal_error;
  }
  try {
    const std::string_view message(error.what());
    reply.data.assign(message.begin(), message.end());
  } catch (...) {
    // Keep the source and code if copying the diagnostic text fails.
  }
  return reply;
}

struct UsbSession::DeviceState {
  DeviceState(int64_t id, std::wstring path)
      : id(id), path(std::move(path)), name(DeviceName(this->path)) {}

  void LoadDescriptors() {
    std::lock_guard lock(descriptor_load);
    const auto current = Descriptors();
    if (!valid || (current && !current->retry_descriptor_reads)) return;
    auto next = ReadDevice(path, current.get());
    if (next && valid) {
      std::atomic_store(&descriptors,
                        std::make_shared<const Device>(std::move(*next)));
    }
  }

  // Readers retain the snapshot even when a worker fills in missing data.
  std::shared_ptr<const Device> Descriptors() const {
    return std::atomic_load(&descriptors);
  }

  const int64_t id;
  const std::wstring path;
  const std::string name;
  std::atomic<bool> valid{true};
  bool winusb_supported = false;   // Protected by the session mutex.
  bool attached_reported = false;  // Protected by the session mutex.
  std::mutex function_probe;
  std::mutex descriptor_load;
  std::shared_ptr<const Device> descriptors;
};

struct UsbSession::Connection {
  Connection(UsbSession& owner, int64_t id, std::shared_ptr<DeviceState> device)
      : device(std::move(device)), owner(owner), id(id) {}

  bool IsActive() const { return !closing && device->valid; }

  Reply Call(Operation op, int64_t related, int32_t a, int32_t b) {
    std::unique_lock lock(mutex);
    if (!IsActive()) return {Status::invalid};
    const bool information = op == Operation::serial || op == Operation::raw;
    if (!information && related != device->id) return {Status::foreign};
    if (information) device->LoadDescriptors();
    const auto descriptors = device->Descriptors();
    if (closing || !device->valid) return {Status::invalid};
    if (op == Operation::raw && !descriptors) return {Status::absent};
    if (information && !descriptors) {
      throw NativeFailure("USB device descriptor unavailable", "Connection::Call");
    }
    if (op == Operation::serial) return Text(descriptors->serial);
    if (op == Operation::raw) {
      auto bytes = descriptors->RawDescriptors();
      return bytes ? Reply{Status::ok, 0, std::move(*bytes)} : Reply{Status::absent};
    }
    const Configuration* config = nullptr;
    const Interface* interface = nullptr;
    const auto status = ResolveInterface(descriptors.get(), a, b, config, interface);
    if (status != Status::ok) return {status};
    const auto number = interface->number;
    const auto value = config->value;
    if (op == Operation::claim) return Claim(number, value);

    if (op == Operation::release) return Release(lock, number, value);
    auto* function = FindClaim(number, value);
    if (!function) return {Status::preclaim};
    const auto handle = function->Handle(number);
    if (op == Operation::set_alternate) {
      return Win32Boolean(WinUsb_SetCurrentAlternateSetting(handle, interface->alternate_setting),
                          "WinUsb_SetCurrentAlternateSetting/GetLastError");
    }
    return Number(CurrentAlternate(handle));
  }

  std::optional<Reply> CallIo(int64_t request, Operation op, IoArguments& args) {
    if (op == Operation::request_wait) return Wait(request, args.timeout);
    if (op == Operation::cancel) return Cancel(args.value);

    std::lock_guard lock(mutex);
    if (!IsActive()) return Reply{Status::invalid};
    Route route{};
    const auto status = Resolve(op, args, route);
    if (status != Status::ok) return Reply{status};
    if (op == Operation::transfer || op == Operation::control ||
        op == Operation::queue) {
      return Issue(request, op, args, route);
    }
    if (!IsActive()) return Reply{Status::invalid};
    switch (op) {
      case Operation::reset_pipe:
        return Win32Boolean(WinUsb_ResetPipe(route.handle, route.pipe),
                            "WinUsb_ResetPipe/GetLastError");
      case Operation::abort_pipe:
        return Win32Boolean(WinUsb_AbortPipe(route.handle, route.pipe),
                            "WinUsb_AbortPipe/GetLastError");
      case Operation::flush_pipe:
        return Win32Boolean(WinUsb_FlushPipe(route.handle, route.pipe),
                            "WinUsb_FlushPipe/GetLastError");
      case Operation::set_pipe_policy: {
        uint8_t empty = 0;
        return Win32Boolean(WinUsb_SetPipePolicy(route.handle, route.pipe,
            static_cast<ULONG>(args.value), args.length,
            args.buffer ? args.buffer.get() : &empty), "WinUsb_SetPipePolicy/GetLastError");
      }
      case Operation::get_pipe_policy: {
        ULONG value = 0;
        ULONG size = sizeof(value);
        if (!WinUsb_GetPipePolicy(route.handle, route.pipe,
                                 static_cast<ULONG>(args.value), &size, &value)) {
          throw NativeFailure("Could not read the WinUSB pipe policy",
                              "WinUsb_GetPipePolicy/GetLastError", GetLastError());
        }
        if (size > sizeof(value)) {
          throw NativeFailure("Invalid WinUSB pipe policy size",
                              "WinUsb_GetPipePolicy/reported size", size);
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        return Reply{Status::ok, 0, {bytes, bytes + size}};
      }
      case Operation::get_descriptor: {
        std::vector<uint8_t> bytes(args.length);
        uint8_t empty = 0;
        ULONG size = 0;
        if (!WinUsb_GetDescriptor(route.handle, static_cast<UCHAR>(args.value >> 8),
            static_cast<UCHAR>(args.value), static_cast<USHORT>(args.value >> 16),
            bytes.empty() ? &empty : bytes.data(), args.length, &size)) {
          throw NativeFailure("Could not read the WinUSB descriptor",
                              "WinUsb_GetDescriptor/GetLastError", GetLastError());
        }
        if (size > bytes.size()) {
          throw NativeFailure("Invalid WinUSB descriptor size",
                              "WinUsb_GetDescriptor/reported size", size);
        }
        bytes.resize(size);
        return Reply{Status::ok, 0, std::move(bytes)};
      }
      case Operation::get_power_policy: {
        const auto policy = static_cast<ULONG>(args.value);
        ULONG value = 0;
        const auto capacity = static_cast<ULONG>(
            policy == AUTO_SUSPEND ? sizeof(UCHAR) : sizeof(value));
        ULONG size = capacity;
        if (!WinUsb_GetPowerPolicy(route.handle, policy, &size, &value)) {
          throw NativeFailure("Could not read the WinUSB power policy",
                              "WinUsb_GetPowerPolicy/GetLastError", GetLastError());
        }
        if (size > capacity) {
          throw NativeFailure("Invalid WinUSB power policy size",
                              "WinUsb_GetPowerPolicy/reported size", size);
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        return Reply{Status::ok, 0, {bytes, bytes + size}};
      }
      case Operation::set_power_policy: {
        if (args.length && !args.buffer) return Reply{Status::argument};
        uint8_t empty = 0;
        return Win32Boolean(WinUsb_SetPowerPolicy(route.handle, static_cast<ULONG>(args.value),
            args.length, args.buffer ? args.buffer.get() : &empty), "WinUsb_SetPowerPolicy/GetLastError");
      }
      default:
        throw std::logic_error("Unknown Windows USB I/O operation");
    }
  }

  void MarkClosing() { closing = true; }

  void BeginClose() {
    MarkClosing();
    std::lock_guard lock(io_mutex);
    if (draining) return;
    draining = true;
    completed.clear();
    if (wait_timer) SetThreadpoolTimer(wait_timer.get(), nullptr, 0, 0);
    {
      std::lock_guard session(owner.mutex_);
      if (owner.port_) {
        auto kind = DartInt(static_cast<int64_t>(Message::connection_closed));
        auto connection = DartInt(id);
        Dart_CObject* values[] = {&kind, &connection};
        Post(owner.port_, values);
      }
    }
    for (const auto& waiter : waiters) Send(waiter.request, Status::invalid);
    waiters.clear();
    for (auto& transfer : active) CancelTransfer(transfer);
  }

  void Close() {
    BeginClose();
    std::call_once(close_once, [this] {
      {
        std::unique_lock lock(io_mutex);
        io_drained.wait(lock, [this] { return active.empty(); });
      }
      if (wait_timer) {
        WaitForThreadpoolTimerCallbacks(wait_timer.get(), TRUE);
        wait_timer.reset();
      }
      std::unique_lock lock(mutex);
      released.wait(lock, [this] {
        return std::none_of(functions.begin(), functions.end(),
                            [](const auto& function) { return function->releasing.has_value(); });
      });
      functions.clear();
    });
  }

  const std::shared_ptr<DeviceState> device;

 private:
  struct Route {
    Function* function;
    WINUSB_INTERFACE_HANDLE handle;
    int number;  // -1 for function-wide operations on the primary handle.
    UCHAR pipe;
  };

  struct Transfer;
  using Transfers = std::list<Transfer>;
  static constexpr ULONG kUnknownCount = std::numeric_limits<ULONG>::max();
  struct Transfer {
    Connection* connection;
    Transfers::iterator position;
    Route route;
    int64_t request, timeout;
    uint64_t start = 0;
    ULONG length, count = kUnknownCount;
    bool input, queued;
    std::unique_ptr<uint8_t[]> buffer;
    OVERLAPPED overlapped{};
    File event;
    std::unique_ptr<TP_WAIT, CloseWait> wait;
    int64_t result = -1;
    std::optional<DWORD> error;
  };

  struct Waiter {
    int64_t request, timeout;
    uint64_t start;
  };

  Function* FindClaim(uint8_t number, uint8_t configuration,
                      bool allow_primary = false) const {
    for (const auto& function : functions) {
      if (function->configuration != configuration || function->Retiring()) continue;
      if (function->IsClaimed(number) ||
          (allow_primary && function->primary_number == number)) {
        return function.get();
      }
    }
    return nullptr;
  }

  static Status ResolveInterface(const Device* descriptors, int32_t configuration_index,
                                 int32_t interface_index, const Configuration*& configuration,
                                 const Interface*& intf) {
    if (!descriptors) {
      throw NativeFailure("USB device descriptor unavailable", "Connection::ResolveInterface");
    }
    const auto* config = At(descriptors->configurations, configuration_index);
    if (!config) return Status::range;
    if (!config->descriptor) {
      throw NativeFailure("USB configuration descriptor unavailable", "Connection::ResolveInterface");
    }
    configuration = &*config->descriptor;
    intf = At(configuration->interfaces, interface_index);
    return intf ? Status::ok : Status::range;
  }

  Status Resolve(Operation op, const IoArguments& args, Route& route) {
    const auto descriptors = device->Descriptors();
    if (op == Operation::control) {
      return ResolveControl(descriptors.get(), args, route);
    }
    if (args.device != device->id) return Status::foreign;
    const Configuration* config = nullptr;
    const Interface* intf = nullptr;
    const auto status = ResolveInterface(descriptors.get(), args.configuration,
                                         args.interface_index, config, intf);
    if (status != Status::ok) return status;
    const bool ep0 = args.endpoint == -1 &&
        (op == Operation::get_pipe_policy || op == Operation::set_pipe_policy);
    const bool descriptor = op == Operation::get_descriptor;
    const auto descriptor_type = static_cast<UCHAR>(args.value >> 8);
    const bool primary = op == Operation::get_power_policy || op == Operation::set_power_policy ||
        (descriptor && (descriptor_type == USB_DEVICE_DESCRIPTOR_TYPE ||
                        descriptor_type == USB_CONFIGURATION_DESCRIPTOR_TYPE));
    auto* function = FindClaim(intf->number, config->value, ep0 || primary);
    if (!function) return Status::preclaim;
    if (primary) {
      route = {function, function->primary.get(), -1, 0};
      return Status::ok;
    }
    const auto handle = function->Handle(intf->number);
    if (ep0 || descriptor) {
      route = {function, handle, intf->number, 0};
      return Status::ok;
    }
    const auto* endpoint = At(intf->endpoints, args.endpoint);
    if (!endpoint) return Status::range;
    if (&ActiveInterface(*config, intf->number, handle) != intf) {
      throw NativeFailure("USB endpoint is not in the active alternate setting", "Connection::Resolve");
    }
    if (op == Operation::transfer || op == Operation::queue) {
      const auto type = endpoint->attributes & USB_ENDPOINT_TYPE_MASK;
      if (type != USB_ENDPOINT_TYPE_BULK && type != USB_ENDPOINT_TYPE_INTERRUPT) {
        return Status::argument;
      }
    }
    route = {function, handle, intf->number, endpoint->address};
    return Status::ok;
  }

  Status ResolveControl(const Device* descriptors, const IoArguments& args,
                        Route& route) const {
    const auto recipient = args.value & 0x1f;
    const auto target = static_cast<UCHAR>(args.value >> 32);
    const bool addressed_pipe = recipient == 2 && (target & 0x7f) != 0;
    const bool primary = recipient != 1 && !addressed_pipe;
    if (args.device) {
      if (args.device != device->id) return Status::foreign;
      const Configuration* config = nullptr;
      const Interface* intf = nullptr;
      const auto status = ResolveInterface(descriptors, args.configuration,
                                           args.interface_index, config, intf);
      if (status != Status::ok) return status;
      auto* function = FindClaim(intf->number, config->value, primary);
      if (!function) return Status::preclaim;
      const auto handle = function->Handle(intf->number);
      if (addressed_pipe && !HasPipe(ActiveInterface(*config, intf->number, handle), target)) {
        return Status::argument;
      }
      route = primary ? Route{function, function->primary.get(), -1, 0}
                      : Route{function, handle, intf->number, 0};
      return Status::ok;
    }
    Function* selected = nullptr;
    for (const auto& item : functions) {
      auto* function = item.get();
      if (function->Retiring()) continue;
      if (primary) {
        if (selected) {
          throw NativeFailure("Several WinUSB functions are open; supply winUsbInterface",
                              "Connection::ResolveControl");
        }
        selected = function;
      } else if (!addressed_pipe && function->IsClaimed(target)) {
        if (route.function) {
          throw NativeFailure("USB interface is ambiguous; supply winUsbInterface",
                              "Connection::ResolveControl");
        }
        route = {function, function->Handle(target), target, 0};
      } else if (addressed_pipe && descriptors) {
        for (const auto& config : descriptors->configurations) {
          if (!config.descriptor || config.descriptor->value != function->configuration) continue;
          // Only query interfaces that advertise this address in some alternate.
          std::bitset<256> checked;
          for (const auto& intf : config.descriptor->interfaces) {
            if (!function->IsClaimed(intf.number) || checked.test(intf.number) ||
                !HasPipe(intf, target)) continue;
            checked.set(intf.number);
            const auto handle = function->Handle(intf.number);
            if (!HasPipe(ActiveInterface(*config.descriptor, intf.number, handle), target)) continue;
            if (route.function) {
              throw NativeFailure("USB endpoint is ambiguous; supply winUsbInterface",
                                  "Connection::ResolveControl");
            }
            route = {function, handle, intf.number, 0};
          }
        }
      }
    }
    if (selected) route = {selected, selected->primary.get(), -1, 0};
    return route.function ? Status::ok : Status::preclaim;
  }

  static bool HasPipe(const Interface& intf, UCHAR address) {
    return std::any_of(intf.endpoints.begin(), intf.endpoints.end(),
                       [address](const auto& endpoint) { return endpoint.address == address; });
  }

  std::optional<Reply> Issue(int64_t request, Operation op, IoArguments& args,
                            Route route) {
    if (args.timeout < 0) return Reply{Status::argument};
    const bool control = op == Operation::control;
    const auto direction = control ? static_cast<UCHAR>(args.value) : route.pipe;
    const bool input = (direction & 0x80) != 0;
    if ((control && args.length > 4096) ||
        (!input && args.length && !args.buffer)) return Reply{Status::argument};
    auto buffer = std::move(args.buffer);
    if (!buffer) buffer.reset(new uint8_t[args.length ? args.length : 1]);
    File event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) {
      throw NativeFailure("Could not allocate a Windows USB completion event",
                          "CreateEventW/GetLastError", GetLastError());
    }

    std::lock_guard lock(io_mutex);
    if (!IsActive()) return Reply{Status::invalid};
    const auto position = active.emplace(active.end());
    auto& transfer = *position;
    transfer.connection = this;
    transfer.position = position;
    transfer.route = route;
    transfer.request = request;
    transfer.timeout = args.timeout;
    transfer.length = args.length;
    transfer.input = input;
    transfer.queued = op == Operation::queue;
    transfer.buffer = std::move(buffer);
    transfer.event = std::move(event);
    transfer.overlapped.hEvent = transfer.event.get();
    const auto wait = CreateThreadpoolWait(OnTransfer, &transfer, nullptr);
    if (!wait) {
      const auto error = GetLastError();
      active.erase(position);
      throw NativeFailure("Could not allocate a Windows USB completion wait",
                          "CreateThreadpoolWait/GetLastError", error);
    }
    transfer.wait.reset(wait);

    transfer.start = transfer.timeout ? ActiveTime() : 0;
    BOOL success;
    auto* bytes = transfer.buffer.get();
    if (control) {
      const WINUSB_SETUP_PACKET setup{
          static_cast<UCHAR>(args.value), static_cast<UCHAR>(args.value >> 8),
          static_cast<USHORT>(args.value >> 16), static_cast<USHORT>(args.value >> 32),
          static_cast<USHORT>(args.length)};
      success = WinUsb_ControlTransfer(route.handle, setup, bytes, args.length,
                                       &transfer.count, &transfer.overlapped);
    } else {
      success = input
          ? WinUsb_ReadPipe(route.handle, route.pipe, bytes, args.length,
                            &transfer.count, &transfer.overlapped)
          : WinUsb_WritePipe(route.handle, route.pipe, bytes, args.length,
                             &transfer.count, &transfer.overlapped);
    }
    const auto error = success ? ERROR_SUCCESS : GetLastError();
    if (!success && error != ERROR_IO_PENDING) {
      const char* source = control ? "WinUsb_ControlTransfer/GetLastError"
          : input ? "WinUsb_ReadPipe/GetLastError" : "WinUsb_WritePipe/GetLastError";
      auto reply = Win32Diagnostic(Number(transfer.queued ? 0 : -1), source, error);
      reply.transferred = ReportedCount(transfer);
      const auto failed_transfer_buffer = std::move(transfer.buffer);
      active.erase(position);
      if (input && reply.transferred > 0) {
        reply.data.assign(failed_transfer_buffer.get(),
                          failed_transfer_buffer.get() + reply.transferred);
      }
      return reply;
    }
    if (transfer.queued) Send(request, Status::ok, 1);
    if (success) {
      Finish(position, std::nullopt);
    } else {
      ArmTransfer(transfer);
    }
    return std::nullopt;
  }

  static void ArmTransfer(Transfer& transfer) {
    if (!transfer.timeout) {
      SetThreadpoolWait(transfer.wait.get(), transfer.event.get(), nullptr);
      return;
    }
    auto due = RelativeTime(Remaining(transfer.timeout, transfer.start, ActiveTime()));
    SetThreadpoolWait(transfer.wait.get(), transfer.event.get(), &due);
  }

  static void CALLBACK OnTransfer(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT,
                                  TP_WAIT_RESULT reason) noexcept {
    auto& transfer = *static_cast<Transfer*>(context);
    auto& connection = *transfer.connection;
    std::lock_guard lock(connection.io_mutex);
    // WinUSB documents the primary handle for reaping any I/O on its file.
    DWORD count = kUnknownCount;
    const bool success = WinUsb_GetOverlappedResult(
        transfer.route.function->primary.get(), &transfer.overlapped, &count, FALSE) != FALSE;
    const auto error = success ? ERROR_SUCCESS : GetLastError();
    if (!success && error == ERROR_IO_INCOMPLETE) {
      if (reason == WAIT_TIMEOUT && transfer.timeout &&
          !Remaining(transfer.timeout, transfer.start, ActiveTime())) {
        CancelTransfer(transfer);
        transfer.timeout = 0;
      }
      ArmTransfer(transfer);
      return;
    }
    transfer.count = count;
    connection.Finish(transfer.position, success ? std::nullopt : std::optional<DWORD>(error));
  }

  // A failure can leave the WinUSB output untouched. Zero is a reported count.
  static int64_t ReportedCount(const Transfer& transfer) {
    if (transfer.count == kUnknownCount || transfer.count > transfer.length) return -1;
    return transfer.count;
  }

  void Finish(Transfers::iterator position, std::optional<DWORD> error) {
    auto& transfer = *position;
    if (!error) {
      if (transfer.count == kUnknownCount && transfer.length < kUnknownCount) {
        transfer.count = 0;
      }
      if (transfer.count <= transfer.length) transfer.result = transfer.count;
    }
    transfer.error = error;
    SetThreadpoolWait(transfer.wait.get(), nullptr, nullptr);
    // The one-shot callback has consumed its registration. A previous timeout
    // callback may be returning, but has released io_mutex and uses no context.
    transfer.wait.reset();
    transfer.event.reset();
    transfer.route = {};
    const auto count = error ? ReportedCount(transfer) : transfer.result;
    if (!transfer.input || count <= 0) transfer.buffer.reset();
    if (!transfer.queued) {
      SendTransfer(transfer.request, transfer);
      active.erase(position);
    } else if (IsActive()) {
      completed.splice(completed.end(), active, position);
      if (!waiters.empty()) DispatchWaiters();
    } else {
      active.erase(position);
    }
    io_drained.notify_all();
  }

  static bool CancelTransfer(Transfer& transfer) {
    return CancelIoEx(transfer.route.function->file.get(), &transfer.overlapped) != FALSE;
  }

  Reply Cancel(uint64_t token) {
    std::lock_guard lock(io_mutex);
    for (auto& transfer : active) {
      if (transfer.queued && static_cast<uint64_t>(transfer.request) == token) {
        return Win32Boolean(CancelTransfer(transfer), "CancelIoEx/GetLastError");
      }
    }
    return Number(false);
  }

  std::optional<Reply> Wait(int64_t request, int64_t timeout) {
    std::lock_guard lock(io_mutex);
    if (!IsActive()) return Reply{Status::invalid};
    if (timeout < -1) return Reply{Status::argument};
    if (!completed.empty()) {
      Deliver(request);
      return std::nullopt;
    }
    if (!timeout) return Reply{Status::timeout};
    if (timeout > 0 && !wait_timer) {
      const auto timer = CreateThreadpoolTimer(OnWaitDeadline, this, nullptr);
      if (!timer) {
        throw NativeFailure("Could not allocate a Windows USB request timer",
                            "CreateThreadpoolTimer/GetLastError", GetLastError());
      }
      wait_timer.reset(timer);
    }
    waiters.push_back({request, timeout, timeout > 0 ? ActiveTime() : 0});
    DispatchWaiters();
#ifdef USB_HOST_PROXY_FFI_TEST
    usb_fixture::RecordWaitRegistration();
#endif
    return std::nullopt;
  }

  static void CALLBACK OnWaitDeadline(PTP_CALLBACK_INSTANCE, void* context,
                                      PTP_TIMER) noexcept {
    auto& connection = *static_cast<Connection*>(context);
    std::lock_guard lock(connection.io_mutex);
    if (connection.IsActive()) connection.DispatchWaiters();
  }

  void DispatchWaiters() {
    const auto now = ActiveTime();
    std::optional<uint64_t> next;
    for (auto item = waiters.begin(); item != waiters.end();) {
      const auto remaining = item->timeout < 0
          ? std::nullopt
          : std::optional<uint64_t>(Remaining(item->timeout, item->start, now));
      if (remaining && !*remaining) {
        Send(item->request, Status::timeout);
      } else if (!completed.empty()) {
        Deliver(item->request);
      } else {
        if (remaining && (!next || *remaining < *next)) next = remaining;
        ++item;
        continue;
      }
      item = waiters.erase(item);
    }
    if (next) {
      auto due = RelativeTime(*next);
      SetThreadpoolTimer(wait_timer.get(), &due, 0, 0);
    } else if (wait_timer) {
      SetThreadpoolTimer(wait_timer.get(), nullptr, 0, 0);
    }
  }

  void Deliver(int64_t request) {
    SendTransfer(request, completed.front());
    completed.pop_front();
  }

  void SendTransfer(int64_t request, const Transfer& transfer) {
    const auto count = transfer.error ? ReportedCount(transfer) : transfer.result;
    const char* source = transfer.error ? "WinUsb_GetOverlappedResult/GetLastError"
        : transfer.result < 0 ? "WinUSB transfer/invalid byte count" : nullptr;
    Send(request, Status::ok, transfer.result, transfer.buffer.get(),
         transfer.buffer ? static_cast<size_t>(count) : 0,
         transfer.queued ? transfer.request : 0, source, transfer.error,
         transfer.error ? count : -1);
  }

  void Send(int64_t request, Status status, int64_t value = 0,
            const uint8_t* bytes = nullptr, size_t size = 0, int64_t token = 0,
            const char* source = nullptr, std::optional<DWORD> error = std::nullopt,
            int64_t transferred = -1) {
    std::lock_guard lock(owner.mutex_);
    if (owner.port_) {
      PostReply(owner.port_, request, status, value, bytes, size, token,
                source, error, transferred);
    }
  }

  Reply Release(std::unique_lock<std::mutex>& lock, uint8_t number, uint8_t value) {
    Function* function = nullptr;
    while (IsActive()) {
      const auto it = std::find_if(functions.begin(), functions.end(),
          [number, value](const auto& item) {
            return item->configuration == value && item->claimed.test(number);
          });
      if (it == functions.end()) return Number(false);
      if (!(*it)->releasing) {
        function = it->get();
        break;
      }
      released.wait(lock);
    }
    if (!function) return {Status::invalid};
    function->releasing = number;
    const bool last = function->Retiring();
    const auto matches = [function, number, last](const Transfer& transfer) {
      return transfer.route.function == function &&
             (last || transfer.route.number == number);
    };
    {
      std::unique_lock io(io_mutex);
      for (auto& transfer : active) {
        if (matches(transfer)) CancelTransfer(transfer);
      }
      lock.unlock();
      io_drained.wait(io, [&] { return std::none_of(active.begin(), active.end(), matches); });
    }
    lock.lock();
    function->Release(number);
    function->releasing.reset();
    if (last) {
      functions.erase(std::find_if(functions.begin(), functions.end(),
          [function](const auto& item) { return item.get() == function; }));
    }
    released.notify_all();
    return Number(true);
  }

  Reply Claim(uint8_t number, uint8_t configuration) {
    const auto active_configuration = ReadActiveConfiguration(device->path);
    if (!device->valid || closing) return {Status::invalid};
    if (!active_configuration) {
      constexpr std::string_view message = "Could not read the active USB configuration";
      return {Status::ok, 0, {message.begin(), message.end()},
              "ReadActiveConfiguration/null result"};
    }
    if (!*active_configuration || *active_configuration != configuration) {
      const auto message = !*active_configuration ? "USB device has no active configuration"
          : "USB configuration " + std::to_string(configuration) +
                " is inactive. Active configuration is " + std::to_string(*active_configuration);
      return {Status::ok, 0, {message.begin(), message.end()},
              "Connection::Claim/inactive configuration/false result"};
    }
    // A failed probe can concern a function that does not own this interface.
    auto failure = Number(false);
    for (auto& function : functions) {
      if (!device->valid || closing) return {Status::invalid};
      if (function->configuration != configuration) continue;
      if (function->Retiring() || function->releasing == number) continue;
      if (function->Acquire(number, failure)) {
        if (!device->valid || closing) return {Status::invalid};
        function->claimed.set(number);
        return Number(true);
      }
    }
    auto candidates = FindWinUsbFunctions(device->path);
    // The conventional MI hardware ID is a priority hint. Custom collections
    // may assign any interface to a function; only WinUSB resolves ownership.
    std::stable_partition(candidates.begin(), candidates.end(),
        [number](const auto& candidate) { return candidate.first_interface == number; });
    // Even a candidate that misses can hold an exclusive file while probing.
    // Keep those temporary opens invisible to other claims on this attachment.
    std::lock_guard probe(device->function_probe);
    if (!device->valid || closing) return {Status::invalid};
    for (const auto& candidate : candidates) {
      if (!device->valid || closing) return {Status::invalid};
      const auto opened = std::find_if(functions.begin(), functions.end(),
          [&candidate](const auto& function) {
            return EqualsPath(function->instance_id, candidate.instance_id);
          });
      if (opened != functions.end()) continue;
      auto function = OpenFunction(candidate, configuration, failure);
      const bool found = function && function->Acquire(number, failure);
      if (!device->valid || closing) return {Status::invalid};
      if (!found) continue;
      function->claimed.set(number);
      functions.push_back(std::make_unique<Function>(std::move(*function)));
      return Number(true);
    }
    return failure;
  }

  UsbSession& owner;
  const int64_t id;
  std::atomic<bool> closing{false};
  std::once_flag close_once;
  std::mutex mutex;
  std::condition_variable released;
  // Indirection keeps the file/WinUSB destruction order on vector erase.
  std::vector<std::unique_ptr<Function>> functions;
  // Completion and cancellation must progress during synchronous WinUSB calls.
  // When both locks are needed, acquire mutex before io_mutex.
  std::mutex io_mutex;
  bool draining = false;
  std::condition_variable io_drained;
  Transfers active;
  Transfers completed;
  std::list<Waiter> waiters;
  std::unique_ptr<TP_TIMER, CloseTimer> wait_timer;
};

struct UsbSession::AsyncCall {
  std::shared_ptr<UsbSession> session;
  int64_t request;
  Operation op;
  int64_t subject;
  int64_t related;
  int32_t a, b;
  std::optional<IoArguments> io;
};

UsbSession::UsbSession(std::shared_ptr<UsbSession> previous)
    : previous_(std::move(previous)) {
  const auto create_work = [this](PTP_WORK_CALLBACK callback) {
    const auto work = CreateThreadpoolWork(callback, this, nullptr);
    if (!work) {
      const auto code = GetLastError();
      constexpr auto message = "Could not allocate Windows USB thread pool work";
      if (!code) throw std::runtime_error(message);
      throw std::system_error(static_cast<int>(code), std::system_category(), message);
    }
    return work;
  };
  notification_work_.reset(create_work(RunNotifications));
  stop_work_.reset(create_work(RunStop));
}

UsbSession::~UsbSession() { Stop(); }

Status UsbSession::Bind(int64_t request, int64_t port, DWORD* win32_error) {
  std::lock_guard lock(mutex_);
  if (stopped_ || port_ || !port) return Status::invalid;
  const auto status = QueueLocked(request, Operation::bind, 0, 0, 0, 0, win32_error);
  if (status == Status::ok) port_ = port;
  return status;
}

Status UsbSession::Submit(int64_t request, Operation op, int64_t subject,
                          int64_t related, int32_t a, int32_t b, DWORD* win32_error) {
  switch (op) {
    case Operation::list:
    case Operation::claim:
    case Operation::release:
    case Operation::set_alternate:
    case Operation::get_alternate:
    case Operation::close:
    case Operation::serial:
    case Operation::raw:
    case Operation::device_serial:
      break;
    default:
      return Status::native_error;
  }

  std::lock_guard lock(mutex_);
  if (stopped_ || !bound_) return Status::invalid;
  const auto status = QueueLocked(request, op, subject, related, a, b, win32_error);
  if (status == Status::ok && op == Operation::close) {
    const auto entry = connections_.find(subject);
    if (entry != connections_.end()) entry->second->MarkClosing();
  }
  return status;
}

Status UsbSession::SubmitIo(int64_t request, Operation op, int64_t connection,
                            IoArguments arguments, DWORD* win32_error) {
  if (op < Operation::transfer || op > Operation::set_power_policy) {
    return Status::native_error;
  }
  std::lock_guard lock(mutex_);
  if (stopped_ || !bound_) return Status::invalid;
  return QueueLocked(request, op, connection, 0, 0, 0, win32_error, std::move(arguments));
}

Status UsbSession::QueueLocked(int64_t request, Operation op, int64_t subject,
                               int64_t related, int32_t a, int32_t b,
                               DWORD* win32_error,
                               std::optional<IoArguments> io) {
  auto* call = new AsyncCall{shared_from_this(), request, op, subject, related,
                            a, b, std::move(io)};
  if (!TrySubmitThreadpoolCallback(RunCall, call, nullptr)) {
    if (win32_error) *win32_error = GetLastError();
    delete call;
    return Status::native_error;
  }
  return Status::ok;
}

void CALLBACK UsbSession::RunCall(PTP_CALLBACK_INSTANCE instance,
                                  void* context) noexcept {
  CallbackMayRunLong(instance);
  const std::unique_ptr<AsyncCall> call(static_cast<AsyncCall*>(context));
  auto& session = *call->session;
  Reply reply;
  try {
    if (call->op == Operation::list) {
      session.RefreshDevices();
      // Take the final snapshot and post it in the same order as device events.
      std::lock_guard lock(session.mutex_);
      if (!session.stopped_) {
        PostReply(session.port_, call->request, session.ListLocked());
      }
      return;
    }
    if (call->io) {
      const auto connection = session.FindConnection(call->subject);
      if (!connection) {
        reply = call->op == Operation::cancel ? Number(false) : Reply{Status::invalid};
      } else {
        auto result = connection->CallIo(call->request, call->op, *call->io);
        if (!result) return;  // The I/O path owns the reply.
        reply = std::move(*result);
      }
    } else {
      reply = call->op == Operation::bind
          ? session.Start()
          : session.Call(call->op, call->subject, call->related,
                         call->a, call->b, 0, 0);
    }
  } catch (const std::exception& error) {
    reply = ExceptionReply(error, "UsbSession::RunCall");
  } catch (...) {
    reply = {Status::internal_error, 0, {}, "UsbSession::RunCall"};
  }
  const bool posted = session.Complete(*call, reply);
  if (call->op == Operation::bind && (!posted || reply.status != Status::ok)) {
    session.Stop();
  }
}

bool UsbSession::Complete(const AsyncCall& call, const Reply& reply) {
  std::lock_guard lock(mutex_);
  if (stopped_) return false;
  const bool posted = PostReply(port_, call.request, reply);
  if (posted && call.op == Operation::bind && reply.status == Status::ok) {
    bound_ = true;
    ScheduleNotificationsLocked();
  }
  return posted;
}

Reply UsbSession::Start() {
  std::lock_guard startup(startup_mutex_);
  {
    std::lock_guard lock(mutex_);
    if (stopped_) return {Status::invalid};
  }
  // A hot-restarted isolate must not encounter exclusive handles from its
  // predecessor. Wait on a worker before registering the new session.
  if (auto previous = std::move(previous_)) {
    previous->Stop();
    std::lock_guard lock(mutex_);
    if (stopped_) return {Status::invalid};
  }

  CM_NOTIFY_FILTER filter{};
  filter.cbSize = sizeof(filter);
  filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
  filter.u.DeviceInterface.ClassGuid = kUsbDevice;
  if (const auto code = CM_Register_Notification(&filter, this, Notification,
                                                 &device_notification_);
      code != CR_SUCCESS) {
    throw NativeFailure("Could not register Windows USB device notifications",
                        "CM_Register_Notification/CONFIGRET", code);
  }
  filter.u.DeviceInterface.ClassGuid = kUsbHub;
  if (const auto code = CM_Register_Notification(&filter, this, Notification,
                                                 &hub_notification_);
      code != CR_SUCCESS) {
    throw NativeFailure("Could not register Windows USB hub notifications",
                        "CM_Register_Notification/CONFIGRET", code);
  }

  std::lock_guard topology(topology_mutex_);
  for (auto& path : EnumerateDevicePaths()) Observe(std::move(path), false);
  return {};
}

void UsbSession::InvalidateLocked(bool notify) {
  if (stopped_) return;
  stopped_ = true;
  for (auto& [id, device] : devices_) device->valid = false;
  devices_.clear();
  edges_.clear();
  const auto port = std::exchange(port_, 0);
  if (notify && port) {
    auto kind = DartInt(static_cast<int64_t>(Message::ended));
    Dart_CObject* values[] = {&kind};
    Post(port, values);
  }
}

void UsbSession::End(bool notify) {
  std::lock_guard lock(mutex_);
  if (stopped_) return;
  InvalidateLocked(notify);
  retiring_ = shared_from_this();
  SubmitThreadpoolWork(stop_work_.get());
}

void CALLBACK UsbSession::RunStop(PTP_CALLBACK_INSTANCE instance, void* context,
                                  PTP_WORK) noexcept {
  CallbackMayRunLong(instance);
  auto& session = *static_cast<UsbSession*>(context);
  std::shared_ptr<UsbSession> owner;
  {
    std::lock_guard lock(session.mutex_);
    owner = std::move(session.retiring_);
  }
  owner->Stop();
}

void UsbSession::Stop() {
  {
    std::lock_guard lock(mutex_);
    InvalidateLocked(false);
  }
  std::lock_guard startup(startup_mutex_);
  if (auto previous = std::move(previous_)) previous->Stop();
  BeginClosingConnections(nullptr);
  if (device_notification_) {
    CM_Unregister_Notification(std::exchange(device_notification_, nullptr));
  }
  if (hub_notification_) {
    CM_Unregister_Notification(std::exchange(hub_notification_, nullptr));
  }
  FinishClosingConnections(nullptr);
  if (notification_work_) {
    WaitForThreadpoolWorkCallbacks(notification_work_.get(), TRUE);
    notification_work_.reset();
  }
}

DWORD CALLBACK UsbSession::Notification(HCMNOTIFICATION, void* context,
    CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA data, DWORD size) noexcept {
  if (action != CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL &&
      action != CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) return ERROR_SUCCESS;
  constexpr size_t offset = offsetof(CM_NOTIFY_EVENT_DATA,
                                     u.DeviceInterface.SymbolicLink);
  if (size <= offset) return ERROR_SUCCESS;
  const auto* link = data->u.DeviceInterface.SymbolicLink;
  const auto capacity = (size - offset) / sizeof(wchar_t);
  const auto length = wcsnlen_s(link, capacity);
  if (length == capacity || length == 0) return ERROR_SUCCESS;
  auto& session = *static_cast<UsbSession*>(context);
  try {
    const std::wstring_view path(link, length);
    const bool removal = action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL;
    {
      std::lock_guard lock(session.mutex_);
      if (session.stopped_) return ERROR_SUCCESS;
      session.edges_.push_back({std::wstring(path), removal});
      if (removal) {
        for (const auto& [id, device] : session.devices_) {
          if (EqualsPath(device->path, path)) device->valid = false;
        }
      }
      session.ScheduleNotificationsLocked();
    }
  } catch (...) {
    // The Windows callback must not unwind into Configuration Manager.
  }
  return ERROR_SUCCESS;
}

void UsbSession::ScheduleNotificationsLocked() {
  if (bound_ && !notification_scheduled_ && !edges_.empty()) {
    notification_scheduled_ = true;
    SubmitThreadpoolWork(notification_work_.get());
  }
}

void CALLBACK UsbSession::RunNotifications(PTP_CALLBACK_INSTANCE instance,
                                           void* context, PTP_WORK) noexcept {
  CallbackMayRunLong(instance);
  static_cast<UsbSession*>(context)->DrainNotifications();
}

void UsbSession::DrainNotifications() {
  for (;;) {
    // Serialize enumeration against delivered edges so a snapshot cannot
    // re-add a path while the drain is retiring its previous attachment.
    std::lock_guard topology(topology_mutex_);
    Edge edge;
    {
      std::lock_guard lock(mutex_);
      if (stopped_ || edges_.empty()) {
        notification_scheduled_ = false;
        return;
      }
      edge = std::move(edges_.front());
      edges_.pop_front();
    }
    try {
      if (edge.removal) {
        Retire(edge.path);
      } else {
        // Only the physical device paths are exposed. In particular, a hub
        // interface notification can describe a root hub or an external hub.
        for (auto& path : EnumerateDevicePaths()) {
          if (!EqualsPath(path, edge.path)) continue;
          Observe(std::move(path), true);
          break;
        }
      }
    } catch (...) {
      // A failed snapshot must not prevent processing later removal edges.
    }
  }
}

bool UsbSession::PendingRemovalLocked(const std::wstring& path) const {
  return std::any_of(edges_.begin(), edges_.end(), [&path](const Edge& edge) {
    return edge.removal && EqualsPath(edge.path, path);
  });
}

void UsbSession::Observe(std::wstring path, bool notify) {
  std::shared_ptr<DeviceState> device;
  bool discovered = false;
  {
    std::lock_guard lock(mutex_);
    if (stopped_) return;
    for (const auto& [id, current] : devices_) {
      if (!EqualsPath(current->path, path)) continue;
      if (!current->valid) return;
      device = current;
      break;
    }
    if (!device) {
      if (PendingRemovalLocked(path)) return;
      device = std::make_shared<DeviceState>(next_id_++, std::move(path));
      discovered = true;
    }
  }
  // Native discovery may block. Getters use the immutable snapshot without
  // taking the load lock, and removals can invalidate it while a read runs.
  device->LoadDescriptors();
  if (!device->valid) return;
  const bool supported = !FindWinUsbFunctions(device->path, false).empty();
  std::lock_guard lock(mutex_);
  if (stopped_ || !device->valid) return;
  if (discovered) {
    if (PendingRemovalLocked(device->path)) return;
    devices_.emplace(device->id, device);
  }
  device->winusb_supported = supported;
  if (notify && !device->attached_reported) {
    device->attached_reported = true;
    Emit(static_cast<int>(Message::attached), *device);
  }
}

void UsbSession::Retire(const std::wstring& path) {
  std::shared_ptr<DeviceState> device;
  {
    std::lock_guard lock(mutex_);
    const auto entry = std::find_if(devices_.begin(), devices_.end(),
        [&path](const auto& item) { return EqualsPath(item.second->path, path); });
    if (entry == devices_.end()) return;
    device = std::move(entry->second);
    device->valid = false;
    devices_.erase(entry);
  }
  BeginClosingConnections(device.get());
  FinishClosingConnections(device.get());
}

void UsbSession::Emit(int kind, const DeviceState& device) {
  if (!port_) return;
  auto event_kind = DartInt(kind);
  auto id = DartInt(device.id);
  Dart_CObject name{};
  name.type = Dart_CObject_kString;
  name.value.as_string = const_cast<char*>(device.name.c_str());
  Dart_CObject* values[] = {&event_kind, &id, &name};
  Post(port_, values);
}

void UsbSession::BeginClosingConnections(const DeviceState* device) {
  // Stop admission and request cancellation on every affected connection
  // before waiting for the first driver to complete its I/O.
  int64_t cursor = 0;
  for (;;) {
    int64_t next = 0;
    std::shared_ptr<Connection> connection;
    {
      std::lock_guard lock(mutex_);
      for (const auto& [id, candidate] : connections_) {
        if (id <= cursor || (next && id >= next) ||
            (device && candidate->device.get() != device)) continue;
        next = id;
        connection = candidate;
      }
    }
    if (!connection) return;
    connection->BeginClose();
    cursor = next;
  }
}

void UsbSession::FinishClosingConnections(const DeviceState* device) {
  for (;;) {
    int64_t id;
    std::shared_ptr<Connection> connection;
    {
      std::lock_guard lock(mutex_);
      const auto entry = device
          ? std::find_if(connections_.begin(), connections_.end(),
                [device](const auto& item) { return item.second->device.get() == device; })
          : connections_.begin();
      if (entry == connections_.end()) {
        // Publish detach under the same lock as the final registry check.
        if (device) Emit(static_cast<int>(Message::detached), *device);
        return;
      }
      id = entry->first;
      connection = entry->second;
    }
    Close(id, connection);
  }
}

void UsbSession::Close(int64_t id, const std::shared_ptr<Connection>& connection) {
  connection->Close();
  std::lock_guard lock(mutex_);
  connections_.erase(id);
}

Reply UsbSession::Open(int64_t id) {
  std::lock_guard lock(mutex_);
  const auto entry = devices_.find(id);
  if (stopped_ || entry == devices_.end() || !entry->second->valid) {
    return {Status::invalid};
  }
  const auto connection_id = next_id_++;
  connections_.emplace(connection_id,
      std::make_shared<Connection>(*this, connection_id, entry->second));
  return Number(connection_id);
}

std::shared_ptr<UsbSession::Connection> UsbSession::FindConnection(int64_t id) {
  std::lock_guard lock(mutex_);
  const auto entry = connections_.find(id);
  return stopped_ || entry == connections_.end() ? nullptr : entry->second;
}

void UsbSession::RefreshDevices() {
  const std::lock_guard topology(topology_mutex_);
  {
    std::lock_guard lock(mutex_);
    if (stopped_) return;
  }
  auto paths = EnumerateDevicePaths();
  std::vector<std::shared_ptr<DeviceState>> missing;
  {
    std::lock_guard lock(mutex_);
    if (stopped_) return;
    missing.reserve(devices_.size());
    for (const auto& [id, device] : devices_) {
      const auto current = std::find_if(paths.begin(), paths.end(),
          [&device](const auto& path) { return EqualsPath(device->path, path); });
      if (current == paths.end()) {
        device->valid = false;
        missing.push_back(device);
      }
    }
  }
  for (const auto& device : missing) Retire(device->path);
  for (auto& path : paths) Observe(std::move(path), false);
}

Reply UsbSession::List() {
  RefreshDevices();
  std::lock_guard lock(mutex_);
  if (stopped_) return {Status::invalid};
  return ListLocked();
}

Reply UsbSession::ListLocked() const {
  Reply reply;
  for (const auto& [id, device] : devices_) {
    if (!device->valid) continue;
    AppendLittleEndian(reply.data, id, 8);
    AppendLittleEndian(reply.data, device->name.size(), 4);
    reply.data.insert(reply.data.end(), device->name.begin(), device->name.end());
  }
  return reply;
}

Reply UsbSession::Call(Operation op, int64_t subject, int64_t related,
                       int32_t a, int32_t b, int32_t c, int32_t d) {
  if (op == Operation::list) return List();
  if (op == Operation::open) return Open(subject);
  if (op == Operation::connection_active) {
    const auto connection = FindConnection(subject);
    return Number(connection && connection->IsActive());
  }
  if (op == Operation::claim || op == Operation::release ||
      op == Operation::set_alternate || op == Operation::get_alternate ||
      op == Operation::close || op == Operation::serial || op == Operation::raw) {
    const auto connection = FindConnection(subject);
    if (!connection) {
      return op == Operation::close ? Reply{} : Reply{Status::invalid};
    }
    if (op == Operation::close) {
      Close(subject, connection);
      return {};
    }
    return connection->Call(op, related, a, b);
  }
  std::shared_ptr<DeviceState> device;
  {
    std::lock_guard lock(mutex_);
    const auto entry = devices_.find(subject);
    if (stopped_ || entry == devices_.end() || !entry->second->valid) {
      return {Status::invalid};
    }
    if (op == Operation::winusb_supported) return Number(entry->second->winusb_supported);
    device = entry->second;
  }
  if (op == Operation::device_int && a == 0) return Number(device->id);
  if (op == Operation::device_serial) device->LoadDescriptors();
  const auto descriptors = device->Descriptors();
  if (!device->valid) return {Status::invalid};
  if (!descriptors) {
    throw NativeFailure("USB device descriptor unavailable", "UsbSession::Call");
  }
  switch (op) {
    case Operation::device_serial:
      return Text(descriptors->serial);
    case Operation::device_int:
    case Operation::device_string:
    case Operation::configuration_int:
    case Operation::configuration_name:
    case Operation::interface_int:
    case Operation::interface_name:
    case Operation::endpoint_int:
    case Operation::interface_position:
      return ReadDescriptor(*descriptors, op, a, b, c, d);
    default:
      throw std::logic_error("Unknown USB Windows operation");
  }
}

}  // namespace usb_host_proxy
