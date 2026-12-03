#include "usb_fixture.h"

#include <cfgmgr32.h>
#include <winusb.h>
#include <initguid.h>
#include <usbiodef.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string_view>

#include "../usb_discovery.h"

namespace usb_fixture {

#ifdef USB_HOST_PROXY_FFI_TEST
std::vector<std::wstring> present{kDevicePath, kUnavailablePath};
#else
std::vector<std::wstring> present{kDevicePath};
#endif
std::mutex topology_mutex;
std::wstring function_path;
std::wstring second_function_path, other_function_path;
std::optional<uint8_t> active_configuration = uint8_t{1};
std::atomic<int> opened_functions{0}, frees{0}, bindings_checked{0};
int last_alternate = -1;
std::promise<void>* alternate_entered = nullptr;
std::shared_future<void> alternate_resume;
std::promise<void>* descriptor_entered = nullptr;
std::shared_future<void> descriptor_resume;
std::promise<void>* unavailable_entered = nullptr;
std::shared_future<void> unavailable_resume;
std::atomic<Snapshot> snapshot{Snapshot::regular};

struct Registration {
  CM_NOTIFY_FILTER filter;
  void* context;
  PCM_NOTIFY_CALLBACK callback;
};
std::vector<std::unique_ptr<Registration>> registrations;
std::condition_variable registration_changed;
bool reject_hub_registration = false;

void Check(bool condition, const char* message) {
  if (condition) return;
  std::cerr << message << '\n';
  std::exit(1);
}

void SetPresent(std::vector<std::wstring> paths) {
  std::lock_guard lock(topology_mutex);
  present = std::move(paths);
}

void AwaitNotificationCleanup() {
  std::unique_lock lock(topology_mutex);
  Check(registration_changed.wait_for(lock, std::chrono::seconds(5), [] {
    return registrations.empty();
  }), "The first notification registration survived a failed bind");
}

void CheckNoRegistrations() {
  std::lock_guard lock(topology_mutex);
  Check(registrations.empty(), "A notification registration survived session cleanup");
}

void Notify(const std::wstring& path, bool removal) {
  Registration registration;
  HCMNOTIFICATION token;
  {
    std::lock_guard lock(topology_mutex);
    const auto found = std::find_if(registrations.begin(), registrations.end(), [](const auto& item) {
      return IsEqualGUID(item->filter.u.DeviceInterface.ClassGuid, GUID_DEVINTERFACE_USB_DEVICE);
    });
    Check(registrations.size() == 2 && found != registrations.end(),
          "Device and hub notifications are not both registered");
    registration = **found;
    token = reinterpret_cast<HCMNOTIFICATION>(found->get());
  }
  struct {
    CM_NOTIFY_EVENT_DATA data;
    wchar_t path_storage[MAX_PATH];
  } buffer{};
  buffer.data.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
  buffer.data.u.DeviceInterface.ClassGuid = GUID_DEVINTERFACE_USB_DEVICE;
  constexpr auto offset = offsetof(CM_NOTIFY_EVENT_DATA, u.DeviceInterface.SymbolicLink);
  const auto size = offset + (path.size() + 1) * sizeof(wchar_t);
  Check(size <= sizeof(buffer), "Fixture notification path is too long");
  std::memcpy(reinterpret_cast<char*>(&buffer) + offset, path.c_str(), size - offset);
  registration.callback(token, registration.context,
      removal ? CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL
              : CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL,
      &buffer.data, static_cast<DWORD>(size));
}

FixturePipe::FixturePipe(std::wstring& path, const wchar_t* name, DWORD primary) {
  path = LR"(\\.\pipe\usb_host_proxy_)" + std::to_wstring(GetCurrentProcessId()) + name;
  server_ = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, primary, 4096, 4096, 0, nullptr);
  Check(server_ != INVALID_HANDLE_VALUE, "Could not create the fixture pipe");
}

FixturePipe::~FixturePipe() { CloseHandle(server_); }

