# Windows x64 backend

The Windows backend supports discovery, descriptor access, device events,
logical connections, interface management and transfers through C++ and Dart FFI.
It targets Windows 10 or 11 x64.
Each Flutter engine has a native USB session shared by its `UsbManager` instances.
Use it from the engine's root Dart isolate. C++ owns attachment state, logical
connections and WinUSB handles. Binding, discovery, descriptor reads from the
hub, WinUSB operations and event reconciliation use the Windows thread pool.

## Session binding and replies

[`WindowsUsb`](../lib/src/windows/windows_usb.dart) owns the root isolate's
binding future, session ID, receive port, device streams and pending operations.
The first list, name/ID conversion, open or stream subscription starts binding.
Reading a stream getter checks the engine synchronously. Subscribing starts
the asynchronous work and reports binding errors through that stream.
All callers share one attempt, including its failure. Each registrar
`getSession` call retires its predecessor, so retrying on each manager would
invalidate other callers' views.

Dart resolves `usb_host_proxy_end` before requesting an ID. Once it has the
ID, it opens a port with `keepIsolateAlive` disabled, attaches the native
finalizer to `WindowsUsb` and awaits `usb_host_proxy_bind`. The finalizer
covers hot restart during that wait and remains attached after success.
On failure Dart closes the port if still open, detaches the finalizer,
calls `usb_host_proxy_end` with that ID and rethrows the original error.
Removing the registry entry is safe even if native shutdown has already
started. A new root isolate binds after the previous session drains.

`_WindowsApi` holds the DLL bindings. Stateless Dart helpers decode replies
and translate errors. The receive port matches operation IDs to futures in
`_pending` and transfer tokens to submissions in `_queued`. A queue acknowledgement
settles the operation while the submission retains its IN destination until
delivery or discard. Device views compare by the owning `WindowsUsb` instance
and the native attachment ID.

## Discovery and descriptors

The USB hub APIs enumerate physical devices and read descriptors independently
of the assigned function driver. Synchronous descriptor getters read a cached
snapshot for the attachment. Enumeration and asynchronous serial or raw
descriptor reads can retry unavailable descriptor data. Previously exposed
descriptor indexes stay stable. The device hierarchy contains configurations,
interfaces and endpoints. Each descriptor for a distinct alternate setting is
a separate `UsbInterface` view. An interface's `getId()` returns the physical
interface number. Use `getConfiguration(index)` to walk a specific configuration.
[USB hub descriptor API](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/usbioctl/ni-usbioctl-ioctl_usb_get_descriptor_from_node_connection)

`getDeviceName()` returns the Windows device interface path used as the discovery
map key. A device ID identifies a current attachment in the engine's session.
The static name/ID conversions resolve present devices and return `-1` or `null`
for unknown names or IDs.

`getSpeed()` reads the cached operating speed for the attachment without a
connection or an interface claim. It returns the hub's `USB_DEVICE_SPEED` code.
The extended hub query maps SuperSpeed and higher to `UsbConstants.UsbSuperSpeed`.
When the extended data is unavailable at discovery, the base hub report is used.
[Hub speed query](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/usbioctl/ns-usbioctl-_usb_node_connection_information_ex)

`getSerialNumber()` and `UsbDeviceConnection.getSerial()` return the serial
string from the hub, if available. `getRawDescriptors()` returns a copy of the
device descriptor followed by the configuration blobs in descriptor index order.
It returns `null` if the complete sequence is unavailable. A logical connection
can read this information before claiming an interface.

## Logical connections and claims

