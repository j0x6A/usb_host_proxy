/// A native USB failure reported across a boundary that cannot throw it directly.
final class UsbException implements Exception {
  const UsbException(this.message, {this.value, required this.source});

  final String message;

  /// The original error code, when one is available.
  final int? value;

  /// The public operation, backend, and known origin of the failure and code.
  final String source;

  @override
  String toString() =>
      'UsbException($source${value == null ? '' : ', $value'}): $message';
}
