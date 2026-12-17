# usb_host_proxy_example

Manual USB host diagnostics for Android and Windows x64. Both platforms use the
same screen for discovery, descriptors, connection information and interface
management.

## Windows x64

From `example/`, with Flutter and the Visual Studio Desktop development with C++
workload installed, run the Windows launcher.

```powershell
flutter pub get
flutter run -d windows
```

1. Select a listed device to inspect the full descriptor tree and see whether
   Windows has bound WinUSB to the device or any of its functions.
2. Select **Open** to create a logical connection. **Read connection** displays
   the serial, if available, and the raw descriptor bytes.
3. Select an interface descriptor and click **Claim**. Windows decides whether
   the corresponding WinUSB function is available. Claim the interface before
   clicking **Set Interface** to select the chosen alternate setting.
4. Click **Release** or **Close** to release the native resources you own.
   Attach and detach events refresh the list and appear in the log.

To check hot restart manually, leave a connection open and press `R` in
`flutter run`. The new root isolate should list devices again. Select the
device, reopen it and claim the same interface. The old session's handles
should no longer block the claim.

Run the Windows integration tests from `example/`.

```powershell
flutter test --no-pub -d windows integration_test/usb_windows_test.dart
flutter test --no-pub -d windows integration_test/usb_windows_session_test.dart
```

The smoke test checks discovery even on an empty host and rejects synthetic
device paths from the fixture DLL. The metadata case runs when
`USB_HOST_PROXY_TEST_DEVICE` contains the exact discovery path of a known
device with complete raw descriptors. The session test subscribes through
two managers while discovery starts. It replaces the native session and
checks that both streams end and a new manager in the old isolate cannot
restart discovery. This simulates replacement without restarting Flutter.

### Windows FFI fixture

Run these commands from `example/` in a separate working copy. The opt-in
build uses the usual Flutter runner and plugin exports with synthetic discovery,
WinUSB and notification registration. No USB device is needed.

```powershell
flutter pub get
$env:USB_HOST_PROXY_FFI_TEST = 'true'
try {
    flutter test --no-pub -d windows integration_test/usb_windows_ffi_test.dart
    flutter test --no-pub -d windows integration_test/usb_windows_session_test.dart
    $env:USB_HOST_PROXY_FFI_BIND_FAILURE = 'true'
    flutter test --no-pub -d windows integration_test/usb_windows_ffi_test.dart
} finally {
    Remove-Item Env:USB_HOST_PROXY_FFI_BIND_FAILURE -ErrorAction SilentlyContinue
    Remove-Item Env:USB_HOST_PROXY_FFI_TEST
}
```

The FFI tests check synchronous and asynchronous diagnostics, connection
contracts, and direct bulk and control transfers in both directions. The
WinUSB stub verifies the complete SETUP packet and the OUT bytes. A Win32
named pipe holds reads pending so the tests can force completion order, cancel
requests, and check that close and detach discard pending and unreceived
results. The fixture injects Configuration Manager callbacks to exercise both
public device streams. With this fixture the session test also checks device
identity across managers and retirement with a pending read. The separate
bind failure invocation checks that discovery and both streams report the
same Configuration Manager error and the failed session leaves the native
registry. Physical notifications, WinUSB binding and driver I/O still
require hardware.

## Android

Use a physical device running API 28 (Android 9) or later with USB Host/OTG
support.
Application ID: `dev.jx6A78.usb_host_proxy`. The separate Android integration
suite exercises bulk and control transfers through the library.

`minSdk` is explicitly 28; `compileSdk` and `targetSdk` follow the installed
Flutter SDK through the app's Gradle configuration. This example does not impose
its target API on applications consuming the plugin.

## Run the example

With Flutter and Android tooling installed, connect the Android device and run
these commands from `example/`:

```powershell
flutter pub get
flutter run
```

Start the installed app from its launcher icon or Android's USB app chooser.
The app enumerates automatically, and both selectors start at **None**. Open,
Close, Claim, Release and Set Interface require an explicit action. The app
requests permission only when you press **Request Permission**. Android's USB
chooser may grant access separately.

