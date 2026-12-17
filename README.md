# usb_host_proxy

A Flutter plugin for discovering and managing USB host devices on Android and
Windows x64. Both platforms support bulk and control transfers and queued bulk
or interrupt requests. Windows also supports direct interrupt transfers,
WinUSB pipe operations, native descriptor reads and power policies.

The Android implementation uses Java and JNI. JNI lets Dart call Android classes;
JNIgen generates the private bindings for those calls. Dart objects retain
references to Java views of Android USB objects rather than copying descriptor
fields. Java owns USB validity and cleanup; Dart forwards calls and events.

The Windows implementation uses C++ and Dart FFI. The USB hub APIs provide
physical discovery and descriptors, SetupAPI and Configuration Manager provide
device information and attach/detach notifications, and WinUSB manages claimed
functions. C++ owns USB validity and resource cleanup.

The package is configured for private use (`publish_to: none`).
[BSD-3-Clause license](LICENSE)

## What works

The Android backend implements the following operations.

| Task | Public API |
| --- | --- |
| Discover devices | `UsbManager.getDeviceList()` |
| Read device/configuration/interface/endpoint information | `UsbDevice`, `UsbConfiguration`, `UsbInterface`, `UsbEndpoint` getters |
| Check/request access | `hasPermission()`, `requestPermission()`, `requestPermissionWithPendingIntent()` |
| Open/close connections | `openDevice()`, `UsbDeviceConnection.close()` |
| Manage interfaces and settings | `claimInterface()`, `releaseInterface()`, `setInterface()`, `setConfiguration()` |
| Transfer data | `UsbDeviceConnection.bulkTransfer()`, `UsbDeviceConnection.controlTransfer()` |
| Queue and receive transfers | `UsbRequest`, `UsbDeviceConnection.requestWait()` |
| Read connection information | `getFileDescriptor()`, `getRawDescriptors()`, `getSerial()` |
| Read device serial or convert Android names/IDs | `getSerialNumber()`, `getDeviceIdFromName()`, `getDeviceNameFromId()` |
| Receive device events | `deviceAttached`, `deviceDetached` streams |

Descriptor getters use Android's existing descriptors. Applications can issue
additional descriptor requests explicitly through `controlTransfer()`.

- On platforms without a backend, `openDevice()`, `UsbRequest.initialize()`,
  `queue()` and `cancel()` report `UsbErrorType.unsupported`. `transferredLength` and
  `getEndpoint()` return null.
  `getClientData()` returns its current Dart value, `setClientData()` does
  nothing, and `close()` does nothing.
- Windows-only methods such as `UsbDevice.getSpeed()` and
  `UsbDevice.isWinUsbSupported()` report `UsbErrorType.unsupported` on Android.
- `UsbAccessory` and Android Parcelable serialization are outside this API.

### Windows x64

| Task | Public API |
| --- | --- |
| Discover physical USB devices and receive attach/detach events | `UsbManager.getDeviceList()`, `deviceAttached`, `deviceDetached` |
| Inspect descriptors and identity | `UsbDevice`, `UsbConfiguration`, `UsbInterface`, `UsbEndpoint` getters |
| Read the hub-reported operating speed | `UsbDevice.getSpeed()` |
| Check the last observed WinUSB binding | `UsbDevice.isWinUsbSupported()` |
| Open and close an independent logical connection | `openDevice()`, `UsbDeviceConnection.close()` |
| Claim, release and manage alternate settings | `claimInterface()`, `releaseInterface()`, `setInterface()`, `getCurrentAlternateSetting()` |
| Read descriptors and serial numbers | `getRawDescriptors()`, `getSerial()`, `getSerialNumber()`, `getDescriptor()` |
| Transfer data or queue bulk and interrupt requests | `bulkTransfer()`, `controlTransfer()`, `UsbRequest`, `requestWait()` |
| Manage WinUSB pipes and read or set pipe policies | `resetPipe()`, `abortPipe()`, `flushPipe()`, `getPipePolicy()`, `setPipePolicy()` |
| Read or set a WinUSB function's power policy | `getPowerPolicy()`, `setPowerPolicy()` |

