#include "include/usb_host_proxy/usb_host_proxy_plugin_c_api.h"

#include <flutter/encodable_value.h>
#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <flutter/standard_method_codec.h>

#include <cstring>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

#include "dart_api_dl.h"
#include "usb_session.h"

namespace usb_host_proxy {
namespace {

std::mutex sessions_mutex;
std::unordered_map<uint64_t, std::shared_ptr<UsbSession>> sessions;
int64_t next_session = 1;

std::shared_ptr<UsbSession> FindSession(uint64_t id) {
  std::lock_guard lock(sessions_mutex);
  const auto entry = sessions.find(id);
  return entry == sessions.end() ? nullptr : entry->second;
}

std::shared_ptr<UsbSession> TakeSession(uint64_t id) {
  std::lock_guard lock(sessions_mutex);
  auto entry = sessions.extract(id);
  return entry.empty() ? nullptr : std::move(entry.mapped());
}

class Plugin : public flutter::Plugin {
 public:
  explicit Plugin(flutter::BinaryMessenger* messenger)
      : channel_(messenger, "usb_host_proxy/windows",
                 &flutter::StandardMethodCodec::GetInstance()) {
    channel_.SetMethodCallHandler([this](const auto& call, auto result) {
      if (call.method_name() != "getSession") {
        result->NotImplemented();
        return;
      }
      try {
        // A fresh root isolate (including after hot restart) retires any
        // resources left by the previous isolate on this engine.
        EndSession(true);
        auto session = std::make_shared<UsbSession>(session_);
        {
          std::lock_guard lock(sessions_mutex);
          const auto id = next_session++;
          sessions.emplace(id, session);
          session_id_ = id;
          session_ = std::move(session);
        }
        result->Success(flutter::EncodableValue(session_id_));
      } catch (const std::exception& error) {
        const auto code = Win32ErrorCode(error);
        if (code) {
          result->Error("usb_session", error.what(),
                        flutter::EncodableValue(static_cast<int64_t>(code)));
        } else {
          result->Error("usb_session", error.what());
        }
      }
    });
  }

  ~Plugin() override {
    channel_.SetMethodCallHandler(nullptr);
    EndSession(false);
  }

 private:
  void EndSession(bool notify) {
    if (!session_id_) return;
    TakeSession(std::exchange(session_id_, 0));
    session_->End(notify);
  }

  flutter::MethodChannel<flutter::EncodableValue> channel_;
  int64_t session_id_ = 0;
  std::shared_ptr<UsbSession> session_;
};

struct FfiReply {
  int32_t status;
  int32_t length;
  int64_t value;
  const uint8_t* data;
  const char* error_source;
  int32_t error_source_length;
};

struct OwnedReply : FfiReply {
  void Set(Reply reply) {
    if (reply.data.size() > std::numeric_limits<int32_t>::max()) {
      throw std::length_error("Windows USB result is too large");
    }
    status = static_cast<int32_t>(reply.status);
    length = static_cast<int32_t>(reply.data.size());
    value = reply.value;
    buffer = std::move(reply.data);
    data = buffer.data();
    error_source = reply.error_source;
    error_source_length = error_source ? static_cast<int32_t>(std::strlen(error_source)) : 0;
  }

  std::vector<uint8_t> buffer;
};

bool IsImmediate(Operation op) {
  switch (op) {
    case Operation::device_int:
    case Operation::device_string:
    case Operation::configuration_int:
    case Operation::configuration_name:
    case Operation::interface_int:
    case Operation::interface_name:
    case Operation::endpoint_int:
    case Operation::open:
    case Operation::winusb_supported:
    case Operation::interface_position:
    case Operation::connection_active:
      return true;
    default:
      return false;
  }
}

// Submissions return a status or a negated Win32 error if scheduling failed.
int64_t SubmissionValue(Status status, DWORD code) {
  return code ? -static_cast<int64_t>(code) : static_cast<int64_t>(status);
}

}  // namespace
}  // namespace usb_host_proxy

void UsbHostProxyPluginCApiRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar) {
  auto* windows = flutter::PluginRegistrarManager::GetInstance()
                      ->GetRegistrar<flutter::PluginRegistrarWindows>(registrar);
  windows->AddPlugin(std::make_unique<usb_host_proxy::Plugin>(windows->messenger()));
}

