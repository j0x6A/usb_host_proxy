#include "usb_session.h"

#include <winusb.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <stdexcept>
#include <utility>

#include "dart_api_dl.h"

namespace usb_host_proxy {
namespace {

constexpr GUID kUsbDevice = {0xa5dcbf10, 0x6530, 0x11d2,
                             {0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed}};
constexpr GUID kUsbHub = {0xf18a0e88, 0xc30c, 0x11d0,
                          {0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8}};
enum class Message : int64_t { reply, attached, detached, ended };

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

bool PostReply(int64_t port, int64_t id, const Reply& reply) {
  auto kind = DartInt(static_cast<int64_t>(Message::reply));
  auto request = DartInt(id);
  auto status = DartInt(static_cast<int32_t>(reply.status));
  auto value = DartInt(reply.value);
  Dart_CObject data{};
  data.type = Dart_CObject_kNull;
  if (!reply.data.empty()) {
    data.type = Dart_CObject_kTypedData;
    data.value.as_typed_data.type = Dart_TypedData_kUint8;
    data.value.as_typed_data.length = static_cast<intptr_t>(reply.data.size());
    data.value.as_typed_data.values = reply.data.data();
  }
  Dart_CObject* values[] = {&kind, &request, &status, &value, &data};
  return Post(port, values);
}

Reply Number(int64_t value) { return {Status::ok, value, {}}; }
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

int InterfaceNumber(WINUSB_INTERFACE_HANDLE handle) {
  USB_INTERFACE_DESCRIPTOR descriptor{};
  return WinUsb_QueryInterfaceSettings(handle, 0, &descriptor)
      ? descriptor.bInterfaceNumber : -1;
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

  WINUSB_INTERFACE_HANDLE Handle(uint8_t number) const {
    if (primary_number == number) return primary.get();
    for (const auto& item : associated) {
      if (item.number == number) return item.handle.get();
    }
    return nullptr;
  }

  bool Acquire(uint8_t number) {
    if (Handle(number)) return true;
    for (auto& item : associated) {
      if (item.number != number) continue;
      WINUSB_INTERFACE_HANDLE handle = nullptr;
      if (!WinUsb_GetAssociatedInterface(primary.get(), item.index, &handle)) {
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
        if (GetLastError() == ERROR_NO_MORE_ITEMS) next_associated = 255;
        break;
      }
      InterfaceHandle owned(handle);
      const int member = InterfaceNumber(handle);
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
                                     uint8_t configuration) {
  for (const auto& path : candidate.paths) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (handle == INVALID_HANDLE_VALUE) continue;
    Function function;
    function.file.reset(handle);
    WINUSB_INTERFACE_HANDLE primary = nullptr;
    if (!WinUsb_Initialize(handle, &primary)) continue;
    function.primary.reset(primary);
    function.instance_id = candidate.instance_id;
    function.configuration = configuration;
    function.primary_number = InterfaceNumber(primary);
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
      default: return Error("Unknown device descriptor field");
    }
  }
  if (op == Operation::device_string) {
    switch (a) {
      case 0: return Text(device.manufacturer);
      case 1: return Text(device.product);
      default: return Error("Unknown device string descriptor field");
    }
  }
  if (op == Operation::device_int || op == Operation::interface_position) {
    if (op == Operation::interface_position && a < 0) return {Status::range};
    int64_t count = 0;
    for (size_t index = 0; index < device.configurations.size(); ++index) {
      const auto& configuration = device.configurations[index].descriptor;
      if (!configuration) return Error("USB configuration descriptor unavailable");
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
  if (!configuration->descriptor) return Error("USB configuration descriptor unavailable");
  const auto& config = *configuration->descriptor;
  if (op == Operation::configuration_int) {
    switch (b) {
      case 0: return Number(config.value);
      case 1: return Number(config.attributes);
      case 2: return Number(config.max_power_ma);
      case 3: return Number(config.interfaces.size());
      default: return Error("Unknown configuration descriptor field");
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
      default: return Error("Unknown interface descriptor field");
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
    default: return Error("Unknown endpoint descriptor field");
  }
}

}  // namespace

Reply Error(std::string_view message) {
  return {Status::native_error, 0, {message.begin(), message.end()}};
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
  explicit Connection(std::shared_ptr<DeviceState> device)
      : device(std::move(device)) {}

  Reply Call(Operation op, int64_t related, int32_t a, int32_t b) {
    std::lock_guard lock(mutex);
    if (closing || !device->valid) return {Status::invalid};
    const bool information = op == Operation::serial || op == Operation::raw;
    if (!information && related != device->id) return {Status::foreign};
    if (information) device->LoadDescriptors();
    const auto descriptors = device->Descriptors();
    if (closing || !device->valid) return {Status::invalid};
    if (op == Operation::raw && !descriptors) return {Status::absent};
    if (!descriptors) return Error("USB device descriptor unavailable");
    if (op == Operation::serial) return Text(descriptors->serial);
    if (op == Operation::raw) {
      auto bytes = descriptors->RawDescriptors();
      return bytes ? Reply{Status::ok, 0, std::move(*bytes)} : Reply{Status::absent};
    }
    const auto* configuration = At(descriptors->configurations, a);
    if (!configuration) return {Status::range};
    if (!configuration->descriptor) return Error("USB configuration descriptor unavailable");
    const auto* interface = At(configuration->descriptor->interfaces, b);
    if (!interface) return {Status::range};
    const auto number = interface->number;
    const auto value = configuration->descriptor->value;
    if (op == Operation::claim) return Claim(number, value);

    const auto function = std::find_if(functions.begin(), functions.end(),
        [number, value](const auto& item) {
          return item->configuration == value && item->claimed.test(number);
        });
    if (function == functions.end()) {
      return op == Operation::set_alternate ? Reply{Status::preclaim} : Number(false);
    }
    if (op == Operation::set_alternate) {
      return Number(WinUsb_SetCurrentAlternateSetting(
          (*function)->Handle(number), interface->alternate_setting) != FALSE);
    }
    (*function)->Release(number);
    if ((*function)->claimed.none()) functions.erase(function);
    return Number(true);
  }

  void MarkClosing() { closing = true; }

  void Close() {
    MarkClosing();
    std::lock_guard lock(mutex);
    functions.clear();
  }

  const std::shared_ptr<DeviceState> device;

 private:
  Reply Claim(uint8_t number, uint8_t configuration) {
    const auto active = ReadActiveConfiguration(device->path);
    if (!device->valid || closing) return {Status::invalid};
    if (!active || !*active || *active != configuration) return Number(false);
    for (auto& function : functions) {
      if (!device->valid || closing) return {Status::invalid};
      if (function->configuration != configuration) continue;
      if (function->Acquire(number)) {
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
      auto function = OpenFunction(candidate, configuration);
      const bool found = function && function->Acquire(number);
      if (!device->valid || closing) return {Status::invalid};
      if (!found) continue;
      function->claimed.set(number);
      functions.push_back(std::make_unique<Function>(std::move(*function)));
      return Number(true);
    }
    return Number(false);
  }

  std::atomic<bool> closing{false};
  std::mutex mutex;
  // Indirection keeps the file/WinUSB destruction order on vector erase.
  std::vector<std::unique_ptr<Function>> functions;
};

struct UsbSession::AsyncCall {
  std::shared_ptr<UsbSession> session;
  int64_t request;
  Operation op;
  int64_t subject;
  int64_t related;
  int32_t a, b;
};

UsbSession::UsbSession(std::shared_ptr<UsbSession> previous)
    : previous_(std::move(previous)),
      notification_work_(CreateThreadpoolWork(RunNotifications, this, nullptr)),
      stop_work_(CreateThreadpoolWork(RunStop, this, nullptr)) {
  if (!notification_work_ || !stop_work_) {
    throw std::runtime_error("Could not allocate Windows USB thread pool work");
  }
}

UsbSession::~UsbSession() { Stop(); }

Status UsbSession::Bind(int64_t request, int64_t port) {
  std::lock_guard lock(mutex_);
  if (stopped_ || port_ || !port) return Status::invalid;
  const auto status = QueueLocked(request, Operation::bind, 0, 0, 0, 0);
  if (status == Status::ok) port_ = port;
  return status;
}

Status UsbSession::Submit(int64_t request, Operation op, int64_t subject,
                          int64_t related, int32_t a, int32_t b) {
  switch (op) {
    case Operation::list:
    case Operation::claim:
    case Operation::release:
    case Operation::set_alternate:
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
  const auto status = QueueLocked(request, op, subject, related, a, b);
  if (status == Status::ok && op == Operation::close) {
    const auto entry = connections_.find(subject);
    if (entry != connections_.end()) entry->second->MarkClosing();
  }
  return status;
}

Status UsbSession::QueueLocked(int64_t request, Operation op, int64_t subject,
                               int64_t related, int32_t a, int32_t b) {
  auto* call = new AsyncCall{shared_from_this(), request, op, subject, related, a, b};
  if (!TrySubmitThreadpoolCallback(RunCall, call, nullptr)) {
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
    reply = call->op == Operation::bind
        ? session.Start()
        : session.Call(call->op, call->subject, call->related,
                       call->a, call->b, 0, 0);
  } catch (const std::exception& error) {
    reply = {Status::native_error};
    try {
      reply = Error(error.what());
    } catch (...) {
    }
  } catch (...) {
    reply = {Status::native_error};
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
  if (CM_Register_Notification(&filter, this, Notification,
                               &device_notification_) != CR_SUCCESS) {
    return Error("Could not register Windows USB device notifications");
  }
  filter.u.DeviceInterface.ClassGuid = kUsbHub;
  if (CM_Register_Notification(&filter, this, Notification,
                               &hub_notification_) != CR_SUCCESS) {
    return Error("Could not register Windows USB hub notifications");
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
  if (device_notification_) {
    CM_Unregister_Notification(std::exchange(device_notification_, nullptr));
  }
  if (hub_notification_) {
    CM_Unregister_Notification(std::exchange(hub_notification_, nullptr));
  }
  for (;;) {
    int64_t id;
    std::shared_ptr<Connection> connection;
    {
      std::lock_guard lock(mutex_);
      const auto entry = connections_.begin();
      if (entry == connections_.end()) break;
      id = entry->first;
      connection = entry->second;
    }
    Close(id, connection);
  }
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
  for (;;) {
    int64_t id;
    std::shared_ptr<Connection> connection;
    {
      std::lock_guard lock(mutex_);
      const auto entry = std::find_if(connections_.begin(), connections_.end(),
          [&device](const auto& item) { return item.second->device == device; });
      if (entry == connections_.end()) {
        Emit(static_cast<int>(Message::detached), *device);
        return;
      }
      id = entry->first;
      connection = entry->second;
    }
    Close(id, connection);
  }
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
  connections_.emplace(connection_id, std::make_shared<Connection>(entry->second));
  return Number(connection_id);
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
  if (op == Operation::claim || op == Operation::release ||
      op == Operation::set_alternate || op == Operation::close ||
      op == Operation::serial || op == Operation::raw) {
    std::shared_ptr<Connection> connection;
    {
      std::lock_guard lock(mutex_);
      const auto entry = connections_.find(subject);
      if (entry == connections_.end() || stopped_) {
        return op == Operation::close ? Reply{} : Reply{Status::invalid};
      }
      connection = entry->second;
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
  if (!descriptors) return Error("USB device descriptor unavailable");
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
      return Error("Unknown USB Windows operation");
  }
}

}  // namespace usb_host_proxy
