/// USB endpoint descriptor.
///
/// Describes an endpoint; it does not own an open connection or submit transfers.
/// Android reads values from the framework descriptor through JNI. Windows reads
/// the cached descriptor snapshot for the current attachment. Observed removal or
/// session termination invalidates the view. Further reads throw Java's
/// `IllegalStateException` as `JThrowable` on Android and [StateError] on Windows.
abstract class UsbEndpoint {
  /// Returns bEndpointAddress, including its direction bit.
  int getAddress();

  /// Returns bmAttributes.
  int getAttributes();

  /// Returns USB_DIR_IN or USB_DIR_OUT.
  int getDirection();

  /// Returns the endpoint number without its direction bit.
  int getEndpointNumber();

  /// Returns the raw bInterval value.
  int getInterval();

  /// Returns wMaxPacketSize.
  int getMaxPacketSize();

  /// Returns the transfer type encoded in bmAttributes.
  int getType();
}
