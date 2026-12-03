import 'dart:io';

import 'package:flutter/foundation.dart' show debugPrint;
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

import 'windows_usb_fixture.dart';

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  testWidgets('Windows plugin discovery smoke test', (_) async {
    final manager = UsbManager();
    expect(manager.deviceAttached.isBroadcast, isTrue);
    expect(manager.deviceDetached.isBroadcast, isTrue);
    final devices = await manager.getDeviceList();
    expect(devices, isNot(contains(windowsFixtureDeviceName)));
    expect(devices, isNot(contains(windowsFixtureUnavailableName)));
    debugPrint(
      'Windows USB smoke test enumerated ${devices.length} device(s).',
    );
    for (final entry in devices.entries) {
      expect(entry.value.getDeviceName(), entry.key);
    }
    expect(await UsbDevice.getDeviceIdFromName(''), -1);
    expect(await UsbDevice.getDeviceNameFromId(-1), isNull);
  }, skip: !Platform.isWindows);

  testWidgets('Known Windows device exposes native metadata', (_) async {
    final name = Platform.environment['USB_HOST_PROXY_TEST_DEVICE'];
    if (name == null || name.isEmpty) {
      markTestSkipped(
        'Set USB_HOST_PROXY_TEST_DEVICE to the known device path',
      );
      return;
    }

    final manager = UsbManager();
    final devices = await manager.getDeviceList();
    expect(devices, contains(name));
    final device = devices[name]!;
    debugPrint('Known device WinUSB binding: ${device.isWinUsbSupported()}');
    expect(device.getSpeed(), isNonNegative);
    expect(device.toString(), contains('vendorId=0x'));

    final connection = (await manager.openDevice(device))!;
    addTearDown(connection.close);

    final raw = await connection.getRawDescriptors();
    if (raw == null) fail('The known device must provide its raw descriptors');
    expect(raw.length, greaterThanOrEqualTo(18));
    expect(raw.take(2), [18, 1]);
    expect(raw[8] | (raw[9] << 8), device.getVendorId());
    expect(raw[10] | (raw[11] << 8), device.getProductId());
    expect(raw[17], device.getConfigurationCount());
    expect(await connection.getSerial(), await device.getSerialNumber());
  }, skip: !Platform.isWindows);
}
