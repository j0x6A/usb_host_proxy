import 'dart:typed_data';

import 'usb_exception.dart';

/// Checks a slice before staging it for a native USB transfer.
int checkedTransferLength(
  Uint8List? buffer,
  int offset,
  int? length, {
  required String operation,
  required bool input,
  required int maximum,
}) {
  final size = buffer?.length ?? 0;
  checkUsbRange(offset, 0, size, 'offset', operation);
  final count = length ?? size - offset;
  checkUsbRange(count, 0, size - offset, 'length', operation);
  checkUsbRange(count, 0, maximum, 'length', operation);
  if (input && count > 0) {
    final target = buffer!;
    try {
      target[offset] = target[offset]; // Uint8List has no writability query.
    } on UnsupportedError {
      throw UsbException(
        'A non-empty USB IN transfer requires a writable buffer',
        type: UsbErrorType.argument,
        source: '$operation/Dart/buffer',
      );
    }
  }
  return count;
}
