import 'dart:async';
import 'dart:typed_data';

import 'usb_configuration.dart';
import 'usb_endpoint.dart';
import 'usb_interface.dart';
import 'usb_request.dart';

/// A connection returned by `UsbManager.openDevice`.
///
/// Android implements management, information and transfers through JNI.
/// On Windows a logical connection opens its WinUSB functions as interfaces
/// are claimed. It uses those handles for transfers, requests, descriptor
/// reads, pipe operations and power policies.
/// New implemented operations on a closed or detached connection throw Java's
/// `IllegalStateException` as `JThrowable` on Android and [StateError] on Windows.
/// Results already completed by Java are preserved even if their
/// Dart delivery occurs after detach. Unsupported members always fail with
/// [UnsupportedError].
///
/// Transfers and connection changes use the session's shared
/// workers without FIFO ordering. Await results before submitting dependent
/// operations. Android forwards the native interface and configuration
/// descriptors to the framework, which decides the result. Windows requires
/// interface views from the same device attachment and engine session.
abstract class UsbDeviceConnection {
  // Android USB host API.

  /// Returns the borrowed Android file descriptor owned by this connection.
  ///
  /// Leave closing the descriptor to the connection. Explicit close, device
  /// detach, or engine shutdown can close it before the caller uses it or calls
  /// `dup`. The OS can reuse the number after close. The caller owns and closes
  /// any descriptor it successfully duplicates.
  ///
  /// The original descriptor and any `dup` copies share one usbfs completion
  /// queue. Concurrent [UsbRequest] transfers and native asynchronous USB I/O
  /// (such as libusb) require separate opens, each with its own queue.
  Future<int> getFileDescriptor();

  /// Returns the raw USB descriptors.
  /// Android's null result is preserved; returned bytes are copied into Dart
  /// memory. Reading does not issue an additional control transfer here.
  /// Windows returns the device descriptor followed by configuration descriptors,
  /// or null if that sequence is unavailable. It can read them before an
  /// interface claim.
  Future<Uint8List?> getRawDescriptors();

  /// Returns the device serial string.
  ///
  /// Android reads it on a session worker. Native null is preserved;
  /// permission or framework failures remain errors.
  Future<String?> getSerial();

  /// Claims [intf] before transferring on its non-control endpoints.
  /// Android decides whether the claim is allowed, including repeated calls.
  /// [force] is forwarded unchanged, not a guarantee of success. Native booleans
  /// and Java exceptions are preserved.
  /// On Windows the corresponding WinUSB function is opened as needed. Passing
  /// `force: true` throws [UnsupportedError].
  Future<bool> claimInterface(UsbInterface intf, {bool force = false});

  /// Releases this connection's interface claim according to OS access rules.
  /// Forwarded to Android even without a previous claim. The native boolean is
  /// returned unchanged; exceptions remain errors, never synthetic false results.
  /// There is no local claim history or release-specific admission barrier.
  /// Windows cancels and drains pending I/O for the interface before release.
  /// The last release drains and closes the function.
  Future<bool> releaseInterface(UsbInterface intf);

  /// Selects the interface's alternate setting.
  /// Forwarded to Android without requiring a recorded claim or caching the
  /// selected setting. Returns the native boolean and preserves exceptions.
  /// Windows requires a prior successful claim of this interface number and
  /// throws [StateError] without one.
  Future<bool> setInterface(UsbInterface intf);

  /// Selects the configuration; returns whether the OS accepted selection.
  /// Forwarded to Android independently of previous claim/release results.
  /// Exceptions remain errors; no local interface ownership rules are applied.
  Future<bool> setConfiguration(UsbConfiguration configuration);

  /// Transfers a slice in the endpoint's direction. Windows supports bulk and
  /// interrupt endpoints through this method.
  ///
  /// [offset] is relative to the supplied view. Omitting [length] selects its
  /// remainder. A null [buffer] denotes a zero-length transfer at offset zero.
  /// OUT copies the slice at submission. For IN, a non-empty slice must be
  /// writable. A positive result writes only that many bytes before completion.
  /// The result can be shorter than [length]. Zero and negative results leave
  /// the caller's buffer untouched. Windows returns -1 on native failure.
  /// [timeout] is in milliseconds. On Android, zero permits an indefinite wait
  /// and can delay [close] until Android returns. On Windows, zero applies only
  /// the native pipe policy. A positive value also requests cancellation of
  /// this transfer when its deadline expires.
  Future<int> bulkTransfer(
    UsbEndpoint endpoint,
    Uint8List? buffer, {
    int offset = 0,
    int? length,
    int timeout = 0,
  });

  /// Transfers a data slice using a setup packet on the default control pipe.
  ///
  /// The direction bit in [requestType] selects IN or OUT. [buffer], [offset],
  /// [length], [timeout] and the returned byte count follow [bulkTransfer].
  /// Pass null for a setup packet with no data stage.
  /// Supplying [winUsbInterface] on Android throws [UnsupportedError].
  /// On Windows it selects the WinUSB interface or function. Without it, the
  /// request's interface or endpoint recipient selects a claimed context.
  /// Device and other recipients use the primary handle of the sole open
  /// function unless a function is selected explicitly. WinUSB requires an
  /// open function and limits the data stage to 4 KiB.
  Future<int> controlTransfer(
    int requestType,
    int request,
    int value,
    int index,
    Uint8List? buffer, {
    int offset = 0,
    int? length,
    int timeout = 0,
    UsbInterface? winUsbInterface,
  });

