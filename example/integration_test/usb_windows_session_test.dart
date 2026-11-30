import 'dart:async';
import 'dart:io';

import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  testWidgets('A replaced Windows session closes both device streams', (
    _,
  ) async {
    final manager = UsbManager();
    await manager.getDeviceList();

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

    await detachedDone.future.timeout(const Duration(seconds: 5));
    attached.resume();
    await attachedDone.future.timeout(const Duration(seconds: 5));
  }, skip: !Platform.isWindows);
}
