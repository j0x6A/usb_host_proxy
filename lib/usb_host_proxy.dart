/// USB host device discovery and management for Android and Windows x64.
///
/// Android uses JNI for USB host operations, events and transfers. Windows uses
/// Dart FFI for discovery, descriptors, events, and WinUSB management and I/O.
///
/// Android USB Host classes and protocol constants are represented without
/// UsbAccessory. Management workers handle opening, serial reads, interface and
/// configuration changes, and close. Enumeration, permission checks, descriptor
/// getters and FD/raw reads still call JNI synchronously. Events use streams.
/// `requestPermission()` returns the decision. The caller can also submit a
/// native reply intent with `requestPermissionWithPendingIntent()`.
///
/// Observed device removal invalidates all related descriptor views and starts
/// connection cleanup. A removed device's name, equality and hash remain
/// available. Descriptor `toString()` uses an unavailable summary. JNI
/// references to inert views may remain until Dart GC. The manager and event
/// receivers stay active until the engine session ends, including while the
/// device list is empty.
///
/// Java overloads share one Dart method with named optional arguments. Static
/// UsbDevice name/ID conversions use getDeviceIdFromName/getDeviceNameFromId
/// because their Android names are already used by instance methods in Dart.
/// Transfers start on session workers and operate on Uint8List slices. Windows
/// completes pending I/O through the Windows thread pool. An IN transfer
/// copies the received prefix into the caller's view. [UsbRequest]
/// queues bulk or interrupt transfers and the connection receives completions.
/// USB operations report known failures with [UsbException].
///
/// Android Parcelable members (CREATOR, describeContents, writeToParcel and
/// inherited parcel flags) are not part of this cross-platform API.
///
/// References:
/// https://developer.android.com/reference/android/hardware/usb/package-summary
/// https://learn.microsoft.com/en-us/windows/win32/api/winusb/
library;

export 'src/usb_configuration.dart' show UsbConfiguration;
export 'src/usb_constants.dart' show UsbConstants;
export 'src/usb_device.dart' show UsbDevice;
export 'src/usb_device_connection.dart' show UsbDeviceConnection;
export 'src/usb_endpoint.dart' show UsbEndpoint;
export 'src/usb_exception.dart' show UsbErrorType, UsbException;
export 'src/usb_interface.dart' show UsbInterface;
export 'src/usb_manager.dart' show UsbManager;
export 'src/usb_request.dart' show UsbRequest;