void FixturePipe::Connect() const {
  Check(ConnectNamedPipe(server_, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED,
        "Could not connect the fixture pipe");
}

void FixturePipe::Write(uint8_t byte) const {
  DWORD written = 0;
  Check(WriteFile(server_, &byte, 1, &written, nullptr) && written == 1,
        "Could not complete the fixture read");
}

#ifdef USB_HOST_PROXY_FFI_TEST
std::unique_ptr<FixturePipe> ffi_pipe;
std::atomic<int> ffi_out_transfers{0};
std::atomic<int> ffi_wait_registrations{0};

void RecordWaitRegistration() noexcept { ++ffi_wait_registrations; }

struct TestFile {
  wchar_t path[MAX_PATH]{};
  TestFile() {
    wchar_t folder[MAX_PATH];
    const auto length = GetTempPathW(MAX_PATH, folder);
    Check(length && length < MAX_PATH && GetTempFileNameW(folder, L"usb", 0, path),
          "Unable to create the FFI fixture file");
  }
  ~TestFile() { DeleteFileW(path); }
};
#endif

struct FakeHandle {
  HANDLE file;
  int number;
  FakeHandle* primary = nullptr;
  bool associated_open = false;
  UCHAR alternate = 0;
  UCHAR auto_suspend = 1;
  ULONG suspend_delay = 5000;
  UCHAR auto_clear_stall = 0;
};

std::atomic<int> alternate_reads{0};
#ifdef USB_HOST_PROXY_FFI_TEST
std::atomic<DWORD> alternate_error{kAlternateFailure};
#else
std::atomic<DWORD> alternate_error{ERROR_SUCCESS};
#endif
std::atomic<ReadMode> read_mode{ReadMode::inline_result};
struct PendingRead {
  LPOVERLAPPED overlapped;
  FakeHandle* handle;
  UCHAR pipe;
  bool fail_on_completion;
};
std::mutex read_mutex;
std::condition_variable reads_changed;
std::vector<PendingRead> reads;
std::atomic<UCHAR> last_pipe{0};
std::atomic<int> last_control_handle{-1};
std::atomic<ULONG> ep0_timeout{5000};
std::vector<uint8_t> last_write;

struct PipeCall {
  PipeOperation operation;
  int interface_number;
  UCHAR address;
};
std::mutex pipe_calls_mutex;
std::vector<PipeCall> pipe_calls;

void RecordPipeCall(PipeCall call) {
  std::lock_guard lock(pipe_calls_mutex);
  pipe_calls.push_back(call);
}

bool TakePipeCall(PipeOperation operation, int interface_number, UCHAR address) {
  std::lock_guard lock(pipe_calls_mutex);
  const bool matches = pipe_calls.size() == 1 && pipe_calls.front().operation == operation &&
      pipe_calls.front().interface_number == interface_number && pipe_calls.front().address == address;
  pipe_calls.clear();
  return matches;
}

void AwaitReads(UCHAR pipe, std::ptrdiff_t count) {
  std::unique_lock lock(read_mutex);
  Check(reads_changed.wait_for(lock, std::chrono::seconds(5), [&] {
          return std::count_if(reads.begin(), reads.end(),
                               [pipe](const auto& item) { return item.pipe == pipe; }) >= count;
        }), "Read did not reach the native pipe");
}

}  // namespace usb_fixture

using namespace usb_fixture;