`openDevice()` validates the attachment and creates an independent logical
connection. It can succeed for a device regardless of its function drivers.
Function access starts with `claimInterface()`. The synchronous
`UsbDevice.isWinUsbSupported()` getter reads whether Windows had bound WinUSB
to the device or a function at the last refresh. Initial discovery, attach
reconciliation and list refresh update this snapshot without opening a WinUSB
function.
[WinUSB architecture](https://learn.microsoft.com/en-us/windows-hardware/drivers/usbcon/winusb-architecture)

`claimInterface()` checks the active configuration. When it needs a new
function handle, it discovers current bindings and resolves interface membership
through WinUSB. The backend opens each function exclusively. Within a
connection, claims for interfaces that belong to one function share its file
and primary WinUSB handles. `releaseInterface()` releases the claim and its
associated handle, when applicable. The last release closes the function.
Releasing an absent claim reports `UsbErrorType.state` in Dart. Claiming a
descriptor from an inactive configuration or claiming an unconfigured device
also reports `UsbErrorType.state`. An unsuccessful active-configuration read
reports `UsbErrorType.other` and identifies `ReadActiveConfiguration`.

If the search fails with Win32 probe diagnostics, `value` contains the original
code from the last failed probe and `source` names its native call under
`/last failed probe/`. The search can probe functions associated with other
interfaces, so the claim reports `UsbErrorType.other` in this case.
`close()` releases the connection's resources and can be called repeatedly.
[WinUSB interface handles](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_getassociatedinterface)

Resolving interface membership can temporarily open another candidate function
exclusively. WinUSB initialization resets that candidate's interface policies
to their defaults. The backend serializes these probes across connections to
the same attachment within a session. Other sessions and processes still
compete for exclusive access.
[WinUSB initialization](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_initialize)

An open function can prevent orderly Windows ejection until the file handle
closes. Physical unplug is handled by the native removal notification.
[Windows removal notifications](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/registering-for-notification-of-device-interface-arrival-and-removal)

To select an alternate setting, first successfully claim the interface number,
then pass the descriptor for the desired alternate to `setInterface()`. A
missing claim reports `UsbErrorType.state`.
On a claimed interface, `getCurrentAlternateSetting()` returns the live
WinUSB value regardless of the alternate represented by the argument.
[WinUSB alternate setting API](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_setcurrentalternatesetting)

`hasPermission()`, `requestPermission()`, `requestPermissionWithPendingIntent()`,
`claimInterface(force: true)`, `getFileDescriptor()` and `setConfiguration()`
report `UsbErrorType.unsupported`.

## WinUSB descriptors and power policies

`getDescriptor()` uses the primary handle for device and configuration
descriptors. Other types use the handle of the claimed interface. WinUSB
interprets the descriptor type, index, language ID and buffer capacity. The
interface view selects a USB interface number, regardless of which alternate
the view describes. The result contains the bytes reported by WinUSB.
[WinUSB descriptor API](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_getdescriptor)

`getPowerPolicy()` and `setPowerPolicy()` use the function's primary handle.
For power policies and primary-handle descriptor reads, select the function
with a claimed interface or with the primary interface kept open by an
associated claim. `AUTO_SUSPEND` uses one byte. `SUSPEND_DELAY` uses an
unsigned 32-bit little-endian millisecond value. The setter forwards the
supplied bytes, completes with `void` on success and throws `UsbException` on
failure. Windows and driver configuration determine whether selective suspend is available.
[WinUSB power-policy get](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_getpowerpolicy),
[set](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_setpowerpolicy),
[power management](https://learn.microsoft.com/en-us/windows-hardware/drivers/usbcon/winusb-power-management)

The WinUSB getters report failures through the same native error response.
`UsbException.source` identifies the public operation and WinUSB call, and
`value` preserves the original Win32 code. For example, a failed descriptor read reports
`UsbDeviceConnection.getDescriptor/Windows/WinUsb_GetDescriptor/GetLastError`.
`ERROR_INSUFFICIENT_BUFFER` for `getDescriptor()` reports `UsbErrorType.range`
because the caller supplies the buffer capacity. If a successful native read
reports a size beyond its buffer, the exception identifies the reported size.
These synchronous WinUSB calls run on the Windows thread pool. Release, close
and detach wait for an admitted synchronous call before freeing its handle.

## Transfers and requests

`bulkTransfer()` and `UsbRequest` support bulk and interrupt pipes in both
directions. An endpoint uses its full address on its claimed interface. For an
interface with multiple descriptor alternatives, the backend checks the live
setting at submission. Single-setting interfaces need no query for routing.

Control transfers require an open WinUSB function. For an interface recipient,
`winUsbInterface` selects the claimed handle. If omitted, the low byte of
`wIndex` selects the interface number. WinUSB supplies that byte from the
handle on the wire. For an endpoint recipient, the low byte selects the
address in an active alternate setting. An explicit interface must own that
pipe. Device, default pipe and other recipients use the primary handle of the
selected function. Pass a selector when more than one function is open and the
packet does not identify a unique handle. WinUSB limits the data stage to
4 KiB. [WinUSB control transfers](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_controltransfer)

Direct transfers return the actual byte count and report failures as `UsbException`.
A positive `timeout` requests cancellation of that transfer if it is still
pending after the deadline. Timing starts at native submission and includes
time waiting inside WinUSB. The deadline uses Windows active time, which
excludes sleep and hibernation. Zero uses the native pipe policy alone. A
cancellation can race a successful completion, and the future resolves from
the terminal native result. Only a native code that denotes a timeout is typed
as a transfer timeout.
[Windows active time](https://learn.microsoft.com/en-us/windows/win32/api/realtimeapiset/nf-realtimeapiset-queryunbiasedinterrupttimeprecise)

Each `UsbRequest.queue()` reports native acceptance. A request may be bound
before claiming its interface and reuses no native I/O state from a previous
submission. `requestWait()` returns the original request for successful, failed
or canceled I/O. The `transferredLength` getter exposes the count or throws the
stored transfer error. A zero wait polls and a positive wait starts its budget
at native registration. A timeout reports `UsbErrorType.timeout` for the wait.
A null timeout waits indefinitely. A queued request
remains busy until Dart handles its completion or discards it during cleanup.

Transfers share the Windows process thread pool. An outstanding operation has
its own `OVERLAPPED`, completion event and native buffer. The system pool
observes completion or a cancellation deadline without a sleeping worker for
each transfer. OUT data is staged at submission. An IN completion copies the
reported prefix into the Dart slice at delivery, including on failure if WinUSB
supplies those bytes. A known count on failure becomes the exception's `value`
and the native error code goes in `message`. Wait requests match completions
on their connection in native code.

`cancel()` returns false when no request can be canceled, including if
`CancelIoEx` reports `ERROR_NOT_FOUND`. Other native cancellation errors report
`UsbException`. [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)

## Pipe operations

For `getPipePolicy()` and `setPipePolicy()`, the interface selects the WinUSB
context. A null endpoint denotes the default control pipe (EP0, `PipeID = 0`).
A descriptor supplies its full `bEndpointAddress`, including direction. WinUSB
determines which policies apply to the selected pipe and how they behave.
An already-open primary handle remains selectable for EP0 while an associated
claim keeps its function open. The getter returns the bytes reported by WinUSB
and throws `UsbException` on failure. The setter forwards the caller's bytes unchanged.
Reset clears a stall and resets the toggle, abort cancels pending I/O on the
selected pipe, and flush discards WinUSB's cached data.
[WinUSB pipe policies](https://learn.microsoft.com/en-us/windows-hardware/drivers/usbcon/winusb-functions-for-pipe-policy-modification)

Asynchronous FFI replies carry the native result and optional Win32 code and
transfer count in separate fields. The `absent` status represents missing
optional data such as a serial number. `getPipePolicy()` reports a WinUSB
failure as `native_error`, with the original code. Dart translates failures
and delivers any received transfer data before exposing the exception.

## Attachment lifetime

Configuration Manager callbacks queue native events for the thread pool. A
removal notification immediately invalidates the attachment. The session closes
its connections independently of Dart stream subscribers and posts the detach
event after cleanup. Enumeration invalidates all attachments it finds missing
before waiting for their cleanup. A list reply excludes attachments invalidated
before native publication. Device, configuration, interface and endpoint views
from a removed attachment are permanently invalidated. The old device name,
equality and hash remain usable. `toString()` uses an unavailable summary.
Snapshots of the same live attachment compare equal. An attachment that reuses
the name has its own lifetime and compares
unequal to the removed device.
[Configuration Manager notifications](https://learn.microsoft.com/en-us/windows/win32/api/cfgmgr32/nf-cfgmgr32-cm_register_notification)

The streams broadcast runtime events without replay. Enumerate devices to
obtain the initial list. Attach events report observed transitions, so the
attachment may already be invalid by the time a listener receives the event.
The pool posts events to the root isolate's receive port. Session retirement
rejects new operations and schedules notification and connection cleanup.
When Dart receives the retirement notification for a replaced session, it
fails pending calls, discards queued transfers, closes the port and closes
both streams. Later calls in that isolate cannot create a replacement session.
Repeated connection close remains safe after retirement.
Worker calls can complete in a different order from submission. Await dependent
operations such as `claimInterface()` before `setInterface()`.

Releasing an interface cancels and drains its pending operations before freeing
its handle. The last release drains the function, including device-recipient
control transfers. Other claims on the file keep their I/O during a nonfinal
release. Connection close and detach reject new submissions, fail request
waiters and discard unassigned queued results. Native handle teardown waits
for terminal I/O, independent of Dart consumption. A driver that does not
complete cancellation can delay cleanup.

## Verification

Run the native descriptor and session tests from the repository root in Visual
Studio Developer PowerShell. Set `DART_SDK_DIR` to the Dart SDK inside your
Flutter installation.

```powershell
cmake -S windows/tests -B build/windows-tests -A x64 "-DDART_SDK_DIR=C:/path/to/flutter/bin/cache/dart-sdk"
cmake --build build/windows-tests --config Debug
ctest --test-dir build/windows-tests -C Debug --output-on-failure
```

CTest registers the descriptor test and nine separate session scenarios. To
rerun one scenario, select it by name, for example:

```powershell
ctest --test-dir build/windows-tests -C Debug -R '^usb_session_transfer_routing_and_drain$' --output-on-failure
```

Build or run the [diagnostic example](../example/README.md#windows-x64) with
Flutter and the Windows C++ toolchain. The standard smoke test checks discovery
and rejects the synthetic device paths. The selected-device case reads real
metadata. The [FFI fixture tests](../example/README.md#windows-ffi-fixture)
cover diagnostics, bulk and control slices, queued request lifecycle and
device events without USB hardware. The failed-bind run checks removal of
the native registry entry and reuse of the original failure. The session
test starts two listeners during binding and replaces the session through
the registrar. This exercises retirement independently of an actual Flutter
hot restart. The native session tests cover descriptor
recovery, routing, isolation across devices and functions, and notification
ordering during discovery.

On suitable hardware, verify claims, release, alternate settings, device and
associated interface descriptors, and power policy round trips. Composite
hardware with multiple interfaces in one function is needed
to check shared handles and native exclusivity across connections. Verify EP0
and endpoint policy round trips, device and associated-interface control, and
direct and queued bulk and interrupt reads and writes. Check byte counts for
immediate and deferred WinUSB completions, cancellation during release, close
and unplug, and fresh device views after reconnecting.
