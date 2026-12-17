## 0.7.3

- Consolidate Windows session binding, device events and pending operations in
  `WindowsUsb`. Managers in the root isolate share one binding attempt.
- Resolve `usb_host_proxy_end` before requesting a Windows session and call it
  explicitly if binding fails. Keep the native finalizer active during binding
  and for the lifetime of a successfully bound session.
- Prevent a delayed Android `UsbRequest.cancel()` from cancelling a later
  transfer queued on the same request.
- On Android, schedule connection close or release an initialized request
  when Java detects that its completion callback failed.

## 0.7.2

- Clarify the meaning and origin of `UsbException.value` and the diagnostic
  details carried by `source` and `message`.
- Preserve WinUSB getter error codes and reported lengths, and improve
  `claimInterface()` diagnostics for configuration and function-probe failures.
- Identify translated Java exceptions by their concrete throwable class while
  retaining the original exception details.
- Align Android and Windows backend documentation and regression fixtures with
  the reported error semantics.

## 0.7.1

- Report USB operation failures as `UsbException` with `UsbErrorType`, a
  diagnostic message, a numeric value and its source on Android and Windows.
- Opening a device, waiting for a request and reading a pipe policy return
  non-null results. Commands whose only success result was `true` now return
  `Future<void>`. Permission decisions and cancellation still return `bool`.
- `requestWait()` returns the original completed request. On Windows,
  `transferredLength` throws on detected transfer failure after available IN
  bytes have been delivered. Android preserves the framework's completion count.

## 0.7.0

- `UsbException` now implements `Exception` and exposes `message`, optional
  `value` and `source`. It replaces the previous `kind` and `code` API for
  native failures reported by Windows. Inactive resources and missing claims
  throw `StateError` on Windows.
- Android propagates original Java failures as `JThrowable`, including Java
  argument, state and timeout exceptions.

## 0.6.0

- Implement Windows direct bulk, interrupt and control transfers through
  WinUSB. Positive transfer timeouts request cancellation of the individual
  operation. Control transfers can select a claimed interface or function.
- Implement Windows `UsbRequest` and `requestWait()` for bulk and interrupt
  endpoints. Deliver each completion with its original request and buffer
  slice, and cancel and drain outstanding I/O during release or cleanup.
- Implement WinUSB pipe reset, abort, flush and policy operations, including
  `getPipePolicy()` and `setPipePolicy()` for EP0.
- Implement native WinUSB descriptor reads, live alternate-setting queries
  and power-policy get/set operations.
- Close both Windows device event streams when Dart receives a session-end
  notification. Share transfer-buffer validation across platforms and document
  when a queued request can be reused.
- Extend Windows native test coverage for handle routing, policy bytes,
  cancellation, deadlines and detach. Exercise discovery and session
  retirement through Flutter integration tests.

## 0.5.0

- Add a Windows x64 backend for USB discovery, attach/detach events, descriptor
  access, serial numbers and independent logical connections. Discovery works
  regardless of the function driver. Synchronous getters use cached descriptors.
  Enumeration and asynchronous reads of serial numbers or raw descriptors can
  retry missing descriptor data.
- Open WinUSB functions on interface claim. Share function handles across claims
  within a connection, close them on the last release and support alternate
  setting selection on a claimed interface.
- Run blocking Windows operations on the shared Windows thread pool. Invalidate
  detached devices and their descriptor views, and clean up native connections
  on detach or session shutdown.
- Add `requestPermissionWithPendingIntent()` on Android. The caller supplies the
  reply intent and Android delivers the permission result to it.
- Add `UsbDevice.getSpeed()` on Windows and the corresponding speed constants.
  The hub reports the operating speed without a WinUSB claim.
- Declare WinUSB alternate-setting queries, descriptor reads and power policies,
  add power policy constants and add the optional `winUsbInterface` selector to
  `controlTransfer()`. Windows transfers, queued requests and the WinUSB
  connection extensions still throw `UnsupportedError`.
- Allow a null endpoint in `getPipePolicy()` and `setPipePolicy()` to denote the
  default control pipe (EP0). These methods remain unsupported on both platforms.
- Add descriptor debug strings and reject out-of-range Android descriptor
  indexes and device IDs before JNI integer conversion.
- Use the same diagnostic screen on Android and Windows, with unsupported
  controls kept visible. Add Windows descriptor and session tests and a Flutter
  integration smoke test.

## 0.4.0

- Add Android bulk and interrupt requests via `UsbRequest` and
  `UsbDeviceConnection.requestWait()`, with per-submission results and cleanup
  through the owning connection.
- Remove the automatic retry when close submission fails during detach or
  session disposal. The plugin logs the failure and explicit close can be
  retried if the worker pool still accepts tasks.
- Continue connection cleanup after cancellation errors and report those errors
  to callers awaiting close. Closing an idle request after session disposal
  reports `StateError` while its native handle is still present.
- Return false from `UsbRequest.cancel()` on Android when the request is
  unbound or its native handle has been released.
- Keep discovery empty and ignore attach notifications when Android's USB
  service is unavailable.
- Clarify delayed detach delivery across same-name reattachment. The diagnostic
  example clears an invalid selection on refresh even during an active operation
  and without receiving the old detach event.

## 0.3.1

- Submit each Android permission request independently and return Android's
  decision for that request.
- Preserve runtime USB attach notifications during Activity reattachment.
  Keep startup discovery silent and deduplicate Activity intents and broadcasts.
- Retry native close asynchronously when worker submission fails during detach
  or session disposal.
- Report unsupported `UsbRequest` transport operations with `UnsupportedError`.
- Document how native code can borrow the Android connection's file descriptor.

## 0.3.0

- Add Android bulk and control transfers on the session worker pool. The adapter
  forwards Android results and timeouts and copies only the selected buffer slice.
- Cover transfer parameters, results and lifetime in Java and across Dart/JNI
  with framework USB test doubles.

## 0.2.0

- Implement Android USB Host discovery, descriptor access, permissions,
  connection and interface management, and device events through JNI.
- Keep USB lifetimes and cleanup in Java per engine. Invalidate old descriptor
  views on detach, observed absence or session end, including when Android
  reuses a name. Preserve native operation results and descriptor semantics.
- Use shared workers for blocking connection operations and close. Reject
  unstarted work after close begins and wait for admitted work before freeing
  the connection.
- Support USB launch and runtime intents. Share attachment deduplication
  between Activity intents and broadcasts, and preserve the session across
  Activity recreation.
- Provide an Android API 28+ diagnostic example. Cover Android lifecycle and
  operation contracts with Robolectric and diagnostic UI behavior with Flutter.
- Reserve public API declarations for USB requests and Windows pipe operations.
  USB request transport is implemented in 0.4.0.

## 0.1.0

- Declare the Android USB Host API in Dart, excluding `UsbAccessory` and
  `Parcelable` serialization.
- Include all 33 Android USB protocol constants and four host manager constants.
- Declare five Windows pipe operations and nine WinUSB pipe policy constants.
- Use abstract declarations and placeholders marked `NOT IMPLEMENTED YET`;
  placeholders return default values or do nothing.
- Include a minimal Android compilation example.
- Configure private package use with `publish_to: none` and BSD-3-Clause licensing.