namespace usb_host_proxy {

bool EqualsPath(std::wstring_view left, std::wstring_view right) {
  return left == right;
}

std::string DeviceName(std::wstring_view path) {
  std::string name;
  for (const auto character : path) name.push_back(static_cast<char>(character));
  return name;
}

std::vector<std::wstring> EnumerateDevicePaths() {
  std::lock_guard lock(topology_mutex);
  return present;
}

std::optional<Device> ReadDevice(const std::wstring& path, const Device*) {
  if (path == kUnavailablePath) {
    if (unavailable_entered) {
      unavailable_entered->set_value();
      unavailable_resume.wait();
    }
    return std::nullopt;
  }
  Device device{};
  device.speed = UsbHighSpeed;
  Configuration active{};
  active.value = 1;
  if (path == kOtherDevicePath) {
    active.interfaces = {{5, 0}};
    active.interfaces[0].endpoints = {{0x81, USB_ENDPOINT_TYPE_BULK, 64, 0}};
    device.configurations = {{active}};
    return device;
  }
  if (const auto mode = snapshot.load(); mode != Snapshot::regular) {
    device.vendor_id = 0x1234;
    device.raw_device_descriptor = {18, 1, 0, 2, 0, 0, 0, 64, 0x34, 0x12,
                                    0, 0, 0, 1, 0, 0, 0, 2};
    active.interfaces = {{3, 0}};
    device.configurations = {{active, std::vector<uint8_t>{
        9, 2, 18, 0, 1, 1, 0, 0x80, 0, 9, 4, 3, 0, 0, 0xff, 0, 0, 0}}, {}};
    device.retry_descriptor_reads = mode == Snapshot::partial;
    if (!device.retry_descriptor_reads) {
      Configuration recovered{};
      recovered.value = 2;
      recovered.interfaces = {{42, 0}};
      device.configurations[1] = {recovered, std::vector<uint8_t>{
          9, 2, 18, 0, 1, 2, 0, 0x80, 0, 9, 4, 42, 0, 0, 0xff, 0, 0, 0}};
    }
    return device;
  }
  active.interfaces = {{3, 0}, {17, 0}, {17, 7}};
  active.interfaces[0].endpoints = {
      {0x81, USB_ENDPOINT_TYPE_INTERRUPT, 64, 1},
      {0x01, USB_ENDPOINT_TYPE_BULK, 64, 0}};
#ifdef USB_HOST_PROXY_FFI_TEST
  active.interfaces[0].endpoints.push_back({0x84, USB_ENDPOINT_TYPE_BULK, 64, 0});
#endif
  active.interfaces[1].endpoints = {{0x82, USB_ENDPOINT_TYPE_BULK, 64, 0}};
  active.interfaces[2].endpoints = active.interfaces[1].endpoints;
  if (!second_function_path.empty()) {
    active.interfaces.push_back({42, 0});
    active.interfaces.back().endpoints = {{0x83, USB_ENDPOINT_TYPE_BULK, 64, 0}};
  }
  Configuration inactive{};
  inactive.value = 2;
  inactive.interfaces = {{3, 0}};
  device.configurations = {{active}, {inactive}};
  return device;
}

std::optional<uint8_t> ReadActiveConfiguration(const std::wstring&) {
  return active_configuration;
}

std::vector<WinUsbFunction> FindWinUsbFunctions(const std::wstring& device, bool paths) {
  ++bindings_checked;
  if (device == kUnavailablePath) return {};
  const auto candidate = [paths](const wchar_t* id, const std::wstring& path, uint8_t number) {
    return WinUsbFunction{id, paths ? std::vector<std::wstring>{path}
                                    : std::vector<std::wstring>{}, number};
  };
  if (device == kOtherDevicePath) return {candidate(L"usb\\other", other_function_path, 5)};
#ifdef USB_HOST_PROXY_FFI_TEST
  if (!paths) return {candidate(L"usb\\function", {}, 3)};
  std::lock_guard lock(topology_mutex);
  if (ffi_pipe) return {candidate(L"usb\\function", function_path, 3)};
  static const TestFile file;
  return {candidate(L"usb\\function", file.path, 3)};
#else
  std::vector result{candidate(L"usb\\function", function_path, 3)};
  if (!second_function_path.empty()) {
    result.push_back(candidate(L"usb\\second", second_function_path, 42));
  }
  return result;
#endif
}

}  // namespace usb_host_proxy

BOOL __stdcall WinUsb_Initialize(HANDLE file, PWINUSB_INTERFACE_HANDLE handle) {
  ++opened_functions;
  // Multi-function test pipes identify their primary interface by the instance limit.
  DWORD instances = 0;
  const auto is_pipe = GetNamedPipeInfo(file, nullptr, nullptr, nullptr, &instances);
  const auto number = is_pipe && instances > 1 ? static_cast<int>(instances) : 3;
#ifdef USB_HOST_PROXY_FFI_TEST
  if (is_pipe) {
    std::lock_guard lock(topology_mutex);
    Check(ffi_pipe != nullptr, "WinUSB opened a pipe outside the FFI fixture");
    ffi_pipe->Connect();
  }
#endif
  *handle = new FakeHandle{file, number};
  return TRUE;
}

