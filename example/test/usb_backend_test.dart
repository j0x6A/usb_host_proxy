import 'dart:io';
import 'dart:isolate';

import 'package:flutter_test/flutter_test.dart';
import 'package:usb_host_proxy/src/android/android_usb.dart';
import 'package:usb_host_proxy/src/windows/windows_usb.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

void main() {
  test('UsbException preserves the diagnostic source and native code', () {
    const source =
        'UsbDeviceConnection.getDescriptor/Windows/WinUsb_GetDescriptor/GetLastError';
    const error = UsbException(
      'Could not read the WinUSB descriptor',
      type: UsbErrorType.range,
      source: source,
      value: 122,
    );
    expect(error, isA<Exception>());
    expect(error, isNot(isA<Error>()));
    expect(error.type, UsbErrorType.range);
    expect(error.message, 'Could not read the WinUSB descriptor');
    expect(error.value, 122);
    expect(error.source, source);
    expect(
      error.toString(),
      allOf(contains(source), contains('122'), contains(error.message)),
    );
    expect(const UsbException('Unavailable', type: UsbErrorType.other, source: source).value, 0);
  });

  group('Fallbacks on platforms without a backend', () {
    test(
      'managers preserve empty streams and independent mutable lists',
      () async {
        final first = UsbManager();
        final second = UsbManager();
        expect(await first.deviceAttached.toList(), isEmpty);
        expect(await first.deviceDetached.toList(), isEmpty);
        final devices = await first.getDeviceList();
        devices['local'] = _UnusedDevice();
        expect(await first.getDeviceList(), isEmpty);
        expect(await second.getDeviceList(), isEmpty);
      },
    );

    test(
      'permission fallbacks and unsupported open leave the argument untouched',
      () async {
        final manager = UsbManager();
        final device = _UnusedDevice();
        expect(await manager.hasPermission(device), isFalse);
        expect(await manager.requestPermission(device), isFalse);
        await expectLater(
          manager.openDevice(device),
          throwsA(isA<UsbException>().having((error) => error.type, 'type', UsbErrorType.unsupported)),
        );
      },
    );

    test('name and ID conversions preserve their placeholder values', () async {
      expect(await UsbDevice.getDeviceIdFromName(''), -1);
      expect(await UsbDevice.getDeviceIdFromName('/dev/bus/usb/001/002'), -1);
      expect(await UsbDevice.getDeviceNameFromId(-1), isNull);
      expect(await UsbDevice.getDeviceNameFromId(0), isNull);
    });
  }, skip: Platform.isAndroid || Platform.isWindows);

  test(
    'backend singletons are available before JNI or Windows DLL binding',
    () {
      final android = AndroidUsb.instance;
      final windows = WindowsUsb.instance;
      expect(identical(android, AndroidUsb.instance), isTrue);
      expect(identical(windows, WindowsUsb.instance), isTrue);
    },
  );

  test('Management rejects background isolates before native binding', () async {
    final outcomes = await Isolate.run(() async {
      // Construction must succeed even here. Actual USB access still rejects
      // a background isolate before JNI callbacks or DLL lookups.
      final android = AndroidUsb.instance;
      final windows = WindowsUsb.instance;
      final device = _UnusedDevice();
      final operations = <Future<Object?> Function()>[
        android.getDeviceList,
        () => android.hasPermission(device),
        () => android.requestPermission(device),
        () => android.openDevice(device),
        windows.getDeviceList,
        () => windows.openDevice(device),
        () => windows.deviceId('unused'),
        () => windows.deviceName(1),
      ];
      final results = <String>[];
      for (final operation in operations) {
        final Future<Object?> result;
        try {
          result = operation();
        } catch (_) {
          results.add('synchronous failure');
          continue;
        }
        try {
          await result;
          results.add('unexpected success');
        } on UsbException catch (error) {
          if (error.type != UsbErrorType.state) rethrow;
          results.add(error.message);
        }
      }
      for (final stream in [
        () => android.deviceAttached,
        () => android.deviceDetached,
        () => windows.deviceAttached,
        () => windows.deviceDetached,
      ]) {
        try {
          stream();
          results.add('unexpected stream');
        } on UsbException catch (error) {
          if (error.type != UsbErrorType.state) rethrow;
          results.add(error.message);
        }
      }
      return results;
    });
    expect(
      outcomes,
      List.filled(12, 'USB objects must be used in the engine root isolate'),
    );
  });
}

/// Any descriptor access would reveal an unintended change to placeholder routing.
final class _UnusedDevice implements UsbDevice {
  @override
  dynamic noSuchMethod(Invocation invocation) => throw StateError(
    'Unexpected descriptor access: ${invocation.memberName}',
  );
}