## USB launch and defaults

Only this example's Activity declares `USB_DEVICE_ATTACHED` plus metadata for
`res/xml/device_filter.xml`. Its attribute-free `<usb-device />` intentionally
matches **all USB devices**, without VID/PID restrictions. The plugin's own
manifest remains unchanged; consuming apps choose their own filters.

Android decides whether to show a USB application chooser or launch a previously
selected default. Availability and default-reset UI vary by Android version/OEM;
use the system's app/default settings to clear a remembered handler. This is not
a guarantee that every device/OEM will launch the Activity. Choosing the app can
grant USB permission until detach without a separate requestPermission dialog.
The application itself does not request permission, open or claim on startup.

Initial Activity intents contribute initial state through enumeration, not a
synthetic attached event. New intents and broadcasts share the plugin's existing
deduplication/lifecycle handling. Neither selects a device or interface in the UI.

## Manual workflow

1. Connect supported USB hardware. Discovery runs at startup, after attach and
   detach events, and when you press **Refresh devices**. On Android, refresh
   also rechecks the selected device's permission when no operation is pending.
   On Windows, a successful refresh retries interface enumeration when the
   selected device's interface list is empty.
2. Both dropdowns initially select **None**. Select a device to see its name,
   VID/PID, product/manufacturer and descriptor tree: configurations, interface
   alternate settings and endpoints. Read errors appear in the affected row or
   branch alongside the available descriptors. The WinUSB binding field is
   available on Windows.
   Attach never selects a device. Device **None** clears selection and closes
   the previous connection through the public API. The interface remains None
   after device selection and Open; choose it explicitly before Claim/Release.
3. On Android, read the permission status and use **Request Permission** to
   request a system decision. A false result can mean refusal or detach.
   Windows displays permission as **Unsupported** and disables the button.
4. **Open** requires a selected device. Android also requires authorization.
   **Read connection** reads the serial number and raw descriptors on both
   platforms, plus the borrowed file descriptor on Android. Cleanup can close
   the file descriptor before native code uses it. Raw bytes are shown as hex
   with their total length and up to 256 displayed bytes.
   [FD ownership and queue rules](../lib/src/usb_device_connection.dart)
5. With a connection open, select an interface descriptor and use **Claim**,
   **Release**, or **Set Interface**. Selecting a descriptor only chooses which
   interface and alternate setting to pass to an explicit action. Windows
   requires a successful claim before **Set Interface**. **Force claim** is an
   Android option and defaults OFF. The console displays the result of each
   call, including repeated claims, releases and `UsbException` diagnostics.
6. **Close** closes the native connection. Buttons that require a device,
   interface, permission or idle screen are disabled until those conditions hold. The log
   retains operation results, events and failures until Clear or screen disposal.
   Close calls native close, not individual releases, and permanently invalidates
   the connection.

## Fixed screen layout

Both platforms use the same Material theme, layout, control labels and order.
All sections remain visible as USB state changes. Android displays the WinUSB
binding as **Unsupported**. Windows displays permission, file descriptor and
force claim as **Unsupported** and disables the unavailable actions. Status
rows reserve 24 logical pixels each, with a tooltip for long values or errors.
Supported file descriptor and raw values are blank until read.

Raw descriptors have an 80-pixel panel and the descriptor tree a 300-pixel panel
above the interface controls. Each panel scrolls independently. Their contents,
including errors and long descriptor strings, do not move subsequent sections.
The console is labeled **Log**. All three scroll controllers belong to the screen
and are not recreated on selection, Open/Close
or attach/detach. The page still scrolls as a whole; controls need not fit
simultaneously on a phone screen.
Independent PageStorage keys restore the raw and descriptor panel offsets when
the outer list destroys and recreates offscreen panels with unchanged data.
The raw text's internal scroll has a separate key so it cannot overwrite the
raw panel's saved offset. Shorter contents can still clamp the restored position.