BOOL __stdcall WinUsb_GetAssociatedInterface(WINUSB_INTERFACE_HANDLE parent,
    UCHAR index, PWINUSB_INTERFACE_HANDLE handle) {
  auto* primary = static_cast<FakeHandle*>(parent);
  if (index != 0 || primary->number != 3) {
    SetLastError(ERROR_NO_MORE_ITEMS);
    return FALSE;
  }
  if (primary->associated_open) {
    SetLastError(ERROR_ALREADY_EXISTS);
    return FALSE;
  }
  primary->associated_open = true;
  *handle = new FakeHandle{primary->file, 17, primary};
  return TRUE;
}

BOOL __stdcall WinUsb_QueryInterfaceSettings(WINUSB_INTERFACE_HANDLE handle,
    UCHAR, PUSB_INTERFACE_DESCRIPTOR descriptor) {
  descriptor->bInterfaceNumber = static_cast<UCHAR>(static_cast<FakeHandle*>(handle)->number);
  return TRUE;
}

BOOL __stdcall WinUsb_SetCurrentAlternateSetting(WINUSB_INTERFACE_HANDLE handle,
                                                UCHAR alternate) {
  Check(static_cast<FakeHandle*>(handle)->number == 17, "Wrong interface handle");
  if (alternate_entered) {
    alternate_entered->set_value();
    alternate_resume.wait();
  }
  last_alternate = alternate;
  static_cast<FakeHandle*>(handle)->alternate = alternate;
  return TRUE;
}

BOOL __stdcall WinUsb_GetCurrentAlternateSetting(WINUSB_INTERFACE_HANDLE handle,
                                                 PUCHAR alternate) {
  ++alternate_reads;
  const auto error = alternate_error.load();
  if (error != ERROR_SUCCESS) {
    SetLastError(error);
    return FALSE;
  }
  *alternate = static_cast<FakeHandle*>(handle)->alternate;
  return TRUE;
}

BOOL __stdcall WinUsb_GetDescriptor(WINUSB_INTERFACE_HANDLE handle, UCHAR type, UCHAR index,
                                    USHORT language, PUCHAR buffer, ULONG length, PULONG size) {
  if (descriptor_entered) {
    descriptor_entered->set_value();
    descriptor_resume.wait();
  }
  if (type == 0xff && index == 0xfe && length == 4) {
    *size = 5;  // Simulate a driver reporting more bytes than fit in the buffer.
    return TRUE;
  }
  const uint8_t bytes[] = {type, index, static_cast<uint8_t>(language),
                           static_cast<uint8_t>(language >> 8),
                           static_cast<uint8_t>(static_cast<FakeHandle*>(handle)->number)};
  *size = 0;
  if (!length) return TRUE;
  if (length < sizeof(bytes)) {
    SetLastError(ERROR_INSUFFICIENT_BUFFER);
    return FALSE;
  }
  std::copy_n(bytes, sizeof(bytes), buffer);
  *size = sizeof(bytes);
  return TRUE;
}