Discovery includes devices with other function drivers. `isWinUsbSupported()`
reads the last observed WinUSB driver binding without opening a function. Call
`claimInterface()` to attempt access to a particular interface. Windows controls
exclusive access to each function. Interfaces in the same function can share
native handles within one logical connection.

Permission methods, `force: true`, file descriptors and configuration selection
report `UsbErrorType.unsupported` on Windows. Claim the interface before calling
`setInterface()` to avoid a `UsbErrorType.state` failure.
A claim also opens the WinUSB function for `getDescriptor()`,
`getPowerPolicy()` and `setPowerPolicy()`.

See the [Windows backend guide](doc/windows_backend.md) for the connection and
lifecycle contracts and the [diagnostic example](example/README.md#windows-x64)
for the Windows workflow.

## Requirements and installation

Use Dart >=3.13.5 <4.0.0 and Flutter >=3.47.7. Run on Android API 28 (Android 9)
or later with USB Host/OTG support, or on Windows 10 or 11 x64. Build for Android
with Android SDK Platform 36 and a JDK supported by the Android build toolchain.
Building for Windows uses Visual Studio with the Desktop development with C++
workload and the Windows SDK.
Add the local plugin to your app.

```yaml
dependencies:
  usb_host_proxy:
    path: ../usb_host_proxy
```

Use USB from the engine's root Dart isolate, normally the one running your UI.
All `UsbManager` instances in that isolate share the same session and event
streams. On Windows, the first enumeration, name/ID lookup, open or event
subscription starts binding. Concurrent callers share the result, including
a binding failure. A new manager in the same isolate cannot restart an ended
session. A hot restart gives the new root isolate its own binding.

On Android, the public Dart classes call the Android implementation directly.
Android name/ID conversion does not start a USB management session.
On platforms without a backend, discovery and the event streams are empty,
permission checks and decisions return false, and name/ID lookups report no match.

## Basic workflow

Import `package:usb_host_proxy/usb_host_proxy.dart` and enumerate devices from
an async UI action. The keys are Android device names or Windows device paths.
If Android's USB service is unavailable, enumeration returns an empty map.

```dart
final manager = UsbManager();
final devices = await manager.getDeviceList();
```

On Windows, pass a selected value from `devices` to `manager.openDevice()`.
The [Windows example](example/README.md#windows-x64) shows how to select
and claim a WinUSB interface.

On Android, check permission before opening the selected device.
If permission is needed, call `await manager.requestPermission(device)` from an
explicit user action. Each call sends a separate request to Android, including
concurrent calls for the same device. Android decides whether to show a dialog.
Refusal or observed detach while waiting returns false. Enumeration and opening
never request permission implicitly.
Device-class policy can also require application permissions such as CAMERA for
video devices; the plugin does not request those.

For caller-controlled Android permission replies, pass a JNI reference to an
`android.app.PendingIntent` to `await manager.requestPermissionWithPendingIntent(device, intent)`.
The future reports submission. Android sends the decision to the supplied
intent, and the caller owns the intent and its JNI reference.

This function reads information for a chosen, authorized device and always closes
the connection it opens:

```dart
import 'package:flutter/foundation.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

Future<void> readConnectionInfo(UsbManager manager, UsbDevice device) async {
  if (!await manager.hasPermission(device)) {
    debugPrint('USB permission is required.');
    return;
  }

  final connection = await manager.openDevice(device);
  try {
    debugPrint('FD: ${await connection.getFileDescriptor()}');
    final descriptors = await connection.getRawDescriptors();
    debugPrint(
      descriptors == null
          ? 'Raw descriptors are unavailable.'
          : 'Raw descriptors: ${descriptors.length} bytes',
    );
  } finally {
    await connection.close();
  }
}
```

An unplug or Android error can fail an awaited call. Handle exceptions in your
screen, subscribe to device events and cancel subscriptions on disposal. The
[diagnostic example](example/README.md) demonstrates selection, permissions,
cleanup and visible errors without transfers.

## Devices, descriptors and connections

A **device** describes USB hardware. A **connection** is an opened native resource
that you must close. Reading a descriptor does not open a connection, claim an
interface or change a setting.

Configurations contain interface descriptors; interfaces contain endpoint
descriptors. Each interface descriptor represents an interface number and one
alternate setting. Getter arguments are zero-based list indices, which are not
necessarily configuration values, interface IDs or endpoint addresses.

`UsbDevice.getInterface()` lists interfaces across configurations. Use
`getConfiguration(i).getInterface(j)` when walking a particular configuration.

Device identity follows Android's `deviceName`, with no private device UUID or
generation number. Android device adapters preserve Android equality/hashing,
so views with the same name compare equal. Names may be reused after disconnection and
are not permanent hardware identifiers. Comparisons to strings or custom Dart
device implementations return false.

Views remain valid while that device stays in Android's observed list. Detach,
observed absence or engine shutdown permanently invalidates every saved device,
configuration, interface and endpoint view. Java clears their references to the
original Android descriptors. Subsequent descriptor reads report `UsbErrorType.state`.
The device name, equality and Android-compatible hash remain usable.
`toString()` reports that an invalidated descriptor is unavailable.
Technical JNI references to these inert Java views may remain until Dart GC;
they retain no USB descriptor or open native connection after cleanup completes.
Enumerate again for a new view after reconnecting. Equal names/hashes do not
revive an old object. Objects from another engine or implementation are rejected.

## Error handling

USB operations report known failures as `UsbException`, which implements Dart's
`Exception`. Use `type` to distinguish `argument`, `range`, `state`,
`unsupported`, `timeout` and `other`. The category can come from Dart
validation or a structured report from the backend. `message` carries the
available diagnostic detail.

Read `value` together with `source`. It can hold a rejected argument, a native
return value, a backend status or an original Win32 or Configuration Manager
code. Failures without a number, including bare false and null results, use
zero. For example,
`UsbDeviceConnection.getDescriptor/Windows/WinUsb_GetDescriptor/GetLastError`
identifies a Win32 code. If a failed transfer provides a byte count, `value`
holds the count, including zero, and `message` includes the available native
code. The source ends in `/bytes transferred`.

For a translated Java exception, `source` names the concrete throwable class
and `message` includes its stack trace. For a Windows interface claim, a
`/last failed probe/` segment marks a Win32 diagnostic from the search for the
function. Unexpected implementation errors propagate directly.

Permission checks and decisions, `isWinUsbSupported()` and `UsbRequest.cancel()`
can return false. Optional information such as serial strings, raw descriptors
and an unbound request's endpoint can return null. Successful transfers can
return zero or a short count. Claim, release, setting changes, request
initialization, queueing and WinUSB pipe commands return `Future<void>`.

## Operation results and close

A result already completed by Java is preserved even if Dart receives it after
detach. New native access through an invalidated view reports `UsbErrorType.state`.
Java validates open results before Dart adopts them and cleans up invalidated connections.

Claim, Release and setting selection go directly to Android. There is no local
claim-state machine, automatic recovery, prior-Claim requirement or check that a
descriptor reference occurs in the connection's descriptor tree. Arguments must
still be Android adapters so their native references can be passed through JNI.
`force` is forwarded unchanged and does not guarantee a successful Claim.

Bulk and control transfers take `offset` relative to the supplied `Uint8List`
view. Omitting `length` selects the rest of that view. A null buffer requires
offset and length zero and can be used for a control request without a data
stage. OUT copies the selected data at submission. IN requires a writable
buffer for a non-empty slice and updates only the received prefix. Zero and
short counts are valid. A failed transfer throws `UsbException` after any
available IN bytes are copied into the slice.
Android handles the transfer timeout and size limits. The optional
`winUsbInterface` control-transfer argument is Windows-specific. Passing it on
Android reports `UsbErrorType.unsupported`. Windows applies WinUSB's native pipe policy
and, for a positive timeout, a per-transfer cancellation deadline. See the
[Windows transfer contracts](doc/windows_backend.md#transfers-and-requests)
and [Android UsbDeviceConnection](https://developer.android.com/reference/android/hardware/usb/UsbDeviceConnection).

Management calls and transfers may run concurrently, even on the same connection.
Worker operations have **no guaranteed submission order (FIFO)**. Await
operations that other calls depend on. On Android, enumeration, permission checks,
descriptor getters and FD/raw reads call JNI synchronously.

On Android, `close()` immediately rejects new connection operations and prevents pending
work from starting native access. It wakes waiters for an available request and
attempts to cancel queued transfers before waiting for native calls to return.
It then receives available leftover completions and closes the native connection.
A bulk or control transfer admitted with `timeout: 0` can keep `close()` pending
indefinitely if the device stops responding.

Repeated close is safe. Even if native close fails, that connection cannot be
reused; the failure reaches callers awaiting that attempt and is not replayed to
later close calls. Releasing a JNI reference is not a substitute for native close.

## Queued bulk and interrupt transfers

Claim the interface, then initialize one `UsbRequest` for each transfer you want
outstanding. A successful `queue()` means the native backend accepted the transfer.
`requestWait()` can return any completed request from that connection. It returns
the original Dart object and updates its `transferredLength` before delivery.
Read `transferredLength` when the result returns. A detected transfer failure
throws `UsbException` from the getter after any available IN bytes have been
copied. Android exposes the count reported by the framework. The getter is null
until the first completion and reports the most recently delivered result after reuse.

Queue slices use the same relative `offset` and optional `length` as bulk and
control transfers. OUT snapshots the submitted slice. IN reserves a writable
slice and copies back only the received prefix. The `queue()` buffer may also be
null for a zero-length transfer.

With an opened connection and a claimed interface, this example queues two
reads and stores their received prefixes in completion order. The example closes
the connection even when initialization, queueing or waiting fails.

```dart
final received = <Uint8List>[];
try {
  for (var i = 0; i < 2; i++) {
    final request = UsbRequest();
    final buffer = Uint8List(64);
    request.setClientData(buffer);
    await request.initialize(connection, input);
    await request.queue(buffer);
  }
  for (var i = 0; i < 2; i++) {
    final completed = await connection.requestWait(timeout: 1000);
    final length = completed.transferredLength!;
    final buffer = completed.getClientData() as Uint8List;
    received.add(Uint8List.sublistView(buffer, 0, length));
    await completed.close();
  }
} finally {
  await connection.close();
}
```

On Android, each native waiter reserves one outstanding transfer on the connection. A
`timeout: 0` call checks immediately for an unreserved transfer and, if one
exists, makes a single nonblocking Android call. A positive timeout includes
the wait for a reservation. Android receives the remaining time in one call and
defines the behavior for very large values. A timeout reports `UsbErrorType.timeout`
and leaves outstanding transfers queued. An omitted timeout waits indefinitely
until a completion, a native wait error or connection shutdown.

On Windows, `timeout: 0` polls the connection's completion queue. A positive
timeout waits for results even if no transfer has yet been queued. Expiry
reports `UsbErrorType.timeout`, and queued transfers remain pending.

`UsbRequest.cancel()` returns false for an unbound request or a released handle.
On Android, if the transfer changes before the cancellation worker runs, the
worker returns false and leaves the later transfer alone. Otherwise Android
reports the framework's decision. On Windows false means there was no I/O
to cancel, and other native failures throw `UsbException`.
On an open connection, wait for `requestWait()` to return the same request
before queueing it again, reinitializing or closing it, including after
successful cancellation. Busy requests report `UsbErrorType.state` on reuse.
Android can accept another call once the
framework has received the completion, before it reaches Dart. Windows keeps the
request busy until Dart handles the completion or discards it during connection
cleanup. Reinitializing an idle request releases the previous handle first.
When Android declines the new binding, `initialize()` throws `UsbException`,
`getEndpoint()` returns null and a retry is possible.

To stop a read on a connection with **one** queued request, receive its
completion even if cancellation loses the race. This example owns the
connection and closes it on timeout or error as well.

```dart
try {
  await request.cancel();
  final completed = await connection.requestWait(timeout: 1000);
  try {
    debugPrint('Bytes received: ${completed.transferredLength}');
  } on UsbException catch (error) {
    debugPrint('Transfer failed: $error');
  }
  await completed.close();
} finally {
  await connection.close();
}
```

Neither backend requires an application wait for connection cleanup.
On Android, connection close, observed detach and session disposal attempt
to cancel and receive outstanding transfers before closing their handles.
If Android never returns a completion, its framework can retain an internal
JNI reference even after the plugin has released its own references. See the
[Android backend guide](doc/android_backend.md#queued-bulk-and-interrupt-requests).

## Device events and cleanup

Use `getDeviceList()` for initial state and `deviceAttached`/`deviceDetached` for
changes. Streams do not replay earlier events. Enumeration can also detect a
missing name and trigger cleanup.

Activity intents and broadcasts share attach deduplication by name. A stored
initial Activity intent is handled silently; a runtime new intent may emit an
attach event. Enumeration alone does not synthesize attach.

Android detach is authoritative: it closes connections and cancels pending
permission/open work for that name, even if the latest list contains it again.
`deviceDetached` means invalidation and the start of cleanup, not that native
close has finished. Its payload refers to an inert Java view; use
`getDeviceName()` for identification. Java cleans up without Dart stream
subscribers. The manager and system
event receivers remain active even when no devices are present.
Java drops a queued detach callback before Dart adds it to the stream if a
newer same-name view has already been exposed. A subscription can still deliver
a detach buffered before the newer view was exposed.

A late native open result is closed before reporting the failed open. Session
shutdown fails pending calls immediately and still cleans late results. Name
reuse never revives a closed connection or cancelled operation.
If Java detects a failed callback after opening a connection or initializing
a request, it schedules connection close or releases the new request.
The [Android guide](doc/android_backend.md#jni-references-and-errors) describes
which callback failures Java can observe.

Already-admitted native calls retain local references until they return; close
uses the existing connection lifetime lock before releasing native resources.
The library releases references it owns; Android or the application may retain
their own descriptor snapshots. It cannot erase caller-held Dart variables or
copies of raw descriptor bytes or FD numbers. Copying the FD number leaves its
lifetime tied to the connection. If no system event is received,
absence is detected by the next enumeration; no polling mechanism is added.

The plugin follows Android's events. Without additional Android information it
cannot distinguish an old delayed detach from a new detach for the same reused
name, and it does not infer hidden reconnects from descriptor changes.

## Optional USB-triggered application launch

The consuming application owns the launch configuration. The plugin manifest
declares USB Host support as optional and installs no launch filter. To join
Android's USB app chooser, merge this filter and metadata into the existing
Flutter Activity. Keep its launcher filter, Flutter metadata, themes and other
required attributes; adapt the Activity name to your application:

```xml
<activity
    android:name=".MainActivity"
    android:exported="true"
    android:launchMode="singleTop">
    <intent-filter>
        <action android:name="android.hardware.usb.action.USB_DEVICE_ATTACHED" />
    </intent-filter>
    <meta-data
        android:name="android.hardware.usb.action.USB_DEVICE_ATTACHED"
        android:resource="@xml/device_filter" />
</activity>
```

Create `android/app/src/main/res/xml/device_filter.xml`. Replace both placeholders
with actual decimal VID/PID values before using this template:

```xml
<?xml version="1.0" encoding="utf-8"?>
<resources>
    <usb-device vendor-id="DECIMAL_VID" product-id="DECIMAL_PID" />
</resources>
```

Android also supports class/subclass/protocol criteria. An attribute-free
`<usb-device />` matches every device; the diagnostic example intentionally uses
that broad filter, but the plugin does not impose it on consumers.

Android controls the chooser, remembered default handler and permission grant.
Choosing the app can grant permission until detach; it does not make the plugin
select, open or claim a device. `singleTop` permits reuse at the top of the task,
not in every back-stack arrangement. If you override `onNewIntent()`, call the
superclass so Flutter can forward it. Engines without an Activity retain
enumeration and broadcast support.

See the [Android USB Host guide](https://developer.android.com/develop/connectivity/usb/host)
and [Activity launch modes](https://developer.android.com/guide/topics/manifest/activity-element#lmode).

## Tests and verification limits

The Windows backend has native descriptor and session tests plus Flutter
integration tests for shared binding, failed session cleanup, discovery, FFI
diagnostics, direct and queued transfers, connection state and device events.
CTest runs each native session scenario in its own process. The fixture DLL
uses production session and FFI code with synthetic USB devices. Native
tests and the FFI fixture use Win32 overlapped
I/O to exercise cancellation without a physical device. The Windows guide
lists the commands and hardware checks. [Windows verification](doc/windows_backend.md#verification)

| Area | Automated checks | Remaining JNI/device verification |
| --- | --- | --- |
| Discovery/events | Java tests cover views, name reuse, missing devices, deduplication, Activity intents and lifecycle. JNI integration drives the registered receiver and checks delivery of attach, an invalidated detach and stream closure. | Real device broadcasts and USB chooser behavior. |
| Permissions | Java tests cover independent requests, out-of-order replies, grant/refusal, old views, session isolation, errors and caller-owned reply intents. JNI integration checks that the original device and intent reach the framework mock exactly once. | System dialogs, delivery to an app-supplied intent, device-class permissions and OEM behavior. |
| Connections/management | Java tests cover native results/errors, concurrent calls, close exclusion, late opens and cleanup. | Actual kernel/device behavior, settings and resource teardown. |
| Descriptor getters/equality | Java tests cover descriptor reads, diagnostic strings and invalidation. Android integration tests cover oversized indexes and IDs at the JNI boundary. | Equality/hash and name/ID conversion on hardware. |
| Resource ownership | Java tests cover invalidation of saved views, late child creation, event admission, native close and cleanup after throwing open and initialization callbacks. | Actual JNI finalization and cleanup on a device. |
| Diagnostic UI | Widget tests cover selection, cleanup, late results, fixed layout, log colors/history/scrolling and Clear. | Physical-device interaction. |
| Bulk/control transfers | Robolectric checks parameters, results, errors and close/detach. Android integration tests exercise Dart slices, original Java diagnostics and worker lifecycle with mocked USB objects. | Transfer behavior, actual timeouts and unplug during I/O on USB hardware. |
| Queued requests | Robolectric checks concurrent waits, delayed cancellation across request reuse and cleanup order. Android integration tests cover object identity, buffer slices, reinitialization and close without a public wait. Desktop tests cover unbound requests and unsupported platforms. | Real bulk and interrupt completions, cancellation and physical detach. |

Robolectric runs against API 28, 31, 33 and 35. Desktop Flutter tests use fake
public interfaces. The Android integration suite runs the Dart adapter,
generated bindings and production Java workers, with the framework USB objects
substituted at the test boundary. The example includes a manual checklist for
physical hardware.

From the root of a clean checkout with Flutter, a JDK and Android SDK Platform
36 installed, run the common and Android checks.

```powershell
flutter pub get
flutter analyze --no-pub

cd example
flutter pub get
flutter test --no-pub
flutter analyze --no-pub
flutter build apk --debug --config-only --no-pub

cd android
.\gradlew.bat :usb_host_proxy:testDebugUnitTest --console=plain --no-daemon
.\gradlew.bat :usb_host_proxy:lint :app:lint --console=plain --no-daemon
```

Flutter's Android configuration step creates the local Gradle launcher scripts
and wrapper JAR. On macOS or Linux, use `./gradlew` from `example/android/`.
If Android lint reports `PropertyEscape` on a Flutter-generated Windows SDK
path, escape the drive colon in `example/android/local.properties` so the value
starts with `C\:\\` for a path on drive C.
Add `--offline` only after the Gradle dependencies are cached. See the
[example README](example/README.md#dartjni-transfer-tests) for the Android
integration command and [hardware scenarios](example/README.md).

## Working on the plugin

Read [the Android backend guide](doc/android_backend.md) for the source map,
resource ownership, synchronization, Activity lifecycle and JNI regeneration.
The library compiles against API 36. The example inherits
`compileSdk` and `targetSdk` from Flutter. Consuming applications choose their
own `targetSdk`.

Android API reference: [android.hardware.usb](https://developer.android.com/reference/android/hardware/usb/package-summary).
