#include "../usb_session.h"
#include "usb_fixture.h"

#include <winusb.h>
#include <realtimeapiset.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <future>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <map>
#include <string_view>
#include <thread>

#include "dart_api_dl.h"

namespace {

using usb_host_proxy::Reply;
using usb_host_proxy::Operation;
using usb_host_proxy::IoArguments;
using usb_host_proxy::Status;
using usb_host_proxy::UsbSession;

using namespace usb_fixture;

Reply Call(UsbSession& session, int op, int64_t subject = 0,
           int64_t related = 0, int32_t a = 0, int32_t b = 0) {
  return session.Call(static_cast<Operation>(op), subject, related, a, b, 0, 0);
}

int64_t Number(Reply reply) {
  Check(reply.status == Status::ok, "Expected successful native call");
  return reply.value;
}

std::map<std::string, int64_t> Devices(const std::vector<uint8_t>& data) {
  std::map<std::string, int64_t> result;
  for (size_t offset = 0; offset < data.size();) {
    Check(data.size() - offset >= 12, "Truncated device list header");
    uint64_t id = 0;
    uint32_t length = 0;
    for (unsigned i = 0; i < 8; ++i) id |= uint64_t{data[offset + i]} << (i * 8);
    for (unsigned i = 0; i < 4; ++i) length |= uint32_t{data[offset + 8 + i]} << (i * 8);
    offset += 12;
    Check(length <= data.size() - offset, "Truncated device path");
    const std::string name(data.begin() + offset, data.begin() + offset + length);
    Check(result.emplace(name, static_cast<int64_t>(id)).second, "Duplicate device path");
    offset += length;
  }
  return result;
}

int64_t DeviceId(UsbSession& session) {
  const auto list = Call(session, 1);
  const auto devices = Devices(list.data);
  const auto found = devices.find(usb_host_proxy::DeviceName(kDevicePath));
  Check(list.status == Status::ok && devices.size() == 1 && found != devices.end(),
        "Expected one discovered device");
  return found->second;
}

struct PostedReply {
  int64_t id;
  Status status;
  int64_t value, token;
  std::vector<uint8_t> data;
  std::string source;
  size_t sequence = 0;
  std::optional<DWORD> win32_error;
};
struct DeviceEvent {
  int64_t kind, id;
  std::string name;
  size_t sequence;
  int freed;
};
std::mutex reply_mutex;
std::condition_variable reply_ready;
std::vector<PostedReply> replies;
std::vector<DeviceEvent> events;
size_t message_sequence = 0;
bool CaptureReply(Dart_Port_DL, Dart_CObject* message) {
  const auto fields = message->value.as_array.values;
  const auto kind = fields[0]->value.as_int64;
  if (kind == 1 || kind == 2) {
    Check(message->value.as_array.length == 3, "Wrong device event envelope");
    std::lock_guard lock(reply_mutex);
    events.push_back({kind, fields[1]->value.as_int64, fields[2]->value.as_string,
                      ++message_sequence, frees.load()});
    reply_ready.notify_all();
    return true;
  }
  if (kind != 0) return true;
  Check(message->value.as_array.length == 9, "Wrong native reply envelope");
  PostedReply reply{fields[1]->value.as_int64,
                    static_cast<Status>(fields[2]->value.as_int64),
                    fields[3]->value.as_int64, fields[5]->value.as_int64, {}, {}};
  if (fields[4]->type == Dart_CObject_kTypedData) {
    const auto& data = fields[4]->value.as_typed_data;
    reply.data.assign(data.values, data.values + data.length);
  }
  if (fields[6]->type == Dart_CObject_kString) reply.source = fields[6]->value.as_string;
  if (fields[7]->type == Dart_CObject_kInt64) {
    reply.win32_error = static_cast<DWORD>(fields[7]->value.as_int64);
  }
  std::lock_guard lock(reply_mutex);
  reply.sequence = ++message_sequence;
  replies.push_back(std::move(reply));
  reply_ready.notify_all();
  return true;
}

PostedReply TakeReply(int64_t id) {
  std::unique_lock lock(reply_mutex);
  const auto find = [&] {
    return std::find_if(replies.begin(), replies.end(),
                        [id](const auto& reply) { return reply.id == id; });
  };
  Check(reply_ready.wait_for(lock, std::chrono::seconds(5),
                             [&] { return find() != replies.end(); }),
        ("No asynchronous USB reply for request " + std::to_string(id)).c_str());
  const auto it = find();
  auto reply = std::move(*it);
  replies.erase(it);
  return reply;
}

DeviceEvent AwaitEvent(int64_t kind, const std::string& path) {
  std::unique_lock lock(reply_mutex);
  const auto find = [&] {
    return std::find_if(events.begin(), events.end(), [&](const auto& event) {
      return event.kind == kind && event.name == path;
    });
  };
  Check(reply_ready.wait_for(lock, std::chrono::seconds(5),
                             [&] { return find() != events.end(); }),
        ("Missing device event " + std::to_string(kind) + " for " + path).c_str());
  return *find();
}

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
  const auto inactive = Call(session, 10, first, device, 1, 0);
  Check(!Number(inactive) && inactive.error_source && std::string_view(inactive.error_source) ==
            "Connection::Claim/inactive configuration/false result" &&
        !inactive.data.empty() && !inactive.win32_error,
        "An inactive configuration lost its claim diagnostic");
  active_configuration = uint8_t{0};
  const auto unconfigured = Call(session, 10, first, device, 0, 1);
  Check(!Number(unconfigured) && unconfigured.error_source &&
        std::string_view(unconfigured.error_source) ==
            "Connection::Claim/inactive configuration/false result",
        "An unconfigured device lost its claim diagnostic");
  active_configuration = std::nullopt;
  const auto unreadable = Call(session, 10, first, device, 0, 1);
  Check(!Number(unreadable) && unreadable.error_source && std::string_view(unreadable.error_source) ==
            "ReadActiveConfiguration/null result" && !unreadable.win32_error &&
        opened_functions == 0,
        "An unavailable configuration reached a WinUSB probe or lost its diagnostic");
  active_configuration = uint8_t{1};
  Check(Number(Call(session, 10, first, device, 0, 1)) && opened_functions == 1,
        "An associated interface with a non-ordinal number was not claimed");
  const auto exclusive = Call(session, 10, second, device, 0, 0);
  Check(!Number(exclusive) && exclusive.win32_error == ERROR_SHARING_VIOLATION &&
        exclusive.error_source && std::string_view(exclusive.error_source) == "CreateFileW/GetLastError",
        "A separate connection lost the exclusive-open probe diagnostic");
  Check(Number(Call(session, 12, first, device, 0, 2)) && last_alternate == 7,
        "WinUSB did not receive the alternate setting value");
  Check(Number(Call(session, 19, first, device, 0, 1)) == 7,
        "Query returned the descriptor alternate instead of the live one");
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

void WinUsbDescriptorsAndPowerPolicies() {
  const auto session = std::make_shared<UsbSession>();
  int64_t next = 1;
  Check(session->Bind(next, 1) == Status::ok && TakeReply(next).status == Status::ok,
        "Could not bind the WinUSB descriptor and power policy test session");
  const auto device = DeviceId(*session);
  const auto connection = Number(Call(*session, 9, device));
  const auto submit = [&](Operation op, IoArguments args) {
    const auto request = ++next;
    Check(session->SubmitIo(request, op, connection, std::move(args)) == Status::ok,
          "Could not schedule a WinUSB descriptor or power policy call");
    return request;
  };
  const auto descriptor = [&](int32_t intf, UCHAR type, UCHAR index, USHORT language,
                              uint32_t length) {
    const auto value = uint64_t{index} | (uint64_t{type} << 8) | (uint64_t{language} << 16);
    return submit(Operation::get_descriptor, {device, 0, intf, -1, value, 0, length, nullptr});
  };
  const auto policy = [device](int32_t intf, ULONG type) {
    return IoArguments{device, 0, intf, -1, type, 0, 0, nullptr};
  };
  const auto set_policy = [&](int32_t intf, ULONG type, std::initializer_list<uint8_t> bytes) {
    auto args = policy(intf, type);
    args.length = static_cast<uint32_t>(bytes.size());
    if (args.length) {
      args.buffer = std::make_unique<uint8_t[]>(args.length);
      std::copy(bytes.begin(), bytes.end(), args.buffer.get());
    }
    return TakeReply(submit(Operation::set_power_policy, std::move(args)));
  };
  const auto has_native_error = [](const PostedReply& reply, DWORD error, const char* source) {
    return reply.status == Status::native_error &&
           reply.value == static_cast<int64_t>(error) && reply.source == source &&
           !reply.data.empty();
  };

  const int prior_opens = opened_functions;
  Check(TakeReply(descriptor(1, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, 32)).status == Status::preclaim &&
        TakeReply(submit(Operation::get_power_policy, policy(1, AUTO_SUSPEND))).status ==
            Status::preclaim && opened_functions == prior_opens,
        "A descriptor or power policy call opened an unclaimed function");
  Check(Number(Call(*session, 10, connection, device, 0, 1)),
        "Could not claim the associated interface");
  const auto device_descriptor = TakeReply(descriptor(1, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, 32));
  const auto config_descriptor = TakeReply(descriptor(0, USB_CONFIGURATION_DESCRIPTOR_TYPE, 1, 0, 32));
  Check(device_descriptor.status == Status::ok && config_descriptor.status == Status::ok &&
        device_descriptor.data == std::vector<uint8_t>{USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, 0, 3} &&
        config_descriptor.data == std::vector<uint8_t>{USB_CONFIGURATION_DESCRIPTOR_TYPE, 1, 0, 0, 3},
        "Device and configuration reads did not use the already-open primary handle");
  const int prior_alternate_reads = alternate_reads;
  const auto endpoint = TakeReply(descriptor(2, USB_ENDPOINT_DESCRIPTOR_TYPE, 2, 0, 32));
  const auto string = TakeReply(descriptor(2, USB_STRING_DESCRIPTOR_TYPE, 0x91, 0x0409, 32));
  Check(endpoint.status == Status::ok && string.status == Status::ok &&
        endpoint.data == std::vector<uint8_t>{USB_ENDPOINT_DESCRIPTOR_TYPE, 2, 0, 0, 17} &&
        string.data == std::vector<uint8_t>{USB_STRING_DESCRIPTOR_TYPE, 0x91, 0x09, 0x04, 17} &&
        alternate_reads == prior_alternate_reads,
        "WinUSB did not receive the selected interface and descriptor arguments");
  Check(TakeReply(descriptor(0, USB_INTERFACE_DESCRIPTOR_TYPE, 0, 0, 32)).status == Status::preclaim,
        "An unclaimed primary interface accepted an interface descriptor request");
  const auto empty = TakeReply(descriptor(1, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, 0));
  Check(empty.status == Status::ok && empty.data.empty() &&
        has_native_error(TakeReply(descriptor(1, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, 1)),
                         ERROR_INSUFFICIENT_BUFFER, "WinUsb_GetDescriptor/GetLastError"),
        "Descriptor capacity or native errors were changed");

  const auto suspend = set_policy(1, AUTO_SUSPEND, {0xa5});
  const auto delay = set_policy(0, SUSPEND_DELAY, {0x78, 0x56, 0x34, 0x12});
  Check(suspend.status == Status::ok && suspend.value == 1 &&
        delay.status == Status::ok && delay.value == 1 &&
        TakeReply(submit(Operation::get_power_policy, policy(0, AUTO_SUSPEND))).data ==
            std::vector<uint8_t>{0xa5} &&
        TakeReply(submit(Operation::get_power_policy, policy(1, SUSPEND_DELAY))).data ==
            std::vector<uint8_t>{0x78, 0x56, 0x34, 0x12},
        "Power policy operations did not preserve the native byte values on the primary handle");
  const auto rejected = set_policy(1, SUSPEND_DELAY, {});
  Check(rejected.status == Status::ok && rejected.value == 0 &&
        rejected.win32_error == ERROR_INVALID_PARAMETER &&
        rejected.source == "WinUsb_SetPowerPolicy/GetLastError" &&
        has_native_error(TakeReply(submit(Operation::get_power_policy, policy(1, 0x80000081))),
                         ERROR_INVALID_PARAMETER, "WinUsb_GetPowerPolicy/GetLastError"),
        "Power policy rejections did not preserve the setter result or getter error");

  const int prior_frees = frees;
  std::promise<void> entered;
  std::promise<void> resume;
  descriptor_entered = &entered;
  descriptor_resume = resume.get_future().share();
  const auto pending = descriptor(1, USB_INTERFACE_DESCRIPTOR_TYPE, 0, 0, 32);
  Check(entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready,
        "The WinUSB descriptor call did not start");
  auto detach = std::async(std::launch::async, [&] { session->Retire(kDevicePath); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (Call(*session, 2, device).status != Status::invalid) {
    Check(std::chrono::steady_clock::now() < deadline,
          "Detach did not invalidate the device during the descriptor read");
    std::this_thread::yield();
  }
  Check(detach.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout,
        "Detach freed the function while WinUSB was reading its descriptor");
  resume.set_value();
  const auto result = TakeReply(pending);
  detach.get();
  descriptor_entered = nullptr;
  Check(result.status == Status::ok &&
        result.data == std::vector<uint8_t>{USB_INTERFACE_DESCRIPTOR_TYPE, 0, 0, 0, 17} &&
        frees == prior_frees + 2 &&
        TakeReply(submit(Operation::get_power_policy, policy(1, AUTO_SUSPEND))).status == Status::invalid,
        "Detach lost the descriptor result, leaked handles, or admitted a new policy call");
  session->Stop();
}

void TransferRoutingAndDrain() {
  // The fake WinUSB handles share this file. Pending reads use real Win32
  // overlapped I/O, so only data or kernel cancellation can complete them.
  function_path = LR"(\\.\pipe\usb_host_proxy_session_)" +
                  std::to_wstring(GetCurrentProcessId());
  const auto server = CreateNamedPipeW(function_path.c_str(), PIPE_ACCESS_DUPLEX,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
  Check(server != INVALID_HANDLE_VALUE, "Could not create the native test pipe");

  const auto session = std::make_shared<UsbSession>();
  Check(session->Bind(1, 1) == Status::ok && TakeReply(1).status == Status::ok,
        "Could not bind the transfer test session");
  const auto device = DeviceId(*session);
  const auto connection = Number(Call(*session, 9, device));
  Check(Number(Call(*session, 10, connection, device, 0, 1)),
        "Could not claim the associated interface");
  Check(ConnectNamedPipe(server, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED,
        "Could not connect the native test pipe");

  int64_t next = 1;
  const auto submit = [&](Operation op, IoArguments args) {
    const auto id = ++next;
    Check(session->SubmitIo(id, op, connection, std::move(args)) == Status::ok,
          "Could not schedule USB I/O");
    return id;
  };
  const auto pipe = [&](int intf) {
    return IoArguments{device, 0, intf, 0, 0, 0, 3, nullptr};
  };
  const auto queue = [&](int intf) {
    const auto token = submit(Operation::queue, pipe(intf));
    const auto accepted = TakeReply(token);
    Check(accepted.status == Status::ok && accepted.value == 1,
          "The queued read was not accepted");
    return token;
  };
  const auto write_bytes = [&](const std::vector<uint8_t>& bytes) {
    const auto length = static_cast<DWORD>(bytes.size());
    DWORD written = 0;
    Check(WriteFile(server, bytes.data(), length, &written, nullptr) && written == length,
          "Could not send data to the pending read");
  };
  const auto wait = [&](int64_t timeout) {
    return TakeReply(submit(Operation::request_wait, {0, -1, -1, -1, 0, timeout, 0, nullptr}));
  };
  const auto policy = [&](int intf) {
    return IoArguments{device, 0, intf, -1, PIPE_TRANSFER_TIMEOUT, 0, 0, nullptr};
  };

  const auto control = TakeReply(submit(Operation::control,
      {device, 0, 1, -1, 0x80, 0, 1, nullptr}));
  Check(control.status == Status::ok && control.data == std::vector<uint8_t>{0x5a} &&
        last_control_handle == 3,
        "Device control did not use the selected function's primary handle");
  const auto interface_control = TakeReply(submit(Operation::control,
      {0, -1, -1, -1, 0x81 | (uint64_t{17} << 32), 0, 1, nullptr}));
  Check(interface_control.status == Status::ok && last_control_handle == 17,
        "Implicit interface control did not use the wIndex recipient");
  auto new_policy = policy(0);
  new_policy.length = 4;
  new_policy.buffer = std::make_unique<uint8_t[]>(4);
  new_policy.buffer[0] = 17;
  Check(TakeReply(submit(Operation::set_pipe_policy, std::move(new_policy))).value == 1 &&
        TakeReply(submit(Operation::get_pipe_policy, policy(0))).data ==
            std::vector<uint8_t>{17, 0, 0, 0},
        "EP0 policy did not use the already-open primary handle");
  auto unknown_policy = policy(0);
  unknown_policy.value = 0x80000000;
  const auto rejected = TakeReply(submit(Operation::get_pipe_policy, std::move(unknown_policy)));
  Check(rejected.status == Status::native_error &&
        rejected.value == ERROR_INVALID_PARAMETER &&
        rejected.source == "WinUsb_GetPipePolicy/GetLastError" && !rejected.data.empty(),
        "A native pipe policy failure lost its getter diagnostic");

  Check(Number(Call(*session, 10, connection, device, 0, 0)),
        "Could not claim the primary interface");
  const int prior_reads = alternate_reads;
  const auto direct = TakeReply(submit(Operation::transfer, pipe(0)));
  Check(direct.status == Status::ok && direct.value == 1 &&
        direct.data == std::vector<uint8_t>{0x41} && last_pipe == 0x81 &&
        alternate_reads == prior_reads,
        "Direct interrupt I/O did not use the single-setting pipe");
  auto outgoing = pipe(0);
  outgoing.endpoint = 1;
  outgoing.buffer = std::make_unique<uint8_t[]>(3);
  outgoing.buffer[0] = 0x20;
  outgoing.buffer[1] = 0x30;
  const auto write = TakeReply(submit(Operation::transfer, std::move(outgoing)));
  Check(write.status == Status::ok && write.value == 3 && write.data.empty() &&
        last_pipe == 0x01 && last_write == std::vector<uint8_t>{0x20, 0x30, 0},
        "Direct OUT did not deliver the native staging bytes");
  Check(Number(Call(*session, 12, connection, device, 0, 2)),
        "Could not select the second alternate");
  const auto inactive_alternate = TakeReply(submit(Operation::transfer, pipe(1)));
  Check(inactive_alternate.status == Status::native_error && inactive_alternate.value == 0 &&
        inactive_alternate.source == "Connection::Resolve",
        "A descriptor for an inactive alternate routed to the reused address");
  constexpr DWORD alternate_failure = kAlternateFailure;
  alternate_error = alternate_failure;
  const auto check_alternate_error = [alternate_failure](const PostedReply& reply) {
    Check(reply.status == Status::native_error &&
          reply.value == static_cast<int64_t>(alternate_failure) &&
          reply.source == "WinUsb_GetCurrentAlternateSetting/GetLastError" &&
          !reply.data.empty(),
          "Routing did not preserve the WinUSB alternate query error");
  };
  check_alternate_error(TakeReply(submit(Operation::transfer, pipe(2))));
  const auto endpoint_setup = 0x82 | (uint64_t{0x82} << 32);
  check_alternate_error(TakeReply(submit(Operation::control,
      {device, 0, 2, -1, endpoint_setup, 0, 1, nullptr})));
  check_alternate_error(TakeReply(submit(Operation::control,
      {0, -1, -1, -1, endpoint_setup, 0, 1, nullptr})));
  alternate_error = ERROR_SUCCESS;
  const auto check_pipe = [&](Operation op, PipeOperation expected, const char* description) {
    const auto reply = TakeReply(submit(op, pipe(2)));
    Check(reply.status == Status::ok && reply.value == 1 &&
          TakePipeCall(expected, 17, 0x82), description);
  };
  check_pipe(Operation::reset_pipe, PipeOperation::reset, "Expected one reset on interface 17 pipe 0x82");
  check_pipe(Operation::abort_pipe, PipeOperation::abort, "Expected one abort on interface 17 pipe 0x82");
  check_pipe(Operation::flush_pipe, PipeOperation::flush, "Expected one flush on interface 17 pipe 0x82");

  const auto inline_token = submit(Operation::queue, pipe(2));
  Check(TakeReply(inline_token).value == 1 && wait(0).token == inline_token &&
        wait(0).status == Status::timeout,
        "Inline queue completion was not available exactly once");
  auto empty = pipe(2);
  empty.length = 0;
  const auto empty_token = submit(Operation::queue, std::move(empty));
  Check(TakeReply(empty_token).value == 1, "The zero-byte read was not accepted");
  const auto empty_result = wait(0);
  Check(empty_result.status == Status::ok && empty_result.token == empty_token &&
        empty_result.value == 0 && empty_result.data.empty(),
        "A successful zero-byte read lost its completion");

  read_mode = ReadMode::refused;
  const auto refused_transfer = TakeReply(submit(Operation::transfer, pipe(0)));
  const auto refused_queue = TakeReply(submit(Operation::queue, pipe(0)));
  Check(refused_transfer.status == Status::ok && refused_transfer.value == -1 &&
        refused_transfer.data.empty() && refused_queue.status == Status::ok &&
        refused_transfer.win32_error == ERROR_GEN_FAILURE &&
        refused_queue.value == 0 && refused_queue.win32_error == ERROR_GEN_FAILURE &&
        wait(0).status == Status::timeout,
        "A native refusal was translated into an error or left a queued completion");

  read_mode = ReadMode::pending;
  const auto survivor = queue(0);
  const auto canceled = queue(0);
  Check(wait(1).status == Status::timeout, "requestWait did not time out");
  const auto cancel = TakeReply(submit(Operation::cancel,
      {0, -1, -1, -1, static_cast<uint64_t>(canceled), 0, 0, nullptr}));
  const auto canceled_result = wait(5000);
  Check(cancel.status == Status::ok && cancel.value == 1 &&
        canceled_result.status == Status::ok && canceled_result.token == canceled &&
        canceled_result.value == -1 && canceled_result.data.empty() &&
        wait(0).status == Status::timeout,
        "CancelIoEx did not cancel exactly the selected read on the shared pipe");

  auto timed = pipe(0);
  constexpr auto deadline_ms = 20;
  timed.timeout = deadline_ms;
  ULONGLONG start = 0, end = 0;
  QueryUnbiasedInterruptTimePrecise(&start);
  const auto expired = TakeReply(submit(Operation::transfer, std::move(timed)));
  QueryUnbiasedInterruptTimePrecise(&end);
  Check(expired.status == Status::ok && expired.value == -1 && expired.token == 0 &&
        expired.data.empty() && end - start >= deadline_ms * 10000 &&
        wait(0).status == Status::timeout,
        "The transfer deadline did not cancel just its own pending read");
  write_bytes({0x24, 0x25});
  const auto delivered = wait(5000);
  Check(delivered.status == Status::ok && delivered.token == survivor &&
        delivered.value == 2 && delivered.data == std::vector<uint8_t>{0x24, 0x25} &&
        wait(0).status == Status::timeout,
        "The surviving read did not return its delayed IN bytes exactly once");

  const auto associated = queue(2);
  const auto primary = queue(0);
  const auto release = ++next;
  Check(session->Submit(release, Operation::release, connection, device, 0, 2) ==
            Status::ok,
        "Could not schedule interface release");
  const auto released = TakeReply(release);
  const auto failed = wait(0);
  Check(released.status == Status::ok && released.value == 1 &&
        failed.status == Status::ok && failed.token == associated &&
        failed.value == -1 && failed.data.empty() && wait(0).status == Status::timeout,
        "Release did not cancel and drain only the associated interface");
  write_bytes({0x26});
  const auto primary_result = wait(5000);
  Check(primary_result.status == Status::ok && primary_result.token == primary &&
        primary_result.value == 1 && primary_result.data == std::vector<uint8_t>{0x26},
        "Release lost the concurrent primary interface read");

  const auto pending = submit(Operation::transfer, pipe(0));
  const auto racing = submit(Operation::transfer, pipe(0));
  AwaitReads(0x81, 2);
  const auto waiter = submit(Operation::request_wait, {0, -1, -1, -1, 0, -1, 0, nullptr});
  auto detach = std::async(std::launch::async, [&] { session->Retire(kDevicePath); });
  // Supply enough data for at most one read. Either data or cancellation may
  // win that race. At least one read needs actual cancellation to finish.
  uint8_t byte = 0x27;
  DWORD written = 0;
  if (WriteFile(server, &byte, 1, &written, nullptr)) {
    Check(written == 1, "Could not send the byte racing with detach");
  } else {
    const auto error = GetLastError();
    Check(error == ERROR_NO_DATA || error == ERROR_BROKEN_PIPE ||
          error == ERROR_PIPE_NOT_CONNECTED,
          "Unexpected native write error during detach");
  }
  Check(TakeReply(waiter).status == Status::invalid, "Detach did not reject requestWait");
  const auto first = TakeReply(pending);
  const auto second = TakeReply(racing);
  const auto valid_result = [](const PostedReply& reply) {
    return reply.status == Status::ok && reply.token == 0 &&
        ((reply.value == -1 && reply.data.empty()) ||
         (reply.value == 1 && reply.data == std::vector<uint8_t>{0x27}));
  };
  Check(valid_result(first) && valid_result(second) &&
        (first.value == -1 || second.value == -1),
        "Detach lost or changed the terminal results of its admitted reads");
  Check(detach.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
        "Detach did not drain native I/O");
  detach.get();
  session->Stop();
  Check(CloseHandle(server), "Could not close the native test pipe");
  read_mode = ReadMode::inline_result;
}

void PartialSnapshotRecovery() {
  snapshot = Snapshot::partial;
  UsbSession session;
  const auto device = DeviceId(session);
  const auto connection = Number(Call(session, 9, device));
  Check(Number(Call(session, 2, device, 0, 7)) == 2 &&
        Number(Call(session, 6, device, 0, 0)) == 3 &&
        Call(session, 15, connection).status == Status::absent,
        "A partial snapshot lost a known ordinal or returned incomplete raw bytes");

  snapshot = Snapshot::complete;
  Check(DeviceId(session) == device, "Descriptor retry changed the attachment ID");
  Check(Number(Call(session, 6, device, 0, 0)) == 3 &&
        Number(Call(session, 6, device, 0, 1, 0)) == 42 &&
        Number(Call(session, 17, device, 0, 1)) == (int64_t{1} << 32),
        "Descriptor retry changed the ordinals of existing or recovered interfaces");
  const auto raw = Call(session, 15, connection);
  Check(raw.status == Status::ok && raw.data == std::vector<uint8_t>{
      18, 1, 0, 2, 0, 0, 0, 64, 0x34, 0x12, 0, 0, 0, 1, 0, 0, 0, 2,
      9, 2, 18, 0, 1, 1, 0, 0x80, 0, 9, 4, 3, 0, 0, 0xff, 0, 0, 0,
      9, 2, 18, 0, 1, 2, 0, 0x80, 0, 9, 4, 42, 0, 0, 0xff, 0, 0, 0},
      "Raw descriptors did not retain both configurations in ordinal order");
  session.Stop();
  snapshot = Snapshot::regular;
}

void IndependentDevicesAndFunctions() {
  FixturePipe primary(function_path, L"_primary", 3);
  FixturePipe secondary(second_function_path, L"_secondary", 42);
  FixturePipe other(other_function_path, L"_other", 5);
  SetPresent({kDevicePath, kOtherDevicePath});
  const auto a_name = usb_host_proxy::DeviceName(kDevicePath);
  const auto b_name = usb_host_proxy::DeviceName(kOtherDevicePath);

  const auto session = std::make_shared<UsbSession>();
  int64_t next = 1;
  Check(session->Bind(next, 1) == Status::ok && TakeReply(next).status == Status::ok,
        "Could not bind the topology test session");
  const auto list = [&] {
    Check(session->Submit(++next, Operation::list, 0, 0, 0, 0) == Status::ok,
          "Could not schedule topology enumeration");
    const auto reply = TakeReply(next);
    Check(reply.status == Status::ok, "Topology enumeration failed");
    return reply;
  };
  const auto initial = Devices(list().data);
  Check(initial.size() == 2 && initial.count(a_name) && initial.count(b_name),
        "The initial list did not contain both physical paths");
  const auto a = initial.at(a_name);
  const auto b = initial.at(b_name);
  Check(a != b, "Two devices shared an attachment ID");
  const auto first = Number(Call(*session, 9, a));
  const auto second = Number(Call(*session, 9, b));
  Check(Number(Call(*session, 10, first, a, 0, 0)) &&
        Number(Call(*session, 10, first, a, 0, 3)) &&
        Number(Call(*session, 10, second, b, 0, 0)),
        "Could not claim three independent function files");
  primary.Connect();
  secondary.Connect();
  other.Connect();

  const auto io = [&](Operation op, int64_t connection, IoArguments args) {
    Check(session->SubmitIo(++next, op, connection, std::move(args)) == Status::ok,
          "Could not schedule topology I/O");
    return TakeReply(next);
  };
  last_control_handle = -1;
  const auto ambiguous = io(Operation::control, first,
      {0, -1, -1, -1, 0x80, 0, 1, nullptr});
  Check(ambiguous.status == Status::native_error && ambiguous.value == 0 &&
        ambiguous.source == "Connection::ResolveControl" && last_control_handle == -1,
        "A device-recipient request was silently routed with two open functions");
  const auto selected = io(Operation::control, first,
      {a, 0, 3, -1, 0x80, 0, 1, nullptr});
  Check(selected.status == Status::ok && selected.data == std::vector<uint8_t>{0x5a} &&
        last_control_handle == 42, "Explicit control did not select the second function");

  const auto queue = [&](int64_t connection, int64_t device, int32_t intf) {
    const auto accepted = io(Operation::queue, connection, {device, 0, intf, 0, 0, 0, 1, nullptr});
    Check(accepted.status == Status::ok && accepted.value == 1, "Topology read was refused");
    return accepted.id;
  };
  const auto wait = [&](int64_t connection) {
    return io(Operation::request_wait, connection, {0, -1, -1, -1, 0, 5000, 0, nullptr});
  };
  const auto received = [](const PostedReply& reply, int64_t token, uint8_t byte) {
    return reply.status == Status::ok && reply.token == token && reply.value == 1 &&
        reply.data == std::vector<uint8_t>{byte};
  };
  read_mode = ReadMode::pending;
  const auto primary_read = queue(first, a, 0);
  const auto secondary_read = queue(first, a, 3);
  const auto other_read = queue(second, b, 0);
  const int before_release = frees;
  Check(Number(Call(*session, 11, first, a, 0, 0)) && frees == before_release + 1,
        "Last release failed to close exactly the selected function");
  const auto canceled = wait(first);
  Check(canceled.status == Status::ok && canceled.token == primary_read && canceled.value == -1,
        "Last release did not cancel its own pending read");
  secondary.Write(0x54);
  Check(received(wait(first), secondary_read, 0x54),
        "Last release affected I/O in another function of the same device");

  queue(first, a, 3);
  SetPresent({kOtherDevicePath});
  const int before_detach = frees;
  const auto refreshed = list();
  const auto detached = AwaitEvent(2, a_name);
  Check(Devices(refreshed.data) == std::map<std::string, int64_t>{{b_name, b}} &&
        detached.id == a && detached.sequence < refreshed.sequence &&
        detached.freed == before_detach + 1 &&
        Call(*session, 2, a).status == Status::invalid &&
        Call(*session, 14, first).status == Status::invalid,
        "The scan published removal before cleanup or affected the wrong attachment");
  other.Write(0x67);
  Check(received(wait(second), other_read, 0x67),
        "Detaching A canceled or misrouted the read on B with the same endpoint address");

  SetPresent({kDevicePath, kOtherDevicePath});
  Notify(kDevicePath, false);
  const auto attached = AwaitEvent(1, a_name);
  Check(attached.id != a && attached.sequence > detached.sequence &&
        Call(*session, 2, a).status == Status::invalid,
        "A same-path arrival reused a retired attachment");
  session->Stop();
  read_mode = ReadMode::inline_result;
  second_function_path.clear();
  other_function_path.clear();
  SetPresent({kDevicePath});
}

void NotificationDuringEnumeration() {
  const auto session = std::make_shared<UsbSession>();
  Check(session->Bind(1, 1) == Status::ok && TakeReply(1).status == Status::ok,
        "Could not bind the notification test session");
  const auto a_name = usb_host_proxy::DeviceName(kDevicePath);
  const auto b_name = usb_host_proxy::DeviceName(kOtherDevicePath);
  const auto a = DeviceId(*session);
  {
    std::lock_guard lock(reply_mutex);
    Check(events.empty(), "Initial enumeration synthesized an attachment");
  }
  Notify(kDevicePath, false);
  Notify(kDevicePath, false);
  Check(AwaitEvent(1, a_name).id == a, "An arrival after enumeration duplicated the device");

  std::promise<void> entered, resume;
  unavailable_entered = &entered;
  unavailable_resume = resume.get_future().share();
  SetPresent({kDevicePath, kUnavailablePath});
  Check(session->Submit(2, Operation::list, 0, 0, 0, 0) == Status::ok &&
        entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready,
        "Enumeration did not reach the unpublished device");
  SetPresent({});
  Notify(kUnavailablePath, true);
  Notify(kDevicePath, true);
  Check(Call(*session, 2, a).status == Status::invalid,
        "Removal did not invalidate a listed device during the blocked scan");
  resume.set_value();
  const auto scan = TakeReply(2);
  unavailable_entered = nullptr;
  Check(scan.status == Status::ok && Devices(scan.data).empty(),
        "A scan published a stale attachment after its removal");

  // This arrival is queued after both removals. Waiting for it lets us check
  // the complete preceding sequence without assuming the scan preceded detach.
  SetPresent({kOtherDevicePath});
  Notify(kOtherDevicePath, false);
  const auto attached = AwaitEvent(1, b_name);
  const auto detached = AwaitEvent(2, a_name);
  {
    std::lock_guard lock(reply_mutex);
    Check(detached.id == a && detached.sequence < attached.sequence &&
          events.size() == 3, "Duplicate attach or detach for an unpublished device");
  }
  session->Stop();
  SetPresent({kDevicePath});
}

void DetachCancelsBothConnectionsBeforeDrainingEither() {
  FixturePipe primary(function_path, L"_drain_first", 3);
  FixturePipe secondary(second_function_path, L"_drain_second", 42);
  const auto session = std::make_shared<UsbSession>();
  Check(session->Bind(1, 1) == Status::ok && TakeReply(1).status == Status::ok,
        "Could not bind the concurrent detach test");
  const auto device = DeviceId(*session);
  const auto first = Number(Call(*session, 9, device));
  const auto second = Number(Call(*session, 9, device));
  Check(Number(Call(*session, 10, first, device, 0, 1)) &&
        Number(Call(*session, 10, second, device, 0, 3)),
        "Could not claim separate functions in two connections");
  primary.Connect();
  secondary.Connect();
  read_mode = ReadMode::pending;
  Check(session->SubmitIo(2, Operation::transfer, first,
            {device, 0, 1, 0, 0, 0, 1, nullptr}) == Status::ok &&
        session->SubmitIo(3, Operation::transfer, second,
            {device, 0, 3, 0, 0, 0, 1, nullptr}) == Status::ok,
        "Could not submit the concurrent reads");
  AwaitReads(0x82, 1);
  AwaitReads(0x83, 1);

  std::promise<void> first_entered, first_resume, second_entered, second_resume;
  alternate_entered = &first_entered;
  alternate_resume = first_resume.get_future().share();
  descriptor_entered = &second_entered;
  descriptor_resume = second_resume.get_future().share();
  Check(session->Submit(4, Operation::set_alternate, first, device, 0, 2) == Status::ok &&
        session->SubmitIo(5, Operation::get_descriptor, second,
            {device, 0, 3, -1, uint64_t{USB_INTERFACE_DESCRIPTOR_TYPE} << 8,
             0, 16, nullptr}) == Status::ok &&
        first_entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready &&
        second_entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready,
        "Both functions must have an admitted call holding their handles");

  const int before = frees;
  SetPresent({});
  Notify(kDevicePath, true);
  for (const int64_t request : {2, 3}) {
    const auto reply = TakeReply(request);
    Check(reply.status == Status::ok && reply.value == -1 && reply.data.empty(),
          "Detach must cancel both reads before waiting on either connection");
  }
  Check(frees == before, "Detach freed a function with an admitted call");
  first_resume.set_value();
  second_resume.set_value();
  Check(TakeReply(4).status == Status::ok && TakeReply(5).status == Status::ok,
        "Detach discarded admitted synchronous WinUSB results");
  Check(AwaitEvent(2, usb_host_proxy::DeviceName(kDevicePath)).freed == before + 3,
        "Detach was published before both connections released their handles");
  session->Stop();
  alternate_entered = nullptr;
  descriptor_entered = nullptr;
  read_mode = ReadMode::inline_result;
  second_function_path.clear();
  SetPresent({kDevicePath});
}

void FailedBindUnregistersDeviceNotifications() {
  reject_hub_registration = true;
  const auto session = std::make_shared<UsbSession>();
  Check(session->Bind(1, 1) == Status::ok && TakeReply(1).status == Status::native_error,
        "A notification registration failure did not fail bind");
  AwaitNotificationCleanup();
  session->Stop();
  reject_hub_registration = false;
}

}  // namespace

int main(int argc, char** argv) {
  Check(argc == 2, "Usage: usb_session_test <scenario>");
  const struct {
    std::string_view name;
    void (*run)();
  } scenarios[] = {
      {"grouped_claims_and_lifetime", GroupedClaimsAndLifetime},
      {"detach_during_operation", DetachWhileAnOperationUsesTheHandle},
      {"descriptors_and_power_policies", WinUsbDescriptorsAndPowerPolicies},
      {"partial_snapshot_recovery", PartialSnapshotRecovery},
      {"transfer_routing_and_drain", TransferRoutingAndDrain},
      {"independent_devices_and_functions", IndependentDevicesAndFunctions},
      {"notification_during_enumeration", NotificationDuringEnumeration},
      {"detach_cancels_both_connections", DetachCancelsBothConnectionsBeforeDrainingEither},
      {"failed_bind_unregisters_notifications", FailedBindUnregistersDeviceNotifications},
  };
  const auto selected = std::find_if(std::begin(scenarios), std::end(scenarios),
      [&](const auto& scenario) { return scenario.name == argv[1]; });
  Check(selected != std::end(scenarios), ("Unknown session scenario: " + std::string(argv[1])).c_str());

  wchar_t folder[MAX_PATH];
  wchar_t path[MAX_PATH];
  const auto length = GetTempPathW(MAX_PATH, folder);
  Check(length && length < MAX_PATH && GetTempFileNameW(folder, L"usb", 0, path),
        "Unable to create native sharing test file");
  function_path = path;
  Dart_PostCObject_DL = CaptureReply;
  selected->run();
  CheckNoRegistrations();
  {
    std::lock_guard lock(reply_mutex);
    Check(replies.empty(), "Unexpected or duplicate native replies");
  }
  Check(DeleteFileW(path), "Native file was still open after shutdown");
}
