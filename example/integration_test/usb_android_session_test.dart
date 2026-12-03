import 'dart:async';

import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

import 'android_transfer_fixture.dart';

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();
  const illegalState = 'java.lang.IllegalStateException';
  const deadline = androidFixtureDeadline;

  testWidgets('JNI delivers USB receiver events and ends the disposed session', (
    _,
  ) async {
    final fixture = AndroidTransferFixture()..action('prepare');
    final manager = UsbManager();
    final original = (await manager.getDeviceList()).values.single;
    final name = original.getDeviceName();
    final hash = original.hashCode;

    final attaches = StreamIterator(manager.deviceAttached);
    final detaches = StreamIterator(manager.deviceDetached);
    addTearDown(attaches.cancel);
    addTearDown(detaches.cancel);
    final firstAttach = attaches.moveNext();
    final firstDetach = detaches.moveNext();

    fixture.action('attachDevice');
    expect(await firstAttach.timeout(deadline), isTrue);
    final attached = attaches.current;
    expect(attached.getDeviceName(), name);
    expect(attached, original);
    expect(attached.getInterfaceCount(), 1);

    fixture.action('detachDevice');
    expect(await firstDetach.timeout(deadline), isTrue);
    final payload = detaches.current;
    expect(await manager.getDeviceList(), isEmpty);
    expect(payload.getDeviceName(), name);
    expect(payload, original);
    expect(payload.hashCode, hash);
    await expectAndroidError(Future.sync(payload.getDeviceId), illegalState);

    fixture.action('prepare');
    final replacement = (await manager.getDeviceList())[name]!;
    final connection = await manager.openDevice(replacement);
    addTearDown(() => connection.close().timeout(deadline));
    final endpoint = replacement.getInterface(0).getEndpoint(0);
    final pending = expectAndroidError(
      connection.bulkTransfer(endpoint, null).timeout(deadline),
      illegalState,
    );
    try {
      await fixture.waitForBulkEntry();
      fixture.dispose();
      await pending;
      expect(
        await attaches.moveNext().timeout(deadline),
        isFalse,
        reason: 'Unexpected second attach event',
      );
      expect(
        await detaches.moveNext().timeout(deadline),
        isFalse,
        reason: 'Unexpected second detach event',
      );
      await expectLater(manager.getDeviceList(), throwsA(isA<UsbException>().having((error) => error.type, 'type', UsbErrorType.state)));
    } finally {
      fixture.action('resumeTransfer');
    }
  });
}