BOOL __stdcall WinUsb_GetPowerPolicy(WINUSB_INTERFACE_HANDLE handle, ULONG type,
                                     PULONG size, PVOID value) {
  const auto* intf = static_cast<FakeHandle*>(handle);
  Check(!intf->primary, "Power policy read used an associated interface handle");
  if (type == AUTO_SUSPEND) {
    Check(*size == sizeof(UCHAR), "AUTO_SUSPEND should use a one-byte buffer");
    *static_cast<UCHAR*>(value) = intf->auto_suspend;
  } else if (type == SUSPEND_DELAY) {
    Check(*size == sizeof(ULONG), "SUSPEND_DELAY should use a ULONG buffer");
    *static_cast<ULONG*>(value) = intf->suspend_delay;
  } else {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  return TRUE;
}

BOOL __stdcall WinUsb_SetPowerPolicy(WINUSB_INTERFACE_HANDLE handle, ULONG type,
                                     ULONG size, PVOID value) {
  auto* intf = static_cast<FakeHandle*>(handle);
  Check(!intf->primary, "Power policy write used an associated interface handle");
  if (type == AUTO_SUSPEND && size == sizeof(UCHAR)) {
    intf->auto_suspend = *static_cast<const UCHAR*>(value);
  } else if (type == SUSPEND_DELAY && size == sizeof(ULONG)) {
    std::memcpy(&intf->suspend_delay, value, size);
  } else {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  return TRUE;
}

BOOL __stdcall WinUsb_ReadPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, PUCHAR buffer,
                               ULONG length, PULONG count, LPOVERLAPPED overlapped) {
  last_pipe = pipe;
  const auto mode = read_mode.load();
  if (mode == ReadMode::refused) {
    SetLastError(ERROR_GEN_FAILURE);
    return FALSE;
  }
  if (mode == ReadMode::pending || mode == ReadMode::failed_completion) {
    auto* intf = static_cast<FakeHandle*>(handle);
    {
      std::lock_guard lock(read_mutex);
      reads.push_back({overlapped, intf, pipe, mode == ReadMode::failed_completion});
      const auto done = ReadFile(intf->file, buffer, length, nullptr, overlapped);
      Check(!done && GetLastError() == ERROR_IO_PENDING,
            "The native read should have started pending");
      reads_changed.notify_all();
    }
    SetLastError(ERROR_IO_PENDING);
    return FALSE;
  }
  *count = length ? 1 : 0;
  if (*count) {
#ifdef USB_HOST_PROXY_FFI_TEST
    Check(pipe == 0x81 || pipe == 0x84, "Unexpected FFI input pipe address");
    buffer[0] = pipe == 0x84 ? 0x63 : 0x41;
#else
    buffer[0] = 0x41;
#endif
  }
  return TRUE;
}

BOOL __stdcall WinUsb_WritePipe(WINUSB_INTERFACE_HANDLE, UCHAR pipe, PUCHAR buffer,
                                ULONG length, PULONG count, LPOVERLAPPED) {
#ifdef USB_HOST_PROXY_FFI_TEST
  const uint8_t expected[] = {0xfe, 0x51, 0x42};
  Check(pipe == 0x01, "Unexpected FFI bulk OUT pipe address");
  Check(length == sizeof(expected) && std::equal(expected, expected + sizeof(expected), buffer),
        "Incorrect FFI bulk OUT slice");
  ++ffi_out_transfers;
  *count = 1;
#else
  last_pipe = pipe;
  last_write.assign(buffer, buffer + length);
  *count = length;
#endif
  return TRUE;
}

BOOL __stdcall WinUsb_ControlTransfer(WINUSB_INTERFACE_HANDLE handle,
    WINUSB_SETUP_PACKET setup, PUCHAR buffer, ULONG length, PULONG count, LPOVERLAPPED) {
  last_control_handle = static_cast<FakeHandle*>(handle)->number;
  Check(setup.Length == length, "Setup packet and buffer lengths differ");
#ifdef USB_HOST_PROXY_FFI_TEST
  // The integration cases send two device-recipient packets with distinct fields.
  const auto input = setup.Request == 0x36;
  Check(input || setup.Request == 0x59, "Unexpected FFI control bRequest");
  Check(setup.RequestType == (input ? 0xc0 : 0x40), "Incorrect FFI control bmRequestType");
  Check(setup.Value == (input ? 0xa127 : 0x72b3), "Incorrect FFI control wValue");
  Check(setup.Index == (input ? 0x5ec4 : 0xc96d), "Incorrect FFI control wIndex");
  Check(setup.Length == 3, "Incorrect FFI control wLength");
  if (input) {
    buffer[0] = 0x5a;
    buffer[1] = 0xb7;
    *count = 2;
  } else {
    const uint8_t expected[] = {0xa8, 0x3c, 0x91};
    Check(std::equal(expected, expected + sizeof(expected), buffer),
          "Incorrect FFI control OUT slice");
    ++ffi_out_transfers;
    *count = 1;
  }
#else
  *count = length ? 1 : 0;
  if (*count) buffer[0] = 0x5a;
#endif
  return TRUE;
}

BOOL __stdcall WinUsb_GetOverlappedResult(WINUSB_INTERFACE_HANDLE handle,
    LPOVERLAPPED overlapped, LPDWORD count, BOOL wait) {
  const auto* primary = static_cast<FakeHandle*>(handle);
  BOOL success;
  DWORD error;
  {
    std::lock_guard lock(read_mutex);
    const auto it = std::find_if(reads.begin(), reads.end(), [overlapped](const auto& item) {
      return item.overlapped == overlapped;
    });
    Check(it != reads.end() && !wait && !primary->primary &&
          primary->file == it->handle->file,
          "I/O was not reaped once through the primary handle without blocking");
    success = GetOverlappedResult(primary->file, overlapped, count, FALSE);
    error = success ? ERROR_SUCCESS : GetLastError();
    if (success && it->fail_on_completion) {
      success = FALSE;
      error = ERROR_SEM_TIMEOUT;
    }
    if (error != ERROR_IO_INCOMPLETE) {
      reads.erase(it);
      reads_changed.notify_all();
    }
  }
  Check(success || error == ERROR_OPERATION_ABORTED || error == ERROR_IO_INCOMPLETE ||
        error == ERROR_SEM_TIMEOUT, "Unexpected pending Win32 I/O error");
  SetLastError(error);
  return success;
}

BOOL __stdcall WinUsb_ResetPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe) {
  RecordPipeCall({PipeOperation::reset, static_cast<FakeHandle*>(handle)->number, pipe});
  return TRUE;
}

