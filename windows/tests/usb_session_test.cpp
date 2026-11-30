#include "../usb_session.h"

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
#include <thread>

#include "dart_api_dl.h"

namespace {

using usb_host_proxy::Reply;
using usb_host_proxy::Operation;
using usb_host_proxy::IoArguments;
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
std::promise<void>* descriptor_entered = nullptr;
std::shared_future<void> descriptor_resume;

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
  UCHAR alternate = 0;
  UCHAR auto_suspend = 1;
  ULONG suspend_delay = 5000;
};

struct PostedReply {
  int64_t id;
  Status status;
  int64_t value, token;
  std::vector<uint8_t> data;
};
std::mutex reply_mutex;
std::condition_variable reply_ready;
std::vector<PostedReply> replies;
std::atomic<int> alternate_reads{0};
std::atomic<DWORD> alternate_error{ERROR_SUCCESS};
enum class ReadMode { inline_result, pending };
std::atomic<ReadMode> read_mode{ReadMode::inline_result};
struct PendingRead {
  LPOVERLAPPED overlapped;
  FakeHandle* handle;
  UCHAR pipe;
};
std::mutex read_mutex;
std::condition_variable read_ready;
std::vector<PendingRead> reads;
std::atomic<UCHAR> last_pipe{0};
std::atomic<int> last_control_handle{-1};
std::atomic<ULONG> ep0_timeout{5000};
std::vector<uint8_t> last_write;

bool CaptureReply(Dart_Port_DL, Dart_CObject* message) {
  const auto fields = message->value.as_array.values;
  if (fields[0]->value.as_int64 != 0) return true;
  Check(message->value.as_array.length == 6, "Wrong native reply envelope");
  PostedReply reply{fields[1]->value.as_int64,
                    static_cast<Status>(fields[2]->value.as_int64),
                    fields[3]->value.as_int64, fields[5]->value.as_int64, {}};
  if (fields[4]->type == Dart_CObject_kTypedData) {
    const auto& data = fields[4]->value.as_typed_data;
    reply.data.assign(data.values, data.values + data.length);
  }
  std::lock_guard lock(reply_mutex);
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
        "No asynchronous USB reply");
  const auto it = find();
  auto reply = std::move(*it);
  replies.erase(it);
  return reply;
}

void AwaitReads(UCHAR pipe, std::ptrdiff_t count) {
  std::unique_lock lock(read_mutex);
  Check(read_ready.wait_for(lock, std::chrono::seconds(5), [&] {
          return std::count_if(reads.begin(), reads.end(),
                               [pipe](const auto& item) { return item.pipe == pipe; }) >= count;
        }), "Read did not reach the native pipe");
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
  Dart_PostCObject_DL = CaptureReply;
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
  const auto has_native_error = [](const PostedReply& reply, DWORD error) {
    const std::string message(reply.data.begin(), reply.data.end());
    return reply.status == Status::native_error &&
           message.find("Windows error " + std::to_string(error)) != std::string::npos;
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
                         ERROR_INSUFFICIENT_BUFFER),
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
        has_native_error(TakeReply(submit(Operation::get_power_policy, policy(1, 0x80000081))),
                         ERROR_INVALID_PARAMETER),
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

  Dart_PostCObject_DL = CaptureReply;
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
  Check(TakeReply(submit(Operation::transfer, pipe(1))).status == Status::native_error,
        "A descriptor for an inactive alternate routed to the reused address");
  alternate_error = ERROR_GEN_FAILURE;
  const auto check_alternate_error = [](const PostedReply& reply) {
    const std::string message(reply.data.begin(), reply.data.end());
    Check(reply.status == Status::native_error &&
          message.find("Windows error " + std::to_string(ERROR_GEN_FAILURE)) !=
              std::string::npos,
          "Routing did not preserve the WinUSB alternate query error");
  };
  check_alternate_error(TakeReply(submit(Operation::transfer, pipe(2))));
  const auto endpoint_setup = 0x82 | (uint64_t{0x82} << 32);
  check_alternate_error(TakeReply(submit(Operation::control,
      {device, 0, 2, -1, endpoint_setup, 0, 1, nullptr})));
  check_alternate_error(TakeReply(submit(Operation::control,
      {0, -1, -1, -1, endpoint_setup, 0, 1, nullptr})));
  alternate_error = ERROR_SUCCESS;
  for (const auto op : {Operation::reset_pipe, Operation::abort_pipe, Operation::flush_pipe}) {
    Check(TakeReply(submit(op, pipe(2))).value == 1 && last_pipe == 0x82,
          "Pipe operation lost direction or used the wrong alternate");
  }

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
  {
    std::lock_guard lock(reply_mutex);
    Check(replies.empty(), "Unexpected or duplicate native replies");
  }
  Check(CloseHandle(server), "Could not close the native test pipe");
  read_mode = ReadMode::inline_result;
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
  active.interfaces[0].endpoints = {
      {0x81, USB_ENDPOINT_TYPE_INTERRUPT, 64, 1},
      {0x01, USB_ENDPOINT_TYPE_BULK, 64, 0}};
  active.interfaces[1].endpoints = {{0x82, USB_ENDPOINT_TYPE_BULK, 64, 0}};
  active.interfaces[2].endpoints = active.interfaces[1].endpoints;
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
  Check(intf->number == 3, "Power policy read used an associated interface handle");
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
  Check(intf->number == 3, "Power policy write used an associated interface handle");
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
  if (read_mode == ReadMode::pending) {
    auto* intf = static_cast<FakeHandle*>(handle);
    {
      std::lock_guard lock(read_mutex);
      reads.push_back({overlapped, intf, pipe});
      const auto done = ReadFile(intf->file, buffer, length, nullptr, overlapped);
      Check(!done && GetLastError() == ERROR_IO_PENDING,
            "The native read should have started pending");
      read_ready.notify_all();
    }
    SetLastError(ERROR_IO_PENDING);
    return FALSE;
  }
  *count = length ? 1 : 0;
  if (*count) buffer[0] = 0x41;
  return TRUE;
}