Failures while reading the interface selector's options leave the selector,
Force claim, Claim, Release and Set Interface controls visible with their
callbacks disabled.

The console is oldest-first on a dark background with monospace text. Colors
come from an explicit message category, never from matching words in its text:

| Category | Color | ARGB |
| --- | --- | --- |
| Attached and Detached | Cyan | `0xFF55D9EF` |
| Successful operation | Green | `0xFF45D483` |
| False or failure without an exception | Amber | `0xFFF6BE55` |
| Exception/error | Red | `0xFFFF7070` |
| Ordinary information | Gray | `0xFFAAAAAA` |

Both USB events always use cyan. Open and file descriptor errors appear in
red. A null raw-descriptor result uses amber unless the serial read also
fails. A serial read error appears in red and keeps the file descriptor
and raw descriptor results visible.

The console is 330 logical pixels high and scrolls independently of the page.
Every appended message scrolls it to the end after layout, even if the user was
reading earlier entries. Attached and Detached behave identically. History is
chronological and unlimited for the screen's lifetime, so memory use grows with
the number of messages. Rows are built lazily rather than creating a Text widget
for every stored entry. This does not isolate screen rebuilds: logging still
updates the screen state, whose build reads selected-device descriptors.
**Clear**, directly below the console, empties history and resets its scroll
position without logging a confirmation or affecting USB
selection, permissions, connections or pending operations. Subsequent messages
are added normally and again scroll to the end. Only Clear or screen disposal
removes history; there is no automatic trimming.
If the outer list recreates an offscreen console, controller attachment also
restores the end after layout, without scrolling the enclosing page.
For variable-height rows, scrolling follows corrections to the lazy list's
estimated extent after subsequent layouts until the current end is reached.

## Lifecycle and concurrency

The screen subscribes to both device streams before the first scan. On Windows,
the listeners and the scan share a single binding attempt. Enumeration supplies
the initial device list because the streams do not replay previous events.

The screen owns at most one published connection. Changing the selected device,
observing its detach/absence, or disposing the screen clears its UI ownership
and attempts native close. Late open results are closed, never adopted by a new
selection. Selection, discovery and permission-check versions discard obsolete
results; original public device/interface references are passed to the plugin.
The screen uses device names as list keys and retains the original view for the
selected attachment. Observed removal invalidates that view. On Windows, detach
matches the attachment by equality. On Android, the screen uses descriptor
validity to distinguish an old detach from a live same-name selection. A
refresh also clears an absent or invalid selection, even during an active
operation. A Java `IllegalStateException` during an Android permission check
clears selection.

One user operation runs at a time; cleanup also blocks new USB operations until
it finishes. Discovery and device selection remain available. A pending permission
dialog has no application timeout. Dispose cancels both stream subscriptions and
starts cleanup, but Flutter's synchronous dispose cannot await native futures.
An in-flight completion retains responsibility for closing any late connection.
Cleanup errors after disposal go to the debug log; failures while visible go to
the diagnostics log. A close failure reports unconfirmed native cleanup, but
the connection remains unusable. Abrupt process termination cannot await Dart cleanup.

The UI action gate is deliberately screen-wide: it prevents opening another
connection before previous action/cleanup futures settle. It is separate from
the plugin's shared worker pool, which provides no FIFO ordering. Permission
checks and descriptor getters still follow the public API's synchronous JNI
behavior; returning a Future does not by itself move those calls off the root
isolate.

If a refresh fails, the last accepted list remains visible with an explicit error;
it is not a fresh proof of presence. Successful refresh is not a hardware identity
comparison. Selecting an interface changes which original descriptor is
passed to Claim, Release and Set Interface.

## Reading the example

- `lib/main.dart`: one stateful screen. `_refresh` owns scan revisions, `_select`
  invalidates the previous selection, and `_checkPermission` owns check revisions.