BOOL __stdcall WinUsb_AbortPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe) {
  RecordPipeCall({PipeOperation::abort, static_cast<FakeHandle*>(handle)->number, pipe});
  return TRUE;
}

BOOL __stdcall WinUsb_FlushPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe) {
  RecordPipeCall({PipeOperation::flush, static_cast<FakeHandle*>(handle)->number, pipe});
  return TRUE;
}

BOOL __stdcall WinUsb_GetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe,
    ULONG policy, PULONG length, PVOID value) {
  const auto* intf = static_cast<FakeHandle*>(handle);
  if (policy == AUTO_CLEAR_STALL) {
    Check(intf->number == 3 && pipe == 0x84 && *length >= sizeof(UCHAR),
          "Wrong native endpoint policy read arguments");
    *length = sizeof(UCHAR);
    *static_cast<UCHAR*>(value) = intf->auto_clear_stall;
    return TRUE;
  }
  if (policy != PIPE_TRANSFER_TIMEOUT) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  Check(intf->number == 3 && pipe == 0 &&
        policy == PIPE_TRANSFER_TIMEOUT && *length >= sizeof(ULONG),
        "Wrong native EP0 policy arguments");
  *length = sizeof(ULONG);
  *static_cast<ULONG*>(value) = ep0_timeout;
  return TRUE;
}

BOOL __stdcall WinUsb_SetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe,
    ULONG policy, ULONG length, PVOID value) {
  auto* intf = static_cast<FakeHandle*>(handle);
  if (policy == AUTO_CLEAR_STALL) {
    Check(intf->number == 3 && pipe == 0x84 && length == sizeof(UCHAR),
          "Wrong native endpoint policy write arguments");
    intf->auto_clear_stall = *static_cast<const UCHAR*>(value);
    return TRUE;
  }
  Check(intf->number == 3 && pipe == 0 &&
        policy == PIPE_TRANSFER_TIMEOUT && length == sizeof(ULONG),
        "Wrong native EP0 policy arguments");
  const auto* bytes = static_cast<uint8_t*>(value);
  ep0_timeout = bytes[0] | (ULONG{bytes[1]} << 8) |
                (ULONG{bytes[2]} << 16) | (ULONG{bytes[3]} << 24);
  return TRUE;
}

BOOL __stdcall WinUsb_Free(WINUSB_INTERFACE_HANDLE handle) {
  auto* item = static_cast<FakeHandle*>(handle);
  {
    std::lock_guard lock(read_mutex);
    Check(std::none_of(reads.begin(), reads.end(),
                       [item](const auto& read) { return read.handle == item; }),
          "WinUSB handle freed with pending I/O");
  }
  DWORD flags = 0;
  Check(GetHandleInformation(item->file, &flags), "File closed before WinUSB handle");
  Check(!item->associated_open, "Primary freed before associated handle");
  if (item->primary) item->primary->associated_open = false;
  ++frees;
  delete item;
  return TRUE;
}

