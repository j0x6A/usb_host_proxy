import 'dart:io';

import 'android/android_usb.dart';
import 'usb_configuration.dart';
import 'usb_interface.dart';
import 'windows/windows_usb.dart';

/// Physical USB device descriptors and platform identity.
///
/// Android views refer to original framework descriptors while the device is
/// present. Observed detach/absence or session termination clears those references.
/// Windows views refer to the session's attachment snapshot, which is invalidated
/// on observed removal or session termination. In either backend, every saved
/// device/configuration/interface/endpoint view then fails descriptor access.
/// Android throws a `JThrowable` carrying Java's `IllegalStateException` and
/// Windows throws [StateError]. The name, equality and hash remain available.
/// `toString()` uses an unavailable summary. Dart may retain JNI references to
/// inert Android views until GC. These views hold no USB descriptor after invalidation.
/// A name or platform ID is not a persistent hardware identity and may be reused.
///
/// Android adapters preserve Android's name-based equality and Java name hash:
/// adapters with the same Android name compare equal and have the same native
/// hash, including after name reuse or across sessions. Closed connections and
/// invalidated device views are never revived by equality or name reuse.
/// Equality is between Android adapters, not between a device and its name
/// string or a custom Dart implementation.
/// Windows adapters compare by the native attachment in their engine session.
abstract class UsbDevice {
  /// Returns a configuration by descriptor index.
  ///
  /// [index] is zero-based and must be less than [getConfigurationCount]. It is
  /// not the configuration value returned by [UsbConfiguration.getId].
  UsbConfiguration getConfiguration(int index);

  /// Returns the number of configuration descriptors.
  int getConfigurationCount();

  /// Returns bDeviceClass.
  int getDeviceClass();

  /// Returns the platform device ID.
  int getDeviceId();

  /// Returns the platform device name used as the device-list key.
  ///
  /// Android returns its original name without any plugin-specific suffix.
  /// Windows returns the physical device's discovery interface path.
  /// The immutable name remains available after invalidation.
  String getDeviceName();

  /// Returns bDeviceProtocol.
  int getDeviceProtocol();

  /// Returns bDeviceSubClass.
  int getDeviceSubclass();

  /// Returns an interface by index across all configurations.
  ///
  /// [index] is zero-based and less than [getInterfaceCount], not bInterfaceNumber.
  UsbInterface getInterface(int index);

  /// Returns the number of interfaces across all configurations.
  int getInterfaceCount();

  /// Returns the manufacturer name, if available.
  String? getManufacturerName();

  /// Returns idProduct.
  int getProductId();

  /// Returns the product name, if available.
  String? getProductName();

  /// Returns the serial number, if available.
  ///
  /// Android reads the supplied framework object's serial on a worker after
  /// checking session ownership and device validity. This does not refresh the
  /// descriptor by name. Once Java completes the read, delayed delivery preserves
  /// that result even if the device is subsequently invalidated.
  /// USB permission may be required; failures remain errors, not synthetic null.
  Future<String?> getSerialNumber();

  /// Returns the last operating speed reported by the Windows USB hub.
  ///
  /// The value is a `USB_DEVICE_SPEED` code from `UsbConstants`. SuperSpeed
  /// includes higher speeds when the hub reports them. This cached getter does
  /// not require a WinUSB driver, a connection, or an interface claim.
  /// Throws `UsbException` if the hub snapshot is unavailable, or [StateError]
  /// if the view was invalidated.
  /// On Android, throws [UnsupportedError].
  int getSpeed();

  /// Returns idVendor.
  int getVendorId();

  /// Returns the device release string derived from bcdDevice, not bcdUSB.
  String getVersion();

  /// Whether the last Windows discovery refresh found a WinUSB binding for this
  /// device or one of its functions.
  ///
  /// This does not claim a function or guarantee that a later claim will succeed.
  /// On Android, throws [UnsupportedError].
  bool isWinUsbSupported();

  /// Android's static getDeviceId(String), renamed to avoid an instance conflict.
  /// Android converts the name without enumerating devices. Windows finds the
  /// ID of a present device. Returns -1 when Windows has no match.
  static Future<int> getDeviceIdFromName(String name) async {
    if (Platform.isAndroid) return AndroidUsb.instance.deviceId(name);
    if (Platform.isWindows) return WindowsUsb.instance.deviceId(name);
    return -1;
  }

  /// Android's static getDeviceName(int), renamed to avoid an instance conflict.
  /// Android converts the ID without enumerating devices. Windows finds the
  /// name of a present device. Returns null when Windows has no match.
  static Future<String?> getDeviceNameFromId(int id) async {
    if (Platform.isAndroid) return AndroidUsb.instance.deviceName(id);
    if (Platform.isWindows) return WindowsUsb.instance.deviceName(id);
    return null;
  }
}
