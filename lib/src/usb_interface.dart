import 'usb_endpoint.dart';

/// USB interface descriptor.
///
/// Each descriptor represents one interface/alternate-setting combination.
/// Reading it neither claims the interface nor selects that alternate setting.
/// Android views share their device's lifetime and Java clears the descriptor on
/// invalidation. Windows views refer to the cached descriptor snapshot for the
/// current attachment. After observed removal or session termination, reads throw
/// Java's `IllegalStateException` as `JThrowable` on Android and [StateError] on Windows.
abstract class UsbInterface {
  /// Returns bAlternateSetting.
  int getAlternateSetting();

  /// Returns an endpoint by descriptor index, not endpoint address.
  /// [index] is zero-based and must be less than [getEndpointCount].
  UsbEndpoint getEndpoint(int index);

  /// Returns the number of endpoint descriptors.
  int getEndpointCount();

  /// Returns bInterfaceNumber, not the interface's list index.
  int getId();

  /// Returns bInterfaceClass.
  int getInterfaceClass();

  /// Returns bInterfaceProtocol.
  int getInterfaceProtocol();

  /// Returns bInterfaceSubClass.
  int getInterfaceSubclass();

  /// Returns the interface name, if available.
  String? getName();
}
