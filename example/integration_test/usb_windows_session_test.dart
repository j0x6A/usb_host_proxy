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

  testWidgets('Managers share one binding and retirement ends it permanently', (
    _,
  ) async {
    final manager = UsbManager();
    final other = UsbManager();
    final attachedDone = Completer<void>();
    final detachedDone = Completer<void>();
    final attached = manager.deviceAttached.listen(
      (_) {},
      onDone: attachedDone.complete,
    );
    final detached = other.deviceDetached.listen(
      (_) {},
      onDone: detachedDone.complete,
    );
    addTearDown(attached.cancel);
    addTearDown(detached.cancel);

    // Both subscriptions and enumeration overlap the first native bind.
    final devices = await manager.getDeviceList();
    UsbDeviceConnection? connection;
    Future<void>? pendingCheck;
    UsbRequest? request;
    final target = Uint8List.fromList([1, 2, 3]);
    if (windowsFixtureEnabled) {
      final controls = WindowsUsbFixture()..usePipe();
      final device = devices[windowsFixtureDeviceName]!;
      final snapshot = (await other.getDeviceList())[windowsFixtureDeviceName]!;
      expect(snapshot, device);
      expect(snapshot.hashCode, device.hashCode);
      final opened = await other.openDevice(device);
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

    attached.pause();
    const channel = MethodChannel('usb_host_proxy/windows');
    expect(await channel.invokeMethod<int>('getSession'), isNotNull);

    await detachedDone.future.timeout(_deadline);
    attached.resume();
    await attachedDone.future.timeout(_deadline);
    await expectLater(
      UsbManager().getDeviceList().timeout(_deadline),
      _throwsUsb(UsbErrorType.state),
    );
    expect(await other.deviceAttached.isEmpty.timeout(_deadline), isTrue);
    expect(await manager.deviceDetached.isEmpty.timeout(_deadline), isTrue);
    if (connection != null) {
      await pendingCheck!.timeout(
        _deadline,
        onTimeout: () => fail('The pending wait survived session replacement'),
      );
      final device = devices[windowsFixtureDeviceName]!;
      expect(device.getDeviceName(), windowsFixtureDeviceName);
      expect(device.getDeviceId, _throwsUsb(UsbErrorType.state));
      await expectLater(other.openDevice(device), _throwsUsb(UsbErrorType.state));
      expect(request!.getEndpoint(), isNull);
      expect(await request.cancel(), isFalse);
      await request.close();
      expect(target, [1, 2, 3]);
      await expectLater(connection.getRawDescriptors(), _throwsUsb(UsbErrorType.state));
      await connection.close();
      await connection.close();
    }
  }, skip: !Platform.isWindows);
}

Matcher _throwsUsb(UsbErrorType type) =>
    throwsA(isA<UsbException>().having((error) => error.type, 'type', type));
