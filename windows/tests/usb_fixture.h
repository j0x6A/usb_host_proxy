#ifndef USB_HOST_PROXY_TESTS_USB_FIXTURE_H_
#define USB_HOST_PROXY_TESTS_USB_FIXTURE_H_

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace usb_fixture {

inline constexpr wchar_t kDevicePath[] = L"\\\\?\\usb#physical";
inline constexpr wchar_t kOtherDevicePath[] = L"\\\\?\\usb#other-device";
inline constexpr wchar_t kUnavailablePath[] = L"\\\\?\\usb#no-snapshot";
inline constexpr DWORD kAlternateFailure = 0xe0000225;

extern std::wstring function_path, second_function_path, other_function_path;
extern std::optional<uint8_t> active_configuration;
extern std::atomic<int> opened_functions, frees, bindings_checked;
extern int last_alternate;
extern std::promise<void>* alternate_entered;
extern std::shared_future<void> alternate_resume;
extern std::promise<void>* descriptor_entered;
extern std::shared_future<void> descriptor_resume;
extern std::promise<void>* unavailable_entered;
extern std::shared_future<void> unavailable_resume;

enum class Snapshot { regular, partial, complete };
extern std::atomic<Snapshot> snapshot;
void SetPresent(std::vector<std::wstring> paths);
void Notify(const std::wstring& path, bool removal);
extern bool reject_hub_registration;
void AwaitNotificationCleanup();
void CheckNoRegistrations();
void Check(bool condition, const char* message);

class FixturePipe {
 public:
  FixturePipe(std::wstring& path, const wchar_t* name, DWORD primary);
  ~FixturePipe();
  FixturePipe(const FixturePipe&) = delete;
  FixturePipe& operator=(const FixturePipe&) = delete;

  void Connect() const;
  void Write(uint8_t byte) const;

 private:
  HANDLE server_;
};

extern std::atomic<int> alternate_reads;
extern std::atomic<DWORD> alternate_error;
enum class ReadMode { inline_result, pending, refused, failed_completion };
extern std::atomic<ReadMode> read_mode;
extern std::atomic<UCHAR> last_pipe;
extern std::atomic<int> last_control_handle;
extern std::vector<uint8_t> last_write;

enum class PipeOperation { reset, abort, flush };
bool TakePipeCall(PipeOperation operation, int interface_number, UCHAR address);

void AwaitReads(UCHAR pipe, std::ptrdiff_t count);

}  // namespace usb_fixture

#endif