  /// Waits for a completed request queued on any endpoint of this connection.
  ///
  /// [timeout] is in milliseconds. Null waits indefinitely. A timeout leaves
  /// transfers queued. A successful result is the original request object with
  /// its length and IN bytes updated.
  /// On Android, a zero timeout calls the framework once if an outstanding
  /// transfer is unreserved. A positive timeout includes waiting for a
  /// reservation, then passes the remaining budget to Android. A null result
  /// indicates a native wait error. A timeout throws Java's `TimeoutException`
  /// as `JThrowable`.
  /// On Windows, zero polls the completion queue. Expiry throws [TimeoutException].
  /// A failed or canceled I/O completion returns its request, with a null length.
  Future<UsbRequest?> requestWait({int? timeout});

  /// Closes the connection.
  ///
  /// Android close is idempotent. Scheduling it rejects work that has not
  /// passed its final lifecycle check under shared native access.
  /// Close wakes request waiters waiting for a reservation with Java's
  /// `IllegalStateException` as `JThrowable` and attempts to cancel outstanding
  /// requests before waiting for admitted native calls to return.
  /// A bulk or control transfer with timeout zero can
  /// still keep close pending indefinitely. Close receives available leftover
  /// completions before releasing the native connection.
  /// This releases the plugin's references. Some Android implementations may
  /// retain framework references for requests that could not be received.
  /// Calls native close once, without separate per-interface release calls;
  /// Android/kernel own resource teardown. Even if native close
  /// throws, this connection is permanently unusable; that error is reported
  /// to the callers awaiting that attempt. Later close calls remain safe.
  /// Detaching the device or ending the engine session also closes it.
  /// Java initiates device/session cleanup even without Dart listeners. The
  /// retained JNI view can remain until GC after Java clears its native connection;
  /// a detach notification does not mean native close has already finished.
  /// Workers check admission when they run. Admitted calls may run concurrently.
  /// Close does not wait for Dart callback delivery. JNI finalization does not
  /// close the connection.
  ///
  /// On Windows, close cancels and drains pending I/O before freeing connection
  /// handles, fails waiting calls to [requestWait], and discards unreceived
  /// completions. Repeated close is safe.
  Future<void> close();

  /// Returns the active alternate setting of [intf] in WinUSB.
  ///
  /// This queries the claimed interface. `UsbInterface.getAlternateSetting()`
  /// describes the supplied descriptor. A WinUSB query failure throws
  /// `UsbException`. On Android this throws
  /// [UnsupportedError].
  Future<int> getCurrentAlternateSetting(UsbInterface intf);

  /// Reads the WinUSB descriptor identified by [type] and [index].
  ///
  /// Device and configuration descriptors use the function's primary handle.
  /// For those types, [intf] can be a claimed interface or the primary interface
  /// of a function kept open by an associated claim. Other types use the handle
  /// for the claimed [intf]. [languageId] selects the language for string
  /// descriptors. [length] is the buffer capacity in bytes.
  ///
  /// Returns the bytes reported by WinUSB and throws `UsbException` on native
  /// failure. Throws [UnsupportedError] on Android.
  Future<Uint8List> getDescriptor(
    UsbInterface intf,
    int type,
    int index, {
    int languageId = 0,
    required int length,
  });

  /// Reads a power policy from the WinUSB function that owns [intf].
  ///
  /// [intf] can be a claimed interface or the primary interface of a function
  /// kept open by an associated claim. The call uses that function's primary
  /// handle. `UsbConstants.AUTO_SUSPEND` uses one byte, with zero meaning
  /// disabled. `UsbConstants.SUSPEND_DELAY` uses a little-endian unsigned
  /// 32-bit value in milliseconds.
  ///
  /// Throws `UsbException` on native failure and [UnsupportedError] on Android.
  Future<Uint8List> getPowerPolicy(UsbInterface intf, int policyType);

  /// Sets a power policy on the WinUSB function that owns [intf].
  ///
  /// Uses the same interface selection and byte encoding as [getPowerPolicy].
  /// WinUSB receives [policyType] and [value] and determines whether to accept
  /// them. Returns `true` on native success and `false` on native failure.
  /// Throws [UnsupportedError] on Android.
  Future<bool> setPowerPolicy(
    UsbInterface intf,
    int policyType,
    Uint8List value,
  );

  // Windows USB pipe operations.

  /// Clears the pipe stall and resets its data toggle; returns success.
  /// On Android this throws [UnsupportedError].
  Future<bool> resetPipe(UsbInterface intf, UsbEndpoint endpoint);

  /// Aborts all pending transfers on the interface's endpoint pipe.
  /// On Android this throws [UnsupportedError].
  Future<bool> abortPipe(UsbInterface intf, UsbEndpoint endpoint);

  /// Discards data cached for the interface's endpoint pipe; returns success.
  /// On Android this throws [UnsupportedError].
  Future<bool> flushPipe(UsbInterface intf, UsbEndpoint endpoint);

  /// Sets a WinUSB pipe policy and returns whether the OS accepted it.
  ///
  /// [intf] selects the WinUSB context. A null [endpoint] selects the default
  /// control pipe (EP0, `PipeID = 0`). A supplied endpoint uses its full
  /// address, including direction. WinUSB determines which policies apply to
  /// the selected pipe. On Android this throws [UnsupportedError].
  Future<bool> setPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
    Uint8List value,
  );

  /// Returns a WinUSB pipe policy value, or null if unavailable.
  ///
  /// A null [endpoint] selects the default control pipe (EP0, `PipeID = 0`).
  /// See [setPipePolicy] for how [intf] and [endpoint] select the pipe.
  /// On Android this throws [UnsupportedError].
  Future<Uint8List?> getPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
  );
}
