import 'dart:typed_data';

/// Checks a slice before staging it for a native USB transfer.
int checkedTransferLength(
  Uint8List? buffer,
  int offset,
  int? length, {
  required bool input,
  required int maximum,
}) {
  final size = buffer?.length ?? 0;
  RangeError.checkValueInInterval(offset, 0, size, 'offset');
  final count = length ?? size - offset;
  RangeError.checkValueInInterval(count, 0, size - offset, 'length');
  RangeError.checkValueInInterval(count, 0, maximum, 'length');
  if (input && count > 0) {
    final target = buffer!;
    try {
      target[offset] = target[offset]; // Uint8List has no writability query.
    } on UnsupportedError {
      throw ArgumentError(
        'A non-empty USB IN transfer requires a writable buffer',
      );
    }
  }
  return count;
}
