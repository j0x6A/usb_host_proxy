/// Categories of failures reported by USB operations.
enum UsbErrorType {
  /// The operation or backend rejected an argument.
  argument,

  /// An argument falls outside its bounds or the supplied capacity is too small.
  range,

  /// The operation requires a different resource state.
  state,

  /// The platform or backend does not support the operation or option.
  unsupported,

  /// The operation reported an elapsed deadline.
  timeout,

  /// The diagnostics establish no more specific category.
  other,
}

/// A failure reported by a USB operation.
final class UsbException implements Exception {
  const UsbException(
    this.message, {
    required this.type,
    this.value = 0,
    required this.source,
  });

  final UsbErrorType type;

  /// Diagnostic text for the failure, including any secondary diagnostics.
  final String message;

  /// The numeric diagnostic identified by [source].
  ///
  /// This can be an argument, a backend status or error code, a return value,
  /// or a byte count. False and null failures use zero in the absence of a
  /// numeric diagnostic. A reported byte count can also be zero.
  final int value;

  /// The operation and diagnostic origin. Use this to interpret [value].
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
