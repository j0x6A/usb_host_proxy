import 'dart:io';
import 'dart:typed_data';

import 'package:flutter/services.dart' show MethodChannel;
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:jni/jni.dart' show JObject;
import 'package:usb_host_proxy/usb_host_proxy.dart';

import 'windows_usb_fixture.dart';

const _deadline = Duration(seconds: 5);
const _usbTimeoutMs = 100;

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();
  final fixture = windowsFixtureEnabled;

  if (fixture &&
      Platform.environment['USB_HOST_PROXY_FFI_BIND_FAILURE'] == 'true') {
    testWidgets('Failed bind releases the session and preserves the error', (
      _,
    ) async {
      final controls = WindowsUsbFixture();
      final messenger =
          TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
      const channel = MethodChannel('usb_host_proxy/windows');
      final native = MethodChannel(
        channel.name,
        channel.codec,
        messenger.delegate,
      );
      final sessions = <int>[];
      // Forward to the real registrar so we can observe the exact ID before bind.
      messenger.setMockMethodCallHandler(channel, (call) async {
        expect(call.method, 'getSession');
        final id = (await native.invokeMethod<int>(call.method))!;
        sessions.add(id);
        expect(controls.sessionRegistered(id), isTrue);
        return id;
      });
      addTearDown(() => messenger.setMockMethodCallHandler(channel, null));

      final failure = throwsA(
        isA<UsbException>()
            .having((error) => error.type, 'type', UsbErrorType.other)
            .having((error) => error.value, 'CONFIGRET', 0x33)
            .having(
              (error) => error.message,
              'message',
              'Could not register Windows USB hub notifications',
            )
            .having(
              (error) => error.source,
              'source',
              'UsbManager.getDeviceList/Windows/'
                  'CM_Register_Notification/CONFIGRET',
            ),
      );
      final manager = UsbManager();
      final attached = manager.deviceAttached;
      final detached = manager.deviceDetached;
      expect(sessions, isEmpty);
      await Future.wait([
        expectLater(manager.getDeviceList(), failure),
        expectLater(attached.first, failure),
        expectLater(detached.first, failure),
      ]).timeout(_deadline);
      expect(controls.sessionRegistered(sessions.single), isFalse);
      await expectLater(UsbManager().getDeviceList().timeout(_deadline), failure);
      expect(sessions, hasLength(1));
    });
    return;
  }

  testWidgets('Synchronous FFI preserves diagnostics without a native code', (
    _,
  ) async {
    final devices = await UsbManager().getDeviceList();
    expect(
      devices.keys,
      unorderedEquals([windowsFixtureDeviceName, windowsFixtureUnavailableName]),
    );
    final unavailable = devices[windowsFixtureUnavailableName]!;
    expect(unavailable.getDeviceName(), windowsFixtureUnavailableName);
    expect(
      unavailable.getSpeed,
      throwsA(
        isA<UsbException>()
            .having(
              (error) => error.message,
              'message',
              'USB device descriptor unavailable',
            )
            .having((error) => error.value, 'native code', 0)
            .having(
              (error) => error.source,
              'source',
              'UsbDevice.getSpeed/Windows/UsbSession::Call',
            ),
      ),
    );
    expect(
      devices[windowsFixtureDeviceName]!.getSpeed(),
      UsbConstants.UsbHighSpeed,
    );
  }, skip: !fixture);

  testWidgets('WinUSB diagnostics survive the Dart receive port', (_) async {
    final manager = UsbManager();
    final device = await _device(manager);
    final (connection, intf) = await _claim(manager, device);
    await expectLater(
      connection.getCurrentAlternateSetting(intf),
      throwsA(
        isA<UsbException>()
            .having(
              (error) => error.message,
              'message',
              'Could not read the WinUSB alternate setting',
            )
            .having((error) => error.value, 'native code', 0xe0000225)
            .having(
              (error) => error.source,
              'source',
              'UsbDeviceConnection.getCurrentAlternateSetting/Windows/'
                  'WinUsb_GetCurrentAlternateSetting/GetLastError',
            ),
      ),
    );
  }, skip: !fixture);

  testWidgets('Direct bulk transfers preserve slices and native counts', (
    _,
  ) async {
    final controls = WindowsUsbFixture()..usePipe();
    final manager = UsbManager();
    final (connection, intf) = await _claim(manager, await _device(manager));
    final input = intf.getEndpoint(2);
    final output = intf.getEndpoint(1);
    expect(input.getType(), UsbConstants.USB_ENDPOINT_XFER_BULK);
    expect(output.getType(), UsbConstants.USB_ENDPOINT_XFER_BULK);

    final target = Uint8List.fromList([10, 11, 12, 13, 14, 15, 16, 17]);
    final inputView = Uint8List.sublistView(target, 1, 7);
    expect(
      await connection.bulkTransfer(input, inputView, offset: 2, length: 3),
      1,
    );
    expect(target, [10, 11, 12, 0x63, 14, 15, 16, 17]);

    final source = Uint8List.fromList([20, 21, 22, 0xfe, 0x51, 0x42, 26, 27]);
    final before = controls.outTransfers;
    final sent = connection.bulkTransfer(
      output,
      Uint8List.sublistView(source, 1, 7).asUnmodifiableView(),
      offset: 2,
      length: 3,
    );
    source[3] = 23;
    expect(await sent, 1);
    expect(controls.outTransfers, before + 1);
    expect(source, [20, 21, 22, 23, 0x51, 0x42, 26, 27]);

    target[3] = 13;
    controls.setReadMode(WindowsReadMode.refused);
    await expectLater(
      connection.bulkTransfer(input, inputView, offset: 2, length: 3),
      throwsA(isA<UsbException>()
          .having((error) => error.value, 'Win32 code', 31)
          .having((error) => error.source, 'source', endsWith('/WinUsb_ReadPipe/GetLastError'))),
    );
    expect(target, [10, 11, 12, 13, 14, 15, 16, 17]);

    controls.setReadMode(WindowsReadMode.pending);
    final elapsed = Stopwatch()..start();
    await expectLater(
      connection
          .bulkTransfer(
            input,
            inputView,
            offset: 2,
            length: 3,
            timeout: _usbTimeoutMs,
          )
          .timeout(
            _deadline,
            onTimeout: () => fail('bulkTransfer exceeded the test deadline'),
          ),
      throwsA(_abortedTransfer),
    );
    expect(elapsed.elapsedMilliseconds, greaterThanOrEqualTo(_usbTimeoutMs));
    expect(target, [10, 11, 12, 13, 14, 15, 16, 17]);
  }, skip: !fixture);

  testWidgets('Direct control transfers preserve the SETUP packet and data', (
    _,
  ) async {
    final controls = WindowsUsbFixture();
    final manager = UsbManager();
    final (connection, _) = await _claim(manager, await _device(manager));
    final target = Uint8List.fromList([1, 2, 3, 4, 5, 6, 7, 8]);
    expect(
      await connection.controlTransfer(
        0xc0,
        0x36,
        0xa127,
        0x5ec4,
        Uint8List.sublistView(target, 1, 7),
        offset: 2,
        length: 3,
      ),
      2,
    );
    expect(target, [1, 2, 3, 0x5a, 0xb7, 6, 7, 8]);

    final source = Uint8List.fromList([9, 8, 7, 0xa8, 0x3c, 0x91, 3, 2]);
    final before = controls.outTransfers;
    final sent = connection.controlTransfer(
      0x40,
      0x59,
      0x72b3,
      0xc96d,
      Uint8List.sublistView(source, 1, 7).asUnmodifiableView(),
      offset: 2,
      length: 3,
    );
    source[4] = 6;
    expect(await sent, 1);
    expect(controls.outTransfers, before + 1);
    expect(source, [9, 8, 7, 0xa8, 6, 0x91, 3, 2]);
  }, skip: !fixture);

  testWidgets('Windows API reports argument, claim and connection state', (
    _,
  ) async {
    final manager = UsbManager();
    final device = await _device(manager);
    final deviceId = device.getDeviceId();
    expect(deviceId, isNot(-1));
    expect(
      await manager.getDeviceList(),
      containsPair(windowsFixtureDeviceName, device),
    );
    expect(
      await UsbDevice.getDeviceIdFromName(windowsFixtureDeviceName),
      deviceId,
    );
    expect(
      await UsbDevice.getDeviceNameFromId(deviceId),
      windowsFixtureDeviceName,
    );

    final first = await _open(manager, device);
    final second = await _open(manager, device);
    final intf = device.getInterface(0);
    await expectLater(manager.hasPermission(device), _throwsUsb(UsbErrorType.unsupported));
    await expectLater(manager.requestPermission(device), _throwsUsb(UsbErrorType.unsupported));
    await expectLater(
      manager.requestPermissionWithPendingIntent(device, _UnusedIntent()),
      _throwsUsb(UsbErrorType.unsupported),
    );
    await expectLater(first.getFileDescriptor(), _throwsUsb(UsbErrorType.unsupported));
    await expectLater(
      first.claimInterface(intf, force: true),
      _throwsUsb(UsbErrorType.unsupported),
    );

    final requiresClaim = throwsA(
      isA<UsbException>().having((error) => error.type, 'type', UsbErrorType.state).having(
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
      first.getPipePolicy(intf, null, UsbConstants.PIPE_TRANSFER_TIMEOUT),
      requiresClaim,
    );
    await expectLater(
      first.setPipePolicy(
        intf,
        null,
        UsbConstants.PIPE_TRANSFER_TIMEOUT,
        Uint8List(4),
      ),
      requiresClaim,
    );
    await expectLater(
      first.controlTransfer(0x40, 0, 0, 0, null, winUsbInterface: intf),
      requiresClaim,
    );
    await expectLater(first.setInterface(intf), requiresClaim);
    await expectLater(first.releaseInterface(intf), _throwsUsb(UsbErrorType.state));
    final inactive = device.getConfiguration(1).getInterface(0);
    await expectLater(
      first.claimInterface(inactive),
      throwsA(
        isA<UsbException>()
            .having((error) => error.type, 'type', UsbErrorType.state)
            .having((error) => error.value, 'false result', 0)
            .having((error) => error.message, 'message', contains('Active configuration is 1'))
            .having(
              (error) => error.source,
              'source',
              endsWith('/Connection::Claim/inactive configuration/false result'),
            ),
      ),
    );

    await expectLater(
      first.getDescriptor(intf, 3, 0, languageId: 0x10000, length: 18),
      _throwsUsb(UsbErrorType.range),
    );
    await expectLater(
      first.getDescriptor(intf, 1, 0, length: -1),
      _throwsUsb(UsbErrorType.range),
    );
    await expectLater(first.getPowerPolicy(intf, 0x100000000), _throwsUsb(UsbErrorType.range));
    await expectLater(
      first.setPowerPolicy(intf, -1, Uint8List(1)),
      _throwsUsb(UsbErrorType.range),
    );

    await _expectNoCompletion(first);
    final endpoint = intf.getEndpoint(0);
    final request = UsbRequest();
    await request.initialize(first, endpoint);
    expect(request.getEndpoint(), same(endpoint));
    await expectLater(request.queue(null), requiresClaim);
    expect(await request.cancel(), isFalse);
    await request.close();
    expect(await first.getRawDescriptors(), isNull);

    await first.close().timeout(_deadline);
    await first.close().timeout(_deadline);
    await expectLater(first.getRawDescriptors(), _throwsUsb(UsbErrorType.state));
    await second.claimInterface(intf);
    final competing = await _open(manager, device);
    await expectLater(
      competing.claimInterface(intf),
      throwsA(
        isA<UsbException>()
            .having((error) => error.type, 'type', UsbErrorType.other)
            .having((error) => error.value, 'Win32 code', 32)
            .having(
              (error) => error.source,
              'source',
              endsWith('/last failed probe/CreateFileW/GetLastError'),
            ),
      ),
    );
    expect(await second.getDescriptor(intf, 1, 0, length: 18), [1, 0, 0, 0, 3]);
    expect(await second.getDescriptor(intf, 1, 0, length: 0), isEmpty);
    await expectLater(
      second.getDescriptor(intf, 1, 0, length: 1),
      throwsA(
        isA<UsbException>()
            .having((error) => error.type, 'type', UsbErrorType.range)
            .having((error) => error.value, 'Win32 code', 122)
            .having((error) => error.source, 'source', endsWith('/WinUsb_GetDescriptor/GetLastError')),
      ),
    );
    await expectLater(
      second.getDescriptor(intf, 0xff, 0xfe, length: 4),
      throwsA(
        isA<UsbException>()
            .having((error) => error.type, 'type', UsbErrorType.other)
            .having((error) => error.value, 'reported size', 5)
            .having((error) => error.source, 'source', endsWith('/WinUsb_GetDescriptor/reported size')),
      ),
    );
    final controls = WindowsUsbFixture();
    final pipe = intf.getEndpoint(2);
    for (final (operation, call) in [
      (WindowsPipeOperation.reset, second.resetPipe),
      (WindowsPipeOperation.abort, second.abortPipe),
      (WindowsPipeOperation.flush, second.flushPipe),
    ]) {
      await call(intf, pipe);
      expect(
        controls.takePipeCall(operation, 3, 0x84),
        isTrue,
        reason: 'Expected one native ${operation.name} on interface 3, pipe 0x84',
      );
    }
    const policy = UsbConstants.AUTO_CLEAR_STALL;
    expect(await second.getPipePolicy(intf, pipe, policy), [0]);
    await second.setPipePolicy(intf, pipe, policy, Uint8List.fromList([1]));
    expect(await second.getPipePolicy(intf, pipe, policy), [1]);
    await expectLater(
      second.getPipePolicy(intf, pipe, 0),
      throwsA(isA<UsbException>()
          .having((error) => error.type, 'type', UsbErrorType.argument)
          .having((error) => error.value, 'Win32 code', 87)
          .having((error) => error.message, 'message', 'Could not read the WinUSB pipe policy')
          .having((error) => error.source, 'source', endsWith('/WinUsb_GetPipePolicy/GetLastError'))),
    );
  }, skip: !fixture);

  testWidgets('Two accepted requests can complete in a different order', (
    _,
  ) async {
    final controls = WindowsUsbFixture()..usePipe();
    final manager = UsbManager();
    final (connection, intf) = await _claim(manager, await _device(manager));
    final interrupt = intf.getEndpoint(0);
    final bulk = intf.getEndpoint(2);
    final held = UsbRequest();
    final ready = UsbRequest();
    final heldBytes = Uint8List.fromList([1, 2, 3, 4, 5, 6]);
    final readyBytes = Uint8List.fromList([7, 8, 9]);
    await held.initialize(connection, interrupt);
    await ready.initialize(connection, bulk);

    controls.setReadMode(WindowsReadMode.pending);
    final heldView = Uint8List.sublistView(heldBytes, 1, 5);
    await held.queue(heldView, offset: 1, length: 2);
    final elapsed = Stopwatch()..start();
    await _expectNoCompletion(connection, timeout: _usbTimeoutMs);
    expect(elapsed.elapsedMilliseconds, greaterThanOrEqualTo(_usbTimeoutMs));
    await expectLater(held.queue(heldView), _throwsUsb(UsbErrorType.state));
    await expectLater(held.initialize(connection, bulk), _throwsUsb(UsbErrorType.state));
    expect(held.getEndpoint(), same(interrupt));

    controls.setReadMode(WindowsReadMode.inlineResult);
    await ready.queue(readyBytes, offset: 1);
    expect(await ready.cancel(), isFalse);
    await expectLater(ready.close(), _throwsUsb(UsbErrorType.state));
    expect(ready.transferredLength, isNull);
    expect(readyBytes, [7, 8, 9]);
    expect(await connection.requestWait(timeout: 5000), same(ready));
    expect(ready.transferredLength, 1);
    expect(readyBytes, [7, 0x63, 9]);
    expect(held.transferredLength, isNull);
    expect(heldBytes, [1, 2, 3, 4, 5, 6]);

    controls.completeRead(0x24);
    expect(await connection.requestWait(timeout: 5000), same(held));
    expect(held.transferredLength, 1);
    expect(heldBytes, [1, 2, 0x24, 4, 5, 6]);
    await _expectNoCompletion(connection);
    await held.close();
    await ready.close();
  }, skip: !fixture);

  testWidgets('Concurrent Windows waits expire and receive independently', (
    _,
  ) async {
    final controls = WindowsUsbFixture()..usePipe();
    final manager = UsbManager();
    final (connection, intf) = await _claim(manager, await _device(manager));
    final held = UsbRequest();
    final ready = UsbRequest();
    final heldBytes = Uint8List(1);
    final readyBytes = Uint8List(1);
    await held.initialize(connection, intf.getEndpoint(0));
    await ready.initialize(connection, intf.getEndpoint(2));
    controls.setReadMode(WindowsReadMode.pending);
    await held.queue(heldBytes).timeout(_deadline);

    Future<Object?> waitForRequest({int? timeout}) =>
        connection.requestWait(timeout: timeout).then<Object?>(
          (request) => request,
          onError: (Object error) => error,
        );

    final registrations = controls.waitRegistrations;
    final longWait = waitForRequest(timeout: 30_000);
    // The short wait must rearm a timer that already has a later deadline.
    await controls.waitForRegistrations(registrations + 1, _deadline);
    final elapsed = Stopwatch()..start();
    await _expectNoCompletion(connection, timeout: _usbTimeoutMs);
    expect(controls.waitRegistrations, registrations + 2);
    expect(elapsed.elapsedMilliseconds, greaterThanOrEqualTo(_usbTimeoutMs));

    final nextWait = waitForRequest();
    // Only the two still-pending waits can see the completions below.
    await controls.waitForRegistrations(registrations + 3, _deadline);
    controls.setReadMode(WindowsReadMode.inlineResult);
    await ready.queue(readyBytes).timeout(_deadline);
    controls.completeRead(0x24);

    expect(
      await Future.wait([longWait, nextWait]).timeout(_deadline),
      unorderedEquals([same(held), same(ready)]),
    );
    expect(held.transferredLength, 1);
    expect(ready.transferredLength, 1);
    expect(heldBytes, [0x24]);
    expect(readyBytes, [0x63]);
    await _expectNoCompletion(connection);
    await held.close();
    await ready.close();
  }, skip: !fixture);

  testWidgets('A refused or canceled transfer leaves its request reusable', (
    _,
  ) async {
    final controls = WindowsUsbFixture()..usePipe();
    final manager = UsbManager();
    final (connection, intf) = await _claim(manager, await _device(manager));
    final request = UsbRequest();
    await request.initialize(connection, intf.getEndpoint(0));
    await request.queue(Uint8List(1));
    expect(await connection.requestWait(timeout: 5000), same(request));
    expect(request.transferredLength, 1);

    final bytes = Uint8List.fromList([1, 2, 3]);
    controls.setReadMode(WindowsReadMode.refused);
    await expectLater(
      request.queue(bytes, offset: 1),
      throwsA(isA<UsbException>().having((error) => error.value, 'Win32 code', 31)),
    );
    expect(await request.cancel(), isFalse);
    await _expectNoCompletion(connection);
    expect(request.transferredLength, 1);
    expect(bytes, [1, 2, 3]);

    controls.setReadMode(WindowsReadMode.pending);
    await request.queue(bytes, offset: 1);
    expect(await request.cancel(), isTrue);
    await expectLater(request.close(), _throwsUsb(UsbErrorType.state));
    expect(request.transferredLength, 1);
    expect(await connection.requestWait(timeout: 5000), same(request));
    expect(() => request.transferredLength, throwsA(_abortedTransfer));
    expect(bytes, [1, 2, 3]);
    await _expectNoCompletion(connection);

    controls.setReadMode(WindowsReadMode.failedCompletion);
    await request.queue(bytes, offset: 1);
    controls.completeRead(0x24);
    expect(await connection.requestWait(timeout: 5000), same(request));
    expect(bytes, [1, 0x24, 3]);
    expect(
      () => request.transferredLength,
      throwsA(isA<UsbException>()
          .having((error) => error.type, 'type', UsbErrorType.timeout)
          .having((error) => error.value, 'bytes transferred', 1)
          .having((error) => error.message, 'message', contains('Win32 error 121'))
          .having((error) => error.source, 'source', endsWith('/WinUsb_GetOverlappedResult/GetLastError/bytes transferred'))),
    );

    controls.setReadMode(WindowsReadMode.inlineResult);
    await request.queue(null);
    expect(await connection.requestWait(timeout: 5000), same(request));
    expect(request.transferredLength, 0);

    final output = intf.getEndpoint(1);
    await request.initialize(connection, output);
    expect(request.getEndpoint(), same(output));
    await request.queue(Uint8List.fromList([0xfe, 0x51, 0x42]));
    expect(request.transferredLength, 0);
    expect(await connection.requestWait(timeout: 5000), same(request));
    expect(request.transferredLength, 1);
    await request.close();
  }, skip: !fixture);

  for (final detach in [false, true]) {
    final action = detach ? 'Detach' : 'Close';
    testWidgets('$action discards pending and unreceived requests', (_) async {
      final controls = WindowsUsbFixture()..usePipe();
      final manager = UsbManager();
      final device = await _device(manager);
      final (connection, intf) = await _claim(manager, device);
      final ready = UsbRequest();
      final held = UsbRequest();
      final readyBytes = Uint8List.fromList([1, 2, 3]);
      final heldBytes = Uint8List.fromList([4, 5, 6]);
      final input = intf.getEndpoint(0);
      await ready.initialize(connection, input);
      await held.initialize(connection, input);
      await ready.queue(readyBytes);
      controls.setReadMode(WindowsReadMode.pending);
      await held.queue(heldBytes);
      // The second submission has reached WinUSB, after the inline completion
      // on this connection. The test deliberately leaves both unreceived.

      final id = device.getDeviceId();
      final hash = device.hashCode;
      var absent = false;
      addTearDown(() {
        if (absent) controls.setDevicePresent(true);
      });
      if (detach) {
        final event = manager.deviceDetached.first.timeout(_deadline);
        controls.setDevicePresent(false);
        absent = true;
        final removed = await event;
        expect(removed, device);
        expect(removed.getDeviceName(), windowsFixtureDeviceName);
        expect(removed.hashCode, hash);
        expect(removed.getSpeed, _throwsUsb(UsbErrorType.state));
        expect(
          await manager.getDeviceList(),
          isNot(contains(windowsFixtureDeviceName)),
        );
      } else {
        await connection.close().timeout(_deadline);
      }

      await expectLater(connection.getRawDescriptors(), _throwsUsb(UsbErrorType.state));
      expect(readyBytes, [1, 2, 3]);
      expect(heldBytes, [4, 5, 6]);
      for (final request in [ready, held]) {
        expect(request.transferredLength, isNull);
        expect(request.getEndpoint(), isNull);
        expect(await request.cancel(), isFalse);
      }
      await ready.close();
      controls.releasePipe();

      var current = device;
      if (detach) {
        final event = manager.deviceAttached.first.timeout(_deadline);
        controls.setDevicePresent(true);
        absent = false;
        current = await event;
        expect(current.getDeviceName(), windowsFixtureDeviceName);
        expect(current.getDeviceId(), isNot(id));
        expect(current, isNot(device));
        expect(await _device(manager), current);
        expect(device.getSpeed, _throwsUsb(UsbErrorType.state));
      }
      final (next, nextInterface) = await _claim(manager, current);
      final reusedBytes = Uint8List(1);
      await held.initialize(next, nextInterface.getEndpoint(2));
      await held.queue(reusedBytes);
      expect(await next.requestWait(timeout: 5000), same(held));
      expect(held.transferredLength, 1);
      expect(reusedBytes, [0x63]);
      await held.close();
    }, skip: !fixture);
  }
}

