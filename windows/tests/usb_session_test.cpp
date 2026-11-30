#include "../usb_session.h"

#include <winusb.h>

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <thread>

namespace {

using usb_host_proxy::Reply;
using usb_host_proxy::Operation;
using usb_host_proxy::Status;
using usb_host_proxy::UsbSession;

constexpr wchar_t kDevicePath[] = L"\\\\?\\usb#physical";
std::vector<std::wstring> present{kDevicePath};
std::wstring function_path;
uint8_t active_configuration = 1;
int opened_functions = 0;
int frees = 0;
int bindings_checked = 0;
int last_alternate = -1;
std::promise<void>* alternate_entered = nullptr;
std::shared_future<void> alternate_resume;

void Check(bool condition, const char* message) {
  if (condition) return;
  std::cerr << message << '\n';
  std::exit(1);
}

Reply Call(UsbSession& session, int op, int64_t subject = 0,
           int64_t related = 0, int32_t a = 0, int32_t b = 0) {
  return session.Call(static_cast<Operation>(op), subject, related, a, b, 0, 0);
}

int64_t Number(Reply reply) {
  Check(reply.status == Status::ok, "Expected successful native call");
  return reply.value;
}

int64_t DeviceId(UsbSession& session) {
  auto list = Call(session, 1);
  Check(list.status == Status::ok && list.data.size() == 12 + sizeof(kDevicePath) /
        sizeof(wchar_t) - 1, "Expected one discovered device");
  uint64_t id = 0;
  for (unsigned i = 0; i < 8; ++i) id |= uint64_t{list.data[i]} << (i * 8);
  return static_cast<int64_t>(id);
}

struct FakeHandle {
  HANDLE file;
  int number;
  FakeHandle* primary = nullptr;
  bool associated_open = false;
};

void GroupedClaimsAndLifetime() {
  UsbSession session;
  const auto device = DeviceId(session);
  Check(Number(Call(session, 16, device)) && bindings_checked == 1 &&
        opened_functions == 0, "Capability detection was not passive");
  Check(Number(Call(session, 2, device, 0, 9)) == UsbHighSpeed &&
        opened_functions == 0, "Speed query did not use the cached hub report");

  auto first_open = std::async(std::launch::async, [&] {
    return Number(Call(session, 9, device));
  });
  const auto second = Number(Call(session, 9, device));
  const auto first = first_open.get();
  Check(first != second && opened_functions == 0,
        "Logical opens did not remain independent and passive");
  Check(Call(session, 12, first, device, 0, 1).status == Status::preclaim,
        "Set alternate without a claim was accepted");
  Check(Call(session, 10, first, device + 10, 0, 0).status == Status::foreign,
        "An interface from another device was accepted");
  Check(!Number(Call(session, 10, first, device, 1, 0)),
        "An inactive configuration was claimable");
  active_configuration = 0;
  Check(!Number(Call(session, 10, first, device, 0, 1)),
        "An unconfigured device was claimable");
  active_configuration = 1;
  Check(Number(Call(session, 10, first, device, 0, 1)) && opened_functions == 1,
        "An associated interface with a non-ordinal number was not claimed");
  Check(!Number(Call(session, 10, second, device, 0, 0)),
        "A separate connection could open a claimed function");
  Check(Number(Call(session, 12, first, device, 0, 2)) && last_alternate == 7,
        "WinUSB did not receive the alternate setting value");
  Check(Number(Call(session, 10, first, device, 0, 0)) && opened_functions == 1,
        "Claims for one function did not share its native file");

  Check(Number(Call(session, 11, first, device, 0, 2)) && frees == 1,
        "Releasing an associated claim did not free its handle");
  Check(Call(session, 12, first, device, 0, 1).status == Status::preclaim,
        "A released claim could still select its alternate setting");
  Check(Number(Call(session, 10, first, device, 0, 1)) && opened_functions == 1,
        "An associated interface could not be reclaimed within its function");
  Check(Number(Call(session, 11, first, device, 0, 0)) && frees == 1,
        "Releasing primary freed the handle still needed by the function");
  Check(Number(Call(session, 11, first, device, 0, 1)) && frees == 3,
        "Last release did not free both WinUSB handles");
  Check(Number(Call(session, 10, second, device, 0, 0)) && opened_functions == 2,
        "A different connection could not claim a released function");

  session.Retire(kDevicePath);
  Check(frees == 4 && Call(session, 2, device).status == Status::invalid &&
        Call(session, 2, device, 0, 9).status == Status::invalid &&
        Call(session, 14, first).status == Status::invalid &&
        Call(session, 14, second).status == Status::invalid,
        "Detach failed to clean up every connection and invalidate old views");
  const auto replacement = DeviceId(session);
  Check(replacement != device && Call(session, 9, device).status == Status::invalid,
        "A same-path reconnection revived an old device identifier");

  const auto reopened = Number(Call(session, 9, replacement));
  Check(Number(Call(session, 10, reopened, replacement, 0, 1)),
        "A replacement attachment could not claim a function");
  session.Stop();
  Check(frees == 6 && Call(session, 9, replacement).status == Status::invalid &&
        Call(session, 14, reopened).status == Status::invalid &&
        Call(session, 13, reopened).status == Status::ok,
        "Engine shutdown failed to release handles or preserve idempotent close");
}

void DetachWhileAnOperationUsesTheHandle() {
  UsbSession session;
  const auto device = DeviceId(session);
  const auto connection = Number(Call(session, 9, device));
  Check(Number(Call(session, 10, connection, device, 0, 1)),
        "Failed to prepare an admitted native operation");
  const int previous_frees = frees;
  std::promise<void> entered;
  std::promise<void> resume;
  alternate_entered = &entered;
  alternate_resume = resume.get_future().share();
  auto operation = std::async(std::launch::async, [&] {
    return Call(session, 12, connection, device, 0, 2);
  });
  Check(entered.get_future().wait_for(std::chrono::seconds(5)) ==
        std::future_status::ready, "WinUSB call did not start");

  auto detach = std::async(std::launch::async, [&] { session.Retire(kDevicePath); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (Call(session, 2, device).status != Status::invalid) {
    Check(std::chrono::steady_clock::now() < deadline,
          "Detach did not invalidate the device before waiting");
    std::this_thread::yield();
  }
  Check(detach.wait_for(std::chrono::milliseconds(0)) ==
        std::future_status::timeout, "Detach freed handles during a native call");
  resume.set_value();
  Check(Number(operation.get()), "The admitted native result was lost");
  detach.get();
  alternate_entered = nullptr;
  Check(frees == previous_frees + 2 &&
        Call(session, 14, connection).status == Status::invalid,
        "Detach did not close the function after the native call returned");
}

}  // namespace

namespace usb_host_proxy {

bool EqualsPath(std::wstring_view left, std::wstring_view right) {
  return left == right;
}

std::string DeviceName(std::wstring_view path) {
  std::string name;
  for (const auto character : path) name.push_back(static_cast<char>(character));
  return name;
}

std::vector<std::wstring> EnumerateDevicePaths() { return present; }

std::optional<Device> ReadDevice(const std::wstring&, const Device*) {
  Device device{};
  device.speed = UsbHighSpeed;
  Configuration active{};
  active.value = 1;
  active.interfaces = {{3, 0}, {17, 0}, {17, 7}};
  Configuration inactive{};
  inactive.value = 2;
  inactive.interfaces = {{3, 0}};
  device.configurations = {{active}, {inactive}};
  return device;
}

std::optional<uint8_t> ReadActiveConfiguration(const std::wstring&) {
  return active_configuration;
}

std::vector<WinUsbFunction> FindWinUsbFunctions(const std::wstring&, bool paths) {
  ++bindings_checked;
  return {{L"usb\\function", paths ? std::vector<std::wstring>{function_path}
                                    : std::vector<std::wstring>{}, 3}};
}

}  // namespace usb_host_proxy

BOOL __stdcall WinUsb_Initialize(HANDLE file, PWINUSB_INTERFACE_HANDLE handle) {
  ++opened_functions;
  *handle = new FakeHandle{file, 3};
  return TRUE;
}

BOOL __stdcall WinUsb_GetAssociatedInterface(WINUSB_INTERFACE_HANDLE parent,
    UCHAR index, PWINUSB_INTERFACE_HANDLE handle) {
  if (index != 0) {
    SetLastError(ERROR_NO_MORE_ITEMS);
    return FALSE;
  }
  auto* primary = static_cast<FakeHandle*>(parent);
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
  return TRUE;
}

BOOL __stdcall WinUsb_Free(WINUSB_INTERFACE_HANDLE handle) {
  auto* item = static_cast<FakeHandle*>(handle);
  DWORD flags = 0;
  Check(GetHandleInformation(item->file, &flags), "File closed before WinUSB handle");
  Check(!item->associated_open, "Primary freed before associated handle");
  if (item->primary) item->primary->associated_open = false;
  ++frees;
  delete item;
  return TRUE;
}

int main() {
  wchar_t folder[MAX_PATH];
  wchar_t path[MAX_PATH];
  const auto length = GetTempPathW(MAX_PATH, folder);
  Check(length && length < MAX_PATH && GetTempFileNameW(folder, L"usb", 0, path),
        "Unable to create native sharing test file");
  function_path = path;
  GroupedClaimsAndLifetime();
  DetachWhileAnOperationUsesTheHandle();
  Check(DeleteFileW(path), "Native file was still open after shutdown");
}