CONFIGRET WINAPI CM_Register_Notification(PCM_NOTIFY_FILTER filter, PVOID context,
    PCM_NOTIFY_CALLBACK callback, PHCMNOTIFICATION token) {
  std::lock_guard lock(topology_mutex);
  Check(filter && filter->cbSize == sizeof(*filter) && filter->Flags == 0 &&
        filter->FilterType == CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE,
        "Incorrect Configuration Manager device interface filter");
  const auto& guid = filter->u.DeviceInterface.ClassGuid;
  const auto hub = IsEqualGUID(guid, GUID_DEVINTERFACE_USB_HUB);
  Check(hub || IsEqualGUID(guid, GUID_DEVINTERFACE_USB_DEVICE),
        "Unexpected Configuration Manager interface GUID");
  Check(std::none_of(registrations.begin(), registrations.end(), [&](const auto& item) {
    return item->context == context && IsEqualGUID(item->filter.u.DeviceInterface.ClassGuid, guid);
  }), "Configuration Manager interface GUID registered twice");
  if (hub) {
#ifdef USB_HOST_PROXY_FFI_TEST
    wchar_t enabled[5]{};
    const auto reject = GetEnvironmentVariableW(L"USB_HOST_PROXY_FFI_BIND_FAILURE", enabled, 5) == 4 &&
        std::wstring_view(enabled) == L"true";
#else
    const auto reject = reject_hub_registration;
#endif
    if (reject) {
      Check(std::any_of(registrations.begin(), registrations.end(), [&](const auto& item) {
        return item->context == context &&
            IsEqualGUID(item->filter.u.DeviceInterface.ClassGuid, GUID_DEVINTERFACE_USB_DEVICE);
      }), "The hub refusal must follow a successful device registration");
      return CR_ACCESS_DENIED;
    }
  }
  auto registration = std::make_unique<Registration>(Registration{*filter, context, callback});
  *token = reinterpret_cast<HCMNOTIFICATION>(registration.get());
  registrations.push_back(std::move(registration));
  return CR_SUCCESS;
}

CONFIGRET WINAPI CM_Unregister_Notification(HCMNOTIFICATION token) {
  std::lock_guard lock(topology_mutex);
  const auto it = std::find_if(registrations.begin(), registrations.end(), [token](const auto& item) {
    return reinterpret_cast<HCMNOTIFICATION>(item.get()) == token;
  });
  Check(it != registrations.end(), "Unregister used an unknown notification handle");
  registrations.erase(it);
  registration_changed.notify_all();
  return CR_SUCCESS;
}

#ifdef USB_HOST_PROXY_FFI_TEST
extern "C" __declspec(dllexport) int usb_host_proxy_test_out_transfers() {
  return ffi_out_transfers.load();
}

extern "C" __declspec(dllexport) int usb_host_proxy_test_wait_registrations() {
  return ffi_wait_registrations.load();
}

extern "C" __declspec(dllexport) bool usb_host_proxy_test_take_pipe_call(
    int operation, int interface_number, uint8_t address) {
  return TakePipeCall(static_cast<PipeOperation>(operation), interface_number, address);
}

extern "C" __declspec(dllexport) void usb_host_proxy_test_use_pipe(bool enabled) {
  if (!enabled) {
    // Dart sees session termination before native shutdown reaps pending reads.
    std::unique_lock lock(read_mutex);
    Check(reads_changed.wait_for(lock, std::chrono::seconds(5), [] { return reads.empty(); }),
          "Pending reads survived FFI fixture cleanup");
  }
  std::lock_guard lock(topology_mutex);
  if (enabled) {
    Check(!ffi_pipe, "The FFI fixture pipe is already open");
    ffi_pipe = std::make_unique<FixturePipe>(function_path, L"_ffi", 3);
  } else {
    ffi_pipe.reset();
    function_path.clear();
    read_mode = ReadMode::inline_result;
  }
}

extern "C" __declspec(dllexport) void usb_host_proxy_test_read_mode(int mode) {
  Check(mode >= 0 && mode <= static_cast<int>(ReadMode::failed_completion), "Unknown FFI read mode");
  read_mode = static_cast<ReadMode>(mode);
}

extern "C" __declspec(dllexport) void usb_host_proxy_test_complete_read(uint8_t byte) {
  std::lock_guard lock(topology_mutex);
  Check(ffi_pipe != nullptr, "No FFI fixture pipe for the pending read");
  ffi_pipe->Write(byte);
}

extern "C" __declspec(dllexport) void usb_host_proxy_test_device_present(bool connected) {
  SetPresent(connected ? std::vector<std::wstring>{kDevicePath, kUnavailablePath}
                       : std::vector<std::wstring>{kUnavailablePath});
  Notify(kDevicePath, !connected);
}
#endif