- `_run` gates user actions. `_closeOwned` remains responsible for native cleanup
  even if the selected device or screen no longer exists. `_current` is a UI
  result-acceptance rule, not an additional USB device identity.
- `_deviceLabel`, `_descriptorDetails` and `_interfaceControls` render public API
  data and local operation results; they do not open devices while building.
- `_statusLine` reserves stable status/error geometry. The raw/descriptor panels
  constrain variable data to their own scroll areas rather than growing the page.
- `_interfaceOperation` logs the interface ID after a successful claim or
  release. `_run` reports exceptions from either operation. Java validates
  connection lifecycle and forwards descriptors without checking reference
  identity against the selected device's tree, leaving claim policy to Android.
  `_forceClaim` is only user input.
- `_LogLevel` distinguishes USB events, successes, negative results, exceptions
  and ordinary information. `_log` appends category-colored entries and scrolls
  to the end after layout. `_scrollConsoleToEnd` also handles reattachment after
  the outer list hid the console offscreen, with disposal/client guards. All
  three panel controllers are disposed with the screen. No log stream or replay
  service is added to the plugin.
- `test/widget_test.dart`: fake public interfaces and controlled-future scenarios.
  No production manager methods are replaced or mocked inside the plugin.

## Tests and verification boundary

Desktop Flutter tests exercise the diagnostic UI, unsupported platforms and
both backends' root-isolate checks without native USB access. Robolectric
covers delayed cancellation after request reuse, cleanup when an open or
initialization callback throws, and close/detach races. See the
[plugin coverage table](../README.md#tests-and-verification-limits) for details.

Run the desktop tests and analyzer from `example/`:

```powershell
flutter pub get
flutter test --no-pub
flutter analyze --no-pub
```

### Dart/JNI transfer tests

With an Android API 28+ emulator or device connected, run from `example/`.
Replace `emulator-5554` with the device ID from `flutter devices`.

```powershell
flutter pub get
$env:USB_HOST_PROXY_JNI_TEST = 'true'
try {
    flutter test --no-pub -d emulator-5554 integration_test/usb_transfer_test.dart
    flutter test --no-pub -d emulator-5554 integration_test/usb_android_session_test.dart
} finally {
    Remove-Item Env:USB_HOST_PROXY_JNI_TEST
}
```

The environment flag includes the Java fixture and Mockito in the debug test
build. The suites exercise bulk, control and queued transfers, original Java
diagnostics, and session shutdown through Dart/JNI with mocked Android USB
objects. They also check that the caller's device and PendingIntent reach the
framework mock and that simulated USB intents reach both public streams
through the registered receiver. On real USB hardware, verify bulk and interrupt
requests, cancel followed by receiving the result, and connection close and
physical unplug with queued requests and no public wait.

On a device, verify grant/refusal, unplug during open/claim/read, reattachment,
two-device selection changes, interface ownership, native raw descriptors and
screen/engine teardown. Also check USB chooser/default selection, clearing a
default, cold/warm USB launches, duplicate Intent/broadcast delivery, force claim
with a kernel-owned interface and release failures. Device class policy may require
application-level permissions (for example CAMERA for video devices); the example
does not request those automatically. See the [plugin README](../README.md) for API contracts.

For device-removal cleanup, also verify with a small caller using the public API:

1. Retain a device, configuration, interface and endpoint, then unplug or disable
   the device's USB port. Their descriptor getters must throw a `UsbException`
   with `type == UsbErrorType.state`.
2. The removed device's name, equality and hash must remain usable. Its detach
   payload must allow reading the name without accessing any other descriptor.
3. Repeat without subscribing to device streams. Enumeration must return an
   empty map, the saved objects must be invalid and repeated close must be safe.
4. Reconnect and enumerate a new device view. The old views must stay invalid,
   even if Android reuses the name; the manager must remain usable throughout.

These checks exercise the JNI boundary that the fake-backed widget tests and
Java unit tests do not run. A detach event marks the start of cleanup;
native close can finish later, after already-admitted native calls return.
