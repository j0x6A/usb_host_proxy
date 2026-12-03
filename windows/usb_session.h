#ifndef USB_HOST_PROXY_USB_SESSION_H_
#define USB_HOST_PROXY_USB_SESSION_H_

#include <windows.h>
#include <cfgmgr32.h>

#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "usb_discovery.h"

namespace usb_host_proxy {

enum class Status : int32_t {
  ok, invalid, foreign, range, preclaim, absent, native_error,
  argument, timeout, internal_error,
};

// Operation numbers shared with the Windows Dart adapter.
enum class Operation : int32_t {
  bind = 0,
  list = 1,
  device_int = 2,
  device_string = 3,
  configuration_int = 4,
  configuration_name = 5,
  interface_int = 6,
  interface_name = 7,
  endpoint_int = 8,
  open = 9,
  claim = 10,
  release = 11,
  set_alternate = 12,
  close = 13,
  serial = 14,
  raw = 15,
  winusb_supported = 16,
  interface_position = 17,
  device_serial = 18,
  get_alternate = 19,
  connection_active = 20,
  transfer = 21,
  control = 22,
  queue = 23,
  cancel = 24,
  request_wait = 25,
  reset_pipe = 26,
  abort_pipe = 27,
  flush_pipe = 28,
  get_pipe_policy = 29,
  set_pipe_policy = 30,
  get_descriptor = 31,
  get_power_policy = 32,
  set_power_policy = 33,
};

struct Reply {
  Status status = Status::ok;
  // For native_error replies, value is the diagnostic identified by error_source.
  int64_t value = 0;
  std::vector<uint8_t> data;
  const char* error_source = nullptr;
  // Extra diagnostics for asynchronous replies that retain their native result.
  std::optional<DWORD> win32_error = std::nullopt;
  int64_t transferred = -1;
};

DWORD Win32ErrorCode(const std::exception& error) noexcept;
Reply ExceptionReply(const std::exception& error, const char* boundary);

// Descriptor coordinates are ordinals. value carries USB setup fields, a
// policy ID or a submission token. For get_descriptor, the low word is
// wValue (type and index) and the next word is the language ID.
struct IoArguments {
  int64_t device;
  int32_t configuration, interface_index, endpoint;
  uint64_t value;
  int64_t timeout;
  uint32_t length;
  std::unique_ptr<uint8_t[]> buffer;
};

class UsbSession : public std::enable_shared_from_this<UsbSession> {
 public:
  explicit UsbSession(std::shared_ptr<UsbSession> previous = nullptr);
  ~UsbSession();

  // Bind, Submit, SubmitIo and End require a shared owner for scheduled work.
  // A rejected thread pool submission fills the optional Win32 error output.
  Status Bind(int64_t request, int64_t port, DWORD* win32_error = nullptr);
  Status Submit(int64_t request, Operation op, int64_t subject, int64_t related,
                int32_t a, int32_t b, DWORD* win32_error = nullptr);
  Status SubmitIo(int64_t request, Operation op, int64_t connection,
                  IoArguments arguments, DWORD* win32_error = nullptr);
  void End(bool notify);
  void Stop();
  Reply Call(Operation op, int64_t subject, int64_t related,
             int32_t a, int32_t b, int32_t c, int32_t d);

  void Retire(const std::wstring& path);

 private:
  struct DeviceState;
  struct Connection;
  struct AsyncCall;
  struct Edge {
    std::wstring path;
    bool removal;
  };
  struct CloseWork {
    void operator()(PTP_WORK work) const noexcept { CloseThreadpoolWork(work); }
  };

  static DWORD CALLBACK Notification(HCMNOTIFICATION, void* context,
      CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA data, DWORD size) noexcept;
  static void CALLBACK RunNotifications(PTP_CALLBACK_INSTANCE instance,
      void* context, PTP_WORK) noexcept;
  static void CALLBACK RunCall(PTP_CALLBACK_INSTANCE instance, void* context) noexcept;
  static void CALLBACK RunStop(PTP_CALLBACK_INSTANCE instance,
      void* context, PTP_WORK) noexcept;
  Status QueueLocked(int64_t request, Operation op, int64_t subject,
                     int64_t related, int32_t a, int32_t b,
                     DWORD* win32_error,
                     std::optional<IoArguments> io = std::nullopt);
  std::shared_ptr<Connection> FindConnection(int64_t id);
  Reply Start();
  void InvalidateLocked(bool notify);
  bool Complete(const AsyncCall& call, const Reply& reply);
  void ScheduleNotificationsLocked();
  void DrainNotifications();
  bool PendingRemovalLocked(const std::wstring& path) const;
  void Observe(std::wstring path, bool notify);
  void Emit(int kind, const DeviceState& device);
  void BeginClosingConnections(const DeviceState* device);
  void FinishClosingConnections(const DeviceState* device);
  void Close(int64_t id, const std::shared_ptr<Connection>& connection);
  void RefreshDevices();
  Reply Open(int64_t id);
  Reply List();
  Reply ListLocked() const;

  std::mutex startup_mutex_;
  std::shared_ptr<UsbSession> previous_;
  HCMNOTIFICATION device_notification_ = nullptr;
  HCMNOTIFICATION hub_notification_ = nullptr;
  std::unique_ptr<TP_WORK, CloseWork> notification_work_;
  std::unique_ptr<TP_WORK, CloseWork> stop_work_;

  std::mutex topology_mutex_;
  std::mutex mutex_;
  std::shared_ptr<UsbSession> retiring_;
  bool stopped_ = false;
  bool bound_ = false;
  bool notification_scheduled_ = false;
  int64_t port_ = 0;
  int64_t next_id_ = 1;
  std::deque<Edge> edges_;
  std::unordered_map<int64_t, std::shared_ptr<DeviceState>> devices_;
  std::unordered_map<int64_t, std::shared_ptr<Connection>> connections_;
};

}  // namespace usb_host_proxy

#endif  // USB_HOST_PROXY_USB_SESSION_H_
