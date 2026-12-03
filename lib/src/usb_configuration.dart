import 'usb_interface.dart';

/// USB configuration descriptor.
///
/// This is descriptor information, not the connection's selected configuration.
/// Android reads the original framework object through JNI; Windows reads its
/// cached descriptor snapshot. Device removal or session termination invalidates
/// the view and its saved child objects. Further reads throw Java's
/// `IllegalStateException` as `JThrowable` on Android and [StateError] on Windows.
abstract class UsbConfiguration {
  /// Returns bConfigurationValue, not the configuration's list index.
  int getId();

  /// Returns an interface by descriptor index.
  /// [index] is zero-based and less than [getInterfaceCount], not an interface ID.
  UsbInterface getInterface(int index);

  /// Returns the number of interface descriptors, including alternate settings.
  int getInterfaceCount();

  /// Maximum power consumption in milliamps.
  ///
  /// Windows uses the USB operating speed when available to interpret the
  /// descriptor. Android returns the framework's reported value.
  int getMaxPower();

  /// Returns the configuration name, if available.
  String? getName();

  /// Indicates whether remote wakeup is supported.
  bool isRemoteWakeup();

  /// Indicates whether the configuration is self-powered.
  bool isSelfPowered();
}