BOOL __stdcall WinUsb_WritePipe(WINUSB_INTERFACE_HANDLE, UCHAR pipe, PUCHAR buffer,
                                ULONG length, PULONG count, LPOVERLAPPED) {
  last_pipe = pipe;
  last_write.assign(buffer, buffer + length);
  *count = length;
  return TRUE;
}

BOOL __stdcall WinUsb_ControlTransfer(WINUSB_INTERFACE_HANDLE handle,
    WINUSB_SETUP_PACKET setup, PUCHAR buffer, ULONG length, PULONG count, LPOVERLAPPED) {
  last_control_handle = static_cast<FakeHandle*>(handle)->number;
  Check(setup.Length == length, "Setup packet and buffer lengths differ");
  *count = length ? 1 : 0;
  if (*count) buffer[0] = 0x5a;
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
    Check(it != reads.end() && !wait && primary->number == 3 &&
          primary->file == it->handle->file,
          "I/O was not reaped once through the primary handle without blocking");
    success = GetOverlappedResult(primary->file, overlapped, count, FALSE);
    error = success ? ERROR_SUCCESS : GetLastError();
    if (error != ERROR_IO_INCOMPLETE) reads.erase(it);
  }
  Check(success || error == ERROR_OPERATION_ABORTED || error == ERROR_IO_INCOMPLETE,
        "Pending Win32 I/O failed for a reason other than cancellation");
  SetLastError(error);
  return success;
}

BOOL __stdcall WinUsb_ResetPipe(WINUSB_INTERFACE_HANDLE, UCHAR pipe) {
  last_pipe = pipe;
  return TRUE;
}

BOOL __stdcall WinUsb_AbortPipe(WINUSB_INTERFACE_HANDLE, UCHAR pipe) {
  last_pipe = pipe;
  return TRUE;
}

BOOL __stdcall WinUsb_FlushPipe(WINUSB_INTERFACE_HANDLE, UCHAR pipe) {
  last_pipe = pipe;
  return TRUE;
}

BOOL __stdcall WinUsb_GetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe,
    ULONG policy, PULONG length, PVOID value) {
  Check(static_cast<FakeHandle*>(handle)->number == 3 && pipe == 0 &&
        policy == PIPE_TRANSFER_TIMEOUT && *length >= sizeof(ULONG),
        "Wrong native EP0 policy arguments");
  *length = sizeof(ULONG);
  *static_cast<ULONG*>(value) = ep0_timeout;
  return TRUE;
}

BOOL __stdcall WinUsb_SetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe,
    ULONG policy, ULONG length, PVOID value) {
  Check(static_cast<FakeHandle*>(handle)->number == 3 && pipe == 0 &&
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

int main() {
  wchar_t folder[MAX_PATH];
  wchar_t path[MAX_PATH];
  const auto length = GetTempPathW(MAX_PATH, folder);
  Check(length && length < MAX_PATH && GetTempFileNameW(folder, L"usb", 0, path),
        "Unable to create native sharing test file");
  function_path = path;
  GroupedClaimsAndLifetime();
  DetachWhileAnOperationUsesTheHandle();
  WinUsbDescriptorsAndPowerPolicies();
  TransferRoutingAndDrain();
  Check(DeleteFileW(path), "Native file was still open after shutdown");
}