Future<UsbDevice> _device(UsbManager manager) async {
  final devices = await manager.getDeviceList().timeout(_deadline);
  expect(devices, contains(windowsFixtureDeviceName));
  return devices[windowsFixtureDeviceName]!;
}

Future<UsbDeviceConnection> _open(UsbManager manager, UsbDevice device) async {
  final connection = await manager.openDevice(device).timeout(_deadline);
  addTearDown(() => connection.close().timeout(_deadline));
  return connection;
}

Future<(UsbDeviceConnection, UsbInterface)> _claim(
  UsbManager manager,
  UsbDevice device,
) async {
  final connection = await _open(manager, device);
  final intf = device.getInterface(0);
  await connection.claimInterface(intf).timeout(_deadline);
  return (connection, intf);
}

Future<void> _expectNoCompletion(
  UsbDeviceConnection connection, {
  int timeout = 0,
}) => expectLater(
  connection.requestWait(timeout: timeout).timeout(
    _deadline,
    onTimeout: () =>
        fail('requestWait(timeout: $timeout) exceeded the test deadline'),
  ),
  _throwsUsb(UsbErrorType.timeout),
);

Matcher _throwsUsb(UsbErrorType type) =>
    throwsA(isA<UsbException>().having((error) => error.type, 'type', type));

final _abortedTransfer = isA<UsbException>()
    .having((error) => error.type, 'type', UsbErrorType.other)
    .having(
      (error) => error.source.endsWith('/bytes transferred')
          ? error.value == 0 && error.message.contains('Win32 error 995')
          : error.value == 995,
      'cancellation diagnostics',
      isTrue,
    );

final class _UnusedIntent implements JObject {
  @override
  dynamic noSuchMethod(Invocation invocation) =>
      throw StateError('Windows accessed an Android permission intent');
}
