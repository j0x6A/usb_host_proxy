import 'dart:typed_data';

import 'usb_configuration.dart';
import 'usb_endpoint.dart';
import 'usb_exception.dart';
import 'usb_interface.dart';
import 'usb_request.dart';

/// A connection returned by `UsbManager.openDevice`.
///
/// Android implements management, information and transfers through JNI.
/// On Windows a logical connection opens its WinUSB functions as interfaces
/// are claimed. It uses those handles for transfers, requests, descriptor
/// reads, pipe operations and power policies.
/// New implemented operations on a closed or detached connection report
/// [UsbErrorType.state].
/// Results already completed by Java are preserved even if their
/// Dart delivery occurs after detach. Unsupported members report
/// [UsbErrorType.unsupported].
///
/// Transfers and connection changes use the session's shared
/// workers without FIFO ordering. Await results before submitting dependent
/// operations. Android forwards the native interface and configuration
/// descriptors to the framework, which decides the result. Windows requires
/// interface views from the same device attachment and engine session.
abstract class UsbDeviceConnection {
  // Android USB host API.

  /// Returns the borrowed Android file descriptor owned by this connection.
  /// Failure to obtain a descriptor throws [UsbException].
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
  /// permission or framework failures report [UsbException].
  Future<String?> getSerial();

  /// Claims [intf] before transferring on its non-control endpoints.
  /// Android decides whether the claim is allowed, including repeated calls.
  /// Android receives [force] unchanged. A failed claim throws [UsbException].
  /// On Windows the corresponding WinUSB function is opened as needed. Passing
  /// `force: true` reports [UsbErrorType.unsupported]. An inactive configuration
  /// reports [UsbErrorType.state]. A Win32 probe diagnostic describes a step in
  /// the search for a suitable function.
  Future<void> claimInterface(UsbInterface intf, {bool force = false});

  /// Releases this connection's interface claim according to OS access rules.
  /// Forwarded to Android even without a previous claim. A failed release
  /// throws [UsbException].
  /// Windows cancels and drains pending I/O for the interface before release.
  /// The last release drains and closes the function. An absent Windows claim
  /// reports [UsbErrorType.state].
  Future<void> releaseInterface(UsbInterface intf);

  /// Selects the interface's alternate setting.
  /// Forwarded to Android without requiring a recorded claim or caching the
  /// selected setting. A failed selection throws [UsbException].
  /// Windows requires a prior successful claim of this interface number and
  /// reports [UsbErrorType.state] without one.
  Future<void> setInterface(UsbInterface intf);

  /// Selects the configuration and throws [UsbException] on failure.
  /// Forwarded to Android independently of previous claim/release results.
  Future<void> setConfiguration(UsbConfiguration configuration);

  /// Transfers a slice in the endpoint's direction. Windows supports bulk and
  /// interrupt endpoints through this method.
  ///
  /// [offset] is relative to the supplied view. Omitting [length] selects its
  /// remainder. A null [buffer] denotes a zero-length transfer at offset zero.
  /// OUT copies the slice at submission. For IN, a non-empty slice must be
  /// writable. A positive result writes only that many bytes before completion.
  /// Zero and shorter counts are valid. A failed transfer throws [UsbException].
  /// For IN, available partial bytes are copied before reporting the failure.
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
  /// Supplying [winUsbInterface] on Android reports [UsbErrorType.unsupported].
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
  /// transfers queued and reports [UsbErrorType.timeout]. The result is the
  /// original request object with its completion and IN bytes updated. Read
  /// [UsbRequest.transferredLength] to get its count or detected transfer failure.
  /// On Android, a zero timeout calls the framework once if an outstanding
  /// transfer is unreserved. A positive timeout includes waiting for a
  /// reservation, then passes the remaining budget to Android. A native null
  /// reports a wait failure. On Windows, zero polls the completion queue.
  Future<UsbRequest> requestWait({int? timeout});

  /// Closes the connection.
  ///
  /// Android close is idempotent. Scheduling it rejects work that has not
  /// passed its final lifecycle check under shared native access.
  /// Close wakes request waiters waiting for a reservation with [UsbErrorType.state]
  /// and attempts to cancel outstanding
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
  /// [UsbException]. On Android this reports [UsbErrorType.unsupported].
  Future<int> getCurrentAlternateSetting(UsbInterface intf);

  /// Reads the WinUSB descriptor identified by [type] and [index].
  ///
  /// Device and configuration descriptors use the function's primary handle.
  /// For those types, [intf] can be a claimed interface or the primary interface
  /// of a function kept open by an associated claim. Other types use the handle
  /// for the claimed [intf]. [languageId] selects the language for string
  /// descriptors. [length] is the buffer capacity in bytes.
  ///
  /// Returns the bytes reported by WinUSB and throws [UsbException] on failure.
  /// If WinUSB reports an insufficient buffer, the exception has [UsbErrorType.range].
  /// On Android this reports [UsbErrorType.unsupported].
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
  /// Throws [UsbException] on failure. On Android this reports [UsbErrorType.unsupported].
  Future<Uint8List> getPowerPolicy(UsbInterface intf, int policyType);

  /// Sets a power policy on the WinUSB function that owns [intf].
  ///
  /// Uses the same interface selection and byte encoding as [getPowerPolicy].
  /// WinUSB receives [policyType] and [value] and determines whether to accept
  /// them. Throws [UsbException] on failure. On Android this reports
  /// [UsbErrorType.unsupported].
  Future<void> setPowerPolicy(
    UsbInterface intf,
    int policyType,
    Uint8List value,
  );

  // Windows USB pipe operations.

  /// Clears the pipe stall and resets its data toggle.
  /// On Android this reports [UsbErrorType.unsupported].
  Future<void> resetPipe(UsbInterface intf, UsbEndpoint endpoint);

  /// Aborts all pending transfers on the interface's endpoint pipe.
  /// On Android this reports [UsbErrorType.unsupported].
  Future<void> abortPipe(UsbInterface intf, UsbEndpoint endpoint);

  /// Discards data cached for the interface's endpoint pipe.
  /// On Android this reports [UsbErrorType.unsupported].
  Future<void> flushPipe(UsbInterface intf, UsbEndpoint endpoint);

  /// Sets a WinUSB pipe policy and throws [UsbException] on failure.
  ///
  /// [intf] selects the WinUSB context. A null [endpoint] selects the default
  /// control pipe (EP0, `PipeID = 0`). A supplied endpoint uses its full
  /// address, including direction. WinUSB determines which policies apply to
  /// the selected pipe. On Android this reports [UsbErrorType.unsupported].
  Future<void> setPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
    Uint8List value,
  );

  /// Returns a WinUSB pipe policy value and throws [UsbException] on failure.
  ///
  /// A null [endpoint] selects the default control pipe (EP0, `PipeID = 0`).
  /// See [setPipePolicy] for how [intf] and [endpoint] select the pipe.
  /// On Android this reports [UsbErrorType.unsupported].
  Future<Uint8List> getPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
  );
}
