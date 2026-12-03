import 'dart:async';
import 'dart:io';

import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

import 'windows_usb_fixture.dart';

const _deadline = Duration(seconds: 5);

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  testWidgets('A replaced Windows session closes both device streams', (
    _,
  ) async {
    final manager = UsbManager();
    final devices = await manager.getDeviceList();
    UsbDeviceConnection? connection;
    Future<void>? pendingCheck;
    UsbRequest? request;
    final target = Uint8List.fromList([1, 2, 3]);
    if (windowsFixtureEnabled) {
      final controls = WindowsUsbFixture()..usePipe();
      final device = devices[windowsFixtureDeviceName]!;
      final opened = await manager.openDevice(device);
      connection = opened;
      addTearDown(() => opened.close().timeout(_deadline));
      final intf = device.getInterface(0);
      await opened.claimInterface(intf).timeout(_deadline);
      request = UsbRequest();
      await request.initialize(opened, intf.getEndpoint(0));
      controls.setReadMode(WindowsReadMode.pending);
      await request.queue(target).timeout(_deadline);
      await expectLater(request.close(), _throwsUsb(UsbErrorType.state));
      final registrations = controls.waitRegistrations;
      pendingCheck = expectLater(opened.requestWait(), _throwsUsb(UsbErrorType.state));
      await controls.waitForRegistrations(registrations + 1, _deadline);
    }

    final attachedDone = Completer<void>();
    final detachedDone = Completer<void>();
    final attached = manager.deviceAttached.listen(
      (_) {},
      onDone: attachedDone.complete,
    );
    final detached = manager.deviceDetached.listen(
      (_) {},
      onDone: detachedDone.complete,
    );
    addTearDown(attached.cancel);
    addTearDown(detached.cancel);

    attached.pause();
    const channel = MethodChannel('usb_host_proxy/windows');
    expect(await channel.invokeMethod<int>('getSession'), isNotNull);

    await detachedDone.future.timeout(_deadline);
    attached.resume();
    await attachedDone.future.timeout(_deadline);
    if (connection != null) {
      await pendingCheck!.timeout(
        _deadline,
        onTimeout: () => fail('The pending wait survived session replacement'),
      );
      await request!.close();
      expect(target, [1, 2, 3]);
      await expectLater(connection.getRawDescriptors(), _throwsUsb(UsbErrorType.state));
      await connection.close();
      await connection.close();
    }
  }, skip: !Platform.isWindows);
}

Matcher _throwsUsb(UsbErrorType type) =>
    throwsA(isA<UsbException>().having((error) => error.type, 'type', type));
