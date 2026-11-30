# Windows x64 backend

The Windows backend supports discovery, descriptor access, device events,
logical connections and interface management through C++ and Dart FFI. Each
Flutter engine has a native USB session shared by its `UsbManager` instances.
Use it from the engine's root Dart isolate. The Flutter registrar provides the session ID, Dart
holds opaque view references, and management operations use FFI. Session
binding, discovery, native descriptor reads, WinUSB operations and device event
reconciliation run on the shared Windows process thread pool.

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
missing claim throws
`StateError('Not possible before claimInterface under Windows x64')`.
[WinUSB alternate setting API](https://learn.microsoft.com/en-us/windows/win32/api/winusb/nf-winusb-winusb_setcurrentalternatesetting)

`hasPermission()`, `requestPermission()`, `requestPermissionWithPendingIntent()`,
`claimInterface(force: true)`,
`getFileDescriptor()`, `setConfiguration()`, data transfers, queued requests
and the WinUSB connection extensions throw
`UnsupportedError('Unsupported feature under Windows x64')`.
The WinUSB connection extensions include the pipe methods,
`getCurrentAlternateSetting()`, `getDescriptor()`, `getPowerPolicy()` and
`setPowerPolicy()`. `controlTransfer()` remains unsupported with or without
its `winUsbInterface` selector.

For `getPipePolicy()` and `setPipePolicy()`, the interface selects the WinUSB
context. A null endpoint denotes the default control pipe (EP0, `PipeID = 0`).
A descriptor supplies its full `bEndpointAddress`, including direction. WinUSB
determines which policies apply to the selected pipe and how they behave.
[WinUSB pipe policies](https://learn.microsoft.com/en-us/windows-hardware/drivers/usbcon/winusb-functions-for-pipe-policy-modification)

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
rejects new operations and schedules notification and connection cleanup. A
superseded session also fails pending calls if its Dart isolate is still live.
A restarted root isolate binds a fresh session after the old handles close.
Worker calls can complete in a different order from submission. Await dependent
operations such as `claimInterface()` before `setInterface()`.

## Verification

Run the native descriptor and session tests from the repository root in Visual
Studio Developer PowerShell. Set `DART_SDK_DIR` to the Dart SDK inside your
Flutter installation.

```powershell
cmake -S windows/tests -B build/windows-tests -A x64 "-DDART_SDK_DIR=C:/path/to/flutter/bin/cache/dart-sdk"
cmake --build build/windows-tests --config Debug
ctest --test-dir build/windows-tests -C Debug --output-on-failure
```

Build or run the [diagnostic example](../example/README.md#windows-x64) with
Flutter and the Windows C++ toolchain. The Windows smoke test checks discovery,
the public error contract and two independent logical connections when the
host exposes a USB device. Verify interface claims, release and alternate
settings separately with suitable hardware. Composite hardware with multiple
interfaces in one function is needed to check shared handles and native
exclusivity across connections. Physical unplug/replug is needed to check
notifications and invalidation against an actual attachment.
