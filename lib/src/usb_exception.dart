/// Categories of failures reported by USB operations.
enum UsbErrorType { argument, range, state, unsupported, timeout, other }

/// A failure reported by a USB operation.
final class UsbException implements Exception {
  const UsbException(
    this.message, {
    required this.type,
    this.value = 0,
    required this.source,
  });

  final UsbErrorType type;
  final String message;

  /// The numeric result, error code or byte count identified by [source].
  /// Failed boolean or null results and failures without a number use zero.
  final int value;

  /// The operation and origin that identify the meaning of [value].
  final String source;

  @override
  String toString() => 'UsbException(${type.name}, $source, $value): $message';
}

void checkUsbRange(int value, int min, int max, String name, String operation) {
  if (value < min || value > max) {
    throw UsbException(
      '$name must be between $min and $max',
      type: UsbErrorType.range,
      value: value,
      source: '$operation/Dart/$name',
    );
  }
}