extern "C" USB_HOST_PROXY_EXPORT int64_t usb_host_proxy_bind(
    uint64_t id, void* dart_api, int64_t port, int64_t request) noexcept {
  using namespace usb_host_proxy;
  try {
    const auto session = FindSession(id);
    if (!session) return static_cast<int64_t>(Status::invalid);
    static std::once_flag initialized;
    static bool dart_ready = false;
    std::call_once(initialized, [dart_api] {
      dart_ready = Dart_InitializeApiDL(dart_api) == 0;
    });
    if (!dart_ready) return static_cast<int64_t>(Status::native_error);
    DWORD code = ERROR_SUCCESS;
    const auto status = session->Bind(request, port, &code);
    return SubmissionValue(status, code);
  } catch (...) {
  }
  return static_cast<int64_t>(Status::native_error);
}

extern "C" USB_HOST_PROXY_EXPORT int64_t usb_host_proxy_submit(
    uint64_t id, int64_t request, int32_t op, int64_t subject, int64_t related,
    int32_t a, int32_t b) noexcept {
  using namespace usb_host_proxy;
  try {
    const auto session = FindSession(id);
    DWORD code = ERROR_SUCCESS;
    const auto status = session
        ? session->Submit(request, static_cast<Operation>(op),
                          subject, related, a, b, &code)
        : Status::invalid;
    return SubmissionValue(status, code);
  } catch (...) {
    return static_cast<int64_t>(Status::native_error);
  }
}

extern "C" USB_HOST_PROXY_EXPORT usb_host_proxy::FfiReply* usb_host_proxy_call(
    uint64_t id, int32_t op, int64_t subject,
    int32_t a, int32_t b, int32_t c, int32_t d) noexcept {
  using namespace usb_host_proxy;
  try {
    auto result = std::make_unique<OwnedReply>();
    try {
      const auto session = FindSession(id);
      const auto operation = static_cast<Operation>(op);
      if (!IsImmediate(operation)) {
        throw std::logic_error("Windows USB operation requires asynchronous dispatch");
      }
      result->Set(session ? session->Call(operation, subject, 0, a, b, c, d)
                          : Reply{operation == Operation::connection_active
                                      ? Status::ok : Status::invalid});
    } catch (const std::exception& error) {
      result->Set(ExceptionReply(error, "usb_host_proxy_call"));
    }
    return result.release();
  } catch (...) {
    return nullptr;
  }
}

extern "C" USB_HOST_PROXY_EXPORT uint8_t* usb_host_proxy_allocate_buffer(
    uint32_t length) noexcept {
  try {
    return new uint8_t[length];
  } catch (...) {
    return nullptr;
  }
}

extern "C" USB_HOST_PROXY_EXPORT void usb_host_proxy_free_buffer(
    uint8_t* buffer) noexcept {
  delete[] buffer;
}

// Own the staging buffer even on session lookup or scheduling failure.
extern "C" USB_HOST_PROXY_EXPORT int64_t usb_host_proxy_submit_io(
    uint64_t id, int64_t request, int32_t op, int64_t connection, int64_t device,
    int32_t configuration, int32_t interface_index, int32_t endpoint,
    uint64_t value, int64_t timeout, uint32_t length, uint8_t* buffer) noexcept {
  using namespace usb_host_proxy;
  IoArguments arguments{device, configuration, interface_index, endpoint,
                        value, timeout, length,
                        std::unique_ptr<uint8_t[]>(buffer)};
  try {
    const auto session = FindSession(id);
    DWORD code = ERROR_SUCCESS;
    const auto status = session
        ? session->SubmitIo(request, static_cast<Operation>(op), connection,
                            std::move(arguments), &code)
        : Status::invalid;
    return SubmissionValue(status, code);
  } catch (...) {
    return static_cast<int64_t>(Status::native_error);
  }
}

extern "C" USB_HOST_PROXY_EXPORT void usb_host_proxy_end(void* token) noexcept {
  try {
    // Dart's native finalizer must not call back into the VM.
    if (auto session = usb_host_proxy::TakeSession(reinterpret_cast<uintptr_t>(token))) {
      session->End(false);
    }
  } catch (...) {
  }
}

extern "C" USB_HOST_PROXY_EXPORT void usb_host_proxy_free(
    usb_host_proxy::FfiReply* reply) noexcept {
  delete static_cast<usb_host_proxy::OwnedReply*>(reply);
}
