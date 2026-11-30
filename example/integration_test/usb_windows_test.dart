import 'dart:io';
import 'dart:typed_data';

import 'package:flutter/foundation.dart' show debugPrint;
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:jni/jni.dart' show JObject;
import 'package:usb_host_proxy/usb_host_proxy.dart';

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  testWidgets('Windows plugin discovery and logical connection smoke test', (
    tester,
  ) async {
    final manager = UsbManager();
    expect(manager.deviceAttached.isBroadcast, isTrue);
    expect(manager.deviceDetached.isBroadcast, isTrue);
    final devices = await manager.getDeviceList();
    debugPrint(
      'Windows USB smoke test enumerated ${devices.length} device(s).',
    );
    for (final entry in devices.entries) {
      expect(entry.value.getDeviceName(), entry.key);
    }
    // The host may expose no devices. Discovery and engine registration still run.
    if (devices.isEmpty) return;

    final device = devices.values.first;
    expect(
      await manager.getDeviceList(),
      containsPair(device.getDeviceName(), device),
    );
    expect(
      await UsbDevice.getDeviceIdFromName(device.getDeviceName()),
      device.getDeviceId(),
    );
    expect(
      await UsbDevice.getDeviceNameFromId(device.getDeviceId()),
      device.getDeviceName(),
    );
    device.isWinUsbSupported();
    expect(device.getSpeed(), isNonNegative);
    expect(device.toString(), contains('vendorId=0x'));

    final first = (await manager.openDevice(device))!;
    addTearDown(first.close);
    final second = (await manager.openDevice(device))!;
    addTearDown(second.close);
    expect(second, isNot(same(first)));

    final raw = await first.getRawDescriptors();
    expect(await second.getRawDescriptors(), raw);
    if (raw != null) {
      expect(raw.length, greaterThanOrEqualTo(18));
      expect(raw.take(2), [18, 1]);
      expect(raw[8] | (raw[9] << 8), device.getVendorId());
      expect(raw[10] | (raw[11] << 8), device.getProductId());
      expect(raw[17], device.getConfigurationCount());
    }
    expect(await second.getSerial(), await device.getSerialNumber());

    final unsupported = throwsA(
      isA<UnsupportedError>().having(
        (error) => error.message,
        'message',
        'Unsupported feature under Windows x64',
      ),
    );
    await expectLater(manager.hasPermission(device), unsupported);
    await expectLater(manager.requestPermission(device), unsupported);
    await expectLater(
      manager.requestPermissionWithPendingIntent(device, _UnusedIntent()),
      unsupported,
    );
    await expectLater(first.getFileDescriptor(), unsupported);
    if (device.getInterfaceCount() != 0) {
      final intf = device.getInterface(0);
      await expectLater(first.getCurrentAlternateSetting(intf), unsupported);
      await expectLater(
        first.getDescriptor(intf, 1, 0, length: 18),
        unsupported,
      );
      await expectLater(
        first.getPowerPolicy(intf, UsbConstants.AUTO_SUSPEND),
        unsupported,
      );
      await expectLater(
        first.setPowerPolicy(intf, UsbConstants.AUTO_SUSPEND, Uint8List(1)),
        unsupported,
      );
      await expectLater(
        first.getPipePolicy(intf, null, UsbConstants.PIPE_TRANSFER_TIMEOUT),
        unsupported,
      );
      await expectLater(
        first.setPipePolicy(
          intf,
          null,
          UsbConstants.PIPE_TRANSFER_TIMEOUT,
          Uint8List(4),
        ),
        unsupported,
      );
      await expectLater(
        first.controlTransfer(0x40, 0, 0, 0, null, winUsbInterface: intf),
        unsupported,
      );
      await expectLater(first.claimInterface(intf, force: true), unsupported);
      await expectLater(
        first.setInterface(intf),
        throwsA(
          isA<StateError>().having(
            (error) => error.message,
            'message',
            'Not possible before claimInterface under Windows x64',
          ),
        ),
      );
    }

    await first.close();
    await first.close();
    await expectLater(first.getRawDescriptors(), throwsStateError);
    expect(await second.getRawDescriptors(), raw);
  }, skip: !Platform.isWindows);
}

final class _UnusedIntent implements JObject {
  @override
  dynamic noSuchMethod(Invocation invocation) =>
      throw StateError('Windows accessed an Android permission intent');
}
