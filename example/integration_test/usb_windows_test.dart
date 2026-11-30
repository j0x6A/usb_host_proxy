import 'dart:async';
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
    await expectLater(
      first.requestWait(timeout: 0),
      throwsA(isA<TimeoutException>()),
    );
    if (device.getInterfaceCount() != 0) {
      final intf = device.getInterface(0);
      final requiresClaim = throwsA(
        isA<StateError>().having(
          (error) => error.message,
          'message',
          'Not possible before claimInterface under Windows x64',
        ),
      );
      await expectLater(first.getCurrentAlternateSetting(intf), requiresClaim);
      await expectLater(
        first.getDescriptor(intf, 1, 0, length: 18),
        requiresClaim,
      );
      await expectLater(
        first.getPowerPolicy(intf, UsbConstants.AUTO_SUSPEND),
        requiresClaim,
      );
      await expectLater(
        first.setPowerPolicy(intf, UsbConstants.AUTO_SUSPEND, Uint8List(1)),
        requiresClaim,
      );
      await expectLater(
        first.getDescriptor(intf, 3, 0, languageId: 0x10000, length: 18),
        throwsRangeError,
      );
      await expectLater(
        first.getDescriptor(intf, 1, 0, length: -1),
        throwsRangeError,
      );
      await expectLater(
        first.getPowerPolicy(intf, 0x100000000),
        throwsRangeError,
      );
      await expectLater(
        first.setPowerPolicy(intf, -1, Uint8List(1)),
        throwsRangeError,
      );
      await expectLater(
        first.getPipePolicy(intf, null, UsbConstants.PIPE_TRANSFER_TIMEOUT),
        throwsStateError,
      );
      await expectLater(
        first.setPipePolicy(
          intf,
          null,
          UsbConstants.PIPE_TRANSFER_TIMEOUT,
          Uint8List(4),
        ),
        throwsStateError,
      );
      await expectLater(
        first.controlTransfer(0x40, 0, 0, 0, null, winUsbInterface: intf),
        throwsStateError,
      );
      await expectLater(first.claimInterface(intf, force: true), unsupported);
      await expectLater(first.setInterface(intf), requiresClaim);
      for (var i = 0; i < intf.getEndpointCount(); i++) {
        final endpoint = intf.getEndpoint(i);
        final type = endpoint.getType();
        if (type != UsbConstants.USB_ENDPOINT_XFER_BULK &&
            type != UsbConstants.USB_ENDPOINT_XFER_INT) {
          continue;
        }
        final request = UsbRequest();
        expect(await request.initialize(first, endpoint), isTrue);
        expect(request.getEndpoint(), same(endpoint));
        await expectLater(request.queue(null), throwsStateError);
        expect(await request.cancel(), isFalse);
        await request.close();
        break;
      }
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
