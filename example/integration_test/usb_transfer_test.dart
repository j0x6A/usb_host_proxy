import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:jni/jni.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

import 'android_transfer_fixture.dart';

const _illegalArgument = 'java.lang.IllegalArgumentException';
const _illegalState = 'java.lang.IllegalStateException';
const _timeout = 'java.util.concurrent.TimeoutException';

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();
  final manager = UsbManager();
  late AndroidTransferFixture fixture;
  late UsbDeviceConnection connection;
  late UsbEndpoint input;
  late UsbEndpoint output;
  late UsbEndpoint unsupported;
  const deadline = androidFixtureDeadline;

  Future<int> control(
    int request,
    Uint8List? buffer, {
    int type = 0x40,
    int offset = 0,
    int? length,
    int timeout = 0,
  }) => connection.controlTransfer(
    type,
    request,
    0x1234,
    0x4321,
    buffer,
    offset: offset,
    length: length,
    timeout: timeout,
  );

  setUpAll(() {
    fixture = AndroidTransferFixture();
  });

  setUp(() async {
    fixture.action('prepare');
    final device = (await manager.getDeviceList()).values.single;
    final intf = device.getInterface(0);
    input = intf.getEndpoint(0);
    output = intf.getEndpoint(1);
    unsupported = intf.getEndpoint(2);
    connection = await manager.openDevice(device);
    addTearDown(() async {
      fixture.action('resumeTransfer');
      await connection.close().timeout(deadline);
    });
  });

  testWidgets('descriptor indexes and IDs fit the Android JNI argument', (
    _,
  ) async {
    final device = (await manager.getDeviceList()).values.single;
    final configuration = device.getConfiguration(0);
    final intf = configuration.getInterface(0);
    expect(device.toString(), 'framework USB device');

    const oversized = 0x100000000;
    expect(() => device.getConfiguration(oversized), _throwsUsb(UsbErrorType.range));
    expect(() => device.getInterface(oversized), _throwsUsb(UsbErrorType.range));
    expect(() => configuration.getInterface(oversized), _throwsUsb(UsbErrorType.range));
    expect(() => intf.getEndpoint(oversized), _throwsUsb(UsbErrorType.range));
    await expectLater(
      UsbDevice.getDeviceNameFromId(oversized),
      _throwsUsb(UsbErrorType.range),
    );
  });

  testWidgets('permission submission and WinUSB options on Android', (_) async {
    final device = (await manager.getDeviceList()).values.single;
    final intf = device.getInterface(0);
    final unsupported = throwsA(
      isA<UsbException>().having((error) => error.type, 'type', UsbErrorType.unsupported).having(
        (error) => error.message,
        'message',
        'Unsupported feature under Android',
      ),
    );
    final intent = fixture.permissionIntent();
    addTearDown(intent.release);
    await manager.requestPermissionWithPendingIntent(device, intent);
    final wrongIntent = 'not a PendingIntent'.toJString();
    addTearDown(wrongIntent.release);
    await expectAndroidError(
      manager.requestPermissionWithPendingIntent(device, wrongIntent),
      _illegalArgument,
    );
    fixture.verifyPermissionSubmission(intent);
    fixture.action('grantNextPermission');
    expect(
      await manager.requestPermission(device).timeout(
        deadline,
        onTimeout: () => fail('JNI permission request exceeded the test deadline'),
      ),
      isTrue,
    );
    expect(device.getSpeed, unsupported);
    await expectLater(
      connection.controlTransfer(
        0x40,
        3,
        0x1234,
        0x4321,
        null,
        winUsbInterface: intf,
      ),
      unsupported,
    );
    await expectLater(connection.getCurrentAlternateSetting(intf), unsupported);
    await expectLater(
      connection.getDescriptor(intf, 1, 0, length: 18),
      unsupported,
    );
    await expectLater(
      connection.getPowerPolicy(intf, UsbConstants.AUTO_SUSPEND),
      unsupported,
    );
    await expectLater(
      connection.setPowerPolicy(intf, UsbConstants.AUTO_SUSPEND, Uint8List(1)),
      unsupported,
    );
    await expectLater(
      connection.getPipePolicy(intf, null, UsbConstants.PIPE_TRANSFER_TIMEOUT),
      unsupported,
    );
    await expectLater(
      connection.setPipePolicy(
        intf,
        null,
        UsbConstants.PIPE_TRANSFER_TIMEOUT,
        Uint8List(4),
      ),
      unsupported,
    );
  });

  testWidgets('claimInterface forwards the original interface and force flag', (
    _,
  ) async {
    final device = (await manager.getDeviceList()).values.single;
    final intf = device.getInterface(0);
    await connection.claimInterface(intf, force: true).timeout(deadline);
    expect(fixture.count('forcedClaimCount'), 1);
  });

  testWidgets('bulk and control copy only the received prefix of a view', (
    _,
  ) async {
    final bulk = Uint8List.fromList([10, 11, 12, 13, 14, 15, 16]);
    expect(
      await connection.bulkTransfer(
        input,
        Uint8List.sublistView(bulk, 1, 6),
        offset: 1,
        length: 3,
        timeout: 91,
      ),
      2,
    );
    expect(bulk, [10, 11, 0x80, 0xff, 14, 15, 16]);

    final bytes = Uint8List.fromList([20, 21, 22, 23, 24, 25]);
    expect(
      await control(
        1,
        Uint8List.sublistView(bytes, 1, 5),
        type: 0xc0,
        offset: 1,
        timeout: 93,
      ),
      2,
    );
    expect(bytes, [20, 21, 0x80, 0xff, 24, 25]);
  });

  testWidgets('OUT snapshots its slice and accepts read-only sources', (
    _,
  ) async {
    final bulk = Uint8List.fromList([0, 1, 0xfe, 0x51, 0x42, 2, 3]);
    final sent = connection.bulkTransfer(
      output,
      Uint8List.sublistView(bulk, 1, 5),
      offset: 1,
      timeout: 92,
    );
    bulk[2] = 0;
    expect(await sent, 1);

    final bytes = Uint8List.fromList([0, 0xfe, 0x51, 0x42, 2]);
    expect(
      await control(
        2,
        bytes.asUnmodifiableView(),
        offset: 1,
        length: 3,
        timeout: 94,
      ),
      1,
    );
    expect(bytes, [0, 0xfe, 0x51, 0x42, 2]);
  });

  testWidgets('preserves zero results and Android transfer diagnostics', (
    _,
  ) async {
    expect(await control(3, null), 0);
    expect(await control(7, Uint8List(0).asUnmodifiableView(), type: 0xc0), 0);
    final bytes = Uint8List.fromList([1, 2, 3]);
    await expectLater(
      control(6, bytes, type: 0xc0, timeout: 95),
      throwsA(isA<UsbException>()
          .having((error) => error.type, 'type', UsbErrorType.other)
          .having((error) => error.value, 'value', -7)
          .having((error) => error.source, 'source', endsWith('/Android/negative result'))),
    );
    expect(bytes, [1, 2, 3]);
    await expectAndroidError(
      control(4, null),
      'java.lang.NumberFormatException',
      message: 'invalid setup',
      javaFrame: 'TransferFixture.rejectSetup',
      cause: 'fixture rejected the setup packet',
    );
    await expectAndroidError(
      control(5, null),
      'java.lang.SecurityException',
      message: 'USB access denied',
    );
  });

  testWidgets(
    'rejects invalid slices, read-only IN and out-of-range JNI ints',
    (_) async {
      await expectLater(control(3, null, offset: 1), _throwsUsb(UsbErrorType.range));
      await expectLater(control(3, null, length: 1), _throwsUsb(UsbErrorType.range));
      await expectLater(
        connection.bulkTransfer(input, Uint8List(3), offset: 2, length: 2),
        _throwsUsb(UsbErrorType.range),
      );
      await expectLater(
        connection.bulkTransfer(input, Uint8List(3).asUnmodifiableView()),
        _throwsUsb(UsbErrorType.argument),
      );
      await expectLater(
        control(3, null, timeout: 0x80000000),
        _throwsUsb(UsbErrorType.range),
      );
      await expectLater(control(0x80000000, null), _throwsUsb(UsbErrorType.range));
    },
  );

  testWidgets(
    'queued transfers return their original request and buffer slice',
    (_) async {
      final receive = UsbRequest();
      final send = UsbRequest();
      final context = Object();
      receive.setClientData(context);
      await receive.initialize(connection, input);
      await send.initialize(connection, output);
      expect(receive.getEndpoint(), same(input));
      expect(receive.transferredLength, isNull);
      final target = Uint8List.fromList([10, 11, 12, 13, 14, 15, 16]);
      final source = Uint8List.fromList([0, 0, 0xfe, 0x51, 0x42, 0]);
      await receive.queue(
        Uint8List.sublistView(target, 1, 6),
        offset: 1,
        length: 3,
      );
      final sent = send.queue(
        Uint8List.sublistView(source, 1, 5).asUnmodifiableView(),
        offset: 1,
      );
      source[2] = 0;
      await sent;
      expect(target, [10, 11, 12, 13, 14, 15, 16]);

      expect(await connection.requestWait(timeout: 0), same(send));
      expect(send.transferredLength, 1);
      expect(await connection.requestWait(timeout: 0), same(receive));
      expect(receive.transferredLength, 2);
      expect(target, [10, 11, 0x80, 0xff, 14, 15, 16]);
      expect(receive.getClientData(), same(context));
      await receive.close();
      await send.close();
    },
  );

  testWidgets('failed reinitialization leaves the idle request unbound', (
    _,
  ) async {
    final request = UsbRequest();
    await request.initialize(connection, input);
    await expectLater(
      request.initialize(connection, unsupported),
      throwsA(
        isA<UsbException>()
            .having((error) => error.type, 'type', UsbErrorType.other)
            .having((error) => error.value, 'false result', 0)
            .having(
              (error) => error.source,
              'source',
              'UsbRequest.initialize/Android/framework/false result',
            ),
      ),
    );
    expect(request.getEndpoint(), isNull);
    await expectLater(request.queue(null), _throwsUsb(UsbErrorType.state));
    await request.initialize(connection, output);
    expect(request.getEndpoint(), same(output));

    await request.queue(null);
    expect(await request.cancel(), isTrue);
    await expectAndroidError(request.close(), _illegalState);
    await expectLater(
      request.initialize(connection, input),
      throwsA(
        androidError(_illegalState).having(
          (error) => error.source,
          'source',
          'UsbRequest.initialize/Android/UsbHostProxy.Request.close/$_illegalState',
        ),
      ),
    );
    expect(request.getEndpoint(), same(output));
    expect(await connection.requestWait(timeout: 0), same(request));
    expect(request.transferredLength, 0);
    await Future.wait([request.close(), request.close()]);
    expect(await request.cancel(), isFalse);
    expect(request.getEndpoint(), isNull);
    await request.initialize(connection, input);
    await request.close();
  });

  testWidgets('rebinding moves an idle request to the new connection', (
    _,
  ) async {
    final device = (await manager.getDeviceList()).values.single;
    final nextConnection = await manager.openDevice(device);
    addTearDown(nextConnection.close);
    final request = UsbRequest();
    await request.initialize(connection, input);
    await request.initialize(nextConnection, output);
    await connection.close();
    expect(request.getEndpoint(), same(output));
    await request.queue(null);
    expect(await nextConnection.requestWait(timeout: 0), same(request));
    await request.close();
  });

  testWidgets(
    'queued IN validates slices and distinguishes timeout from native null',
    (_) async {
      final request = UsbRequest();
      await request.initialize(connection, input);
      await expectLater(request.queue(null, offset: 1), _throwsUsb(UsbErrorType.range));
      await expectLater(
        request.queue(Uint8List(1).asUnmodifiableView()),
        _throwsUsb(UsbErrorType.argument),
      );
      await expectLater(
        connection.requestWait(timeout: -1),
        _throwsUsb(UsbErrorType.range),
      );
      for (final timeout in [0, 20]) {
        await expectAndroidError(
          connection.requestWait(timeout: timeout).timeout(
            deadline,
            onTimeout: () => fail('JNI requestWait exceeded the test deadline'),
          ),
          _timeout,
        );
      }
      await request.queue(Uint8List(0).asUnmodifiableView());
      fixture.action('failNextWait');
      await expectLater(
        connection.requestWait(timeout: 0),
        throwsA(isA<UsbException>()
            .having((error) => error.type, 'type', UsbErrorType.other)
            .having((error) => error.value, 'value', 0)
            .having((error) => error.source, 'source', endsWith('/Android/null result'))),
      );
      // The queued request is available immediately, so Java forwards the full budget.
      const waitTimeout = 1000;
      expect(
        await connection.requestWait(timeout: waitTimeout).timeout(deadline),
        same(request),
      );
      expect(fixture.lastTimedWaitTimeout, waitTimeout);
      expect(request.transferredLength, 0);
      await request.close();
    },
  );

  testWidgets('one submission satisfies one waiter and close wakes the other', (
    _,
  ) async {
    final request = UsbRequest();
    await request.initialize(connection, input);
    final waits = [
      for (var i = 0; i < 2; i++)
        connection.requestWait().then<Object?>(
          (value) => value,
          onError: (Object error) => error,
        ),
    ];
    await request.queue(null);
    expect(await Future.any(waits).timeout(deadline), same(request));
    await connection.close().timeout(deadline);
    final results = await Future.wait(waits).timeout(deadline);
    expect(results, unorderedEquals([same(request), androidError(_illegalState)]));
    expect(fixture.count('untimedWaitCount'), 1);
    await request.close();
  });

  for (final detach in [false, true]) {
    testWidgets(
      'queued requests are discarded by ${detach ? 'detach' : 'close'} without a wait',
      (_) async {
        final request = UsbRequest();
        final target = Uint8List.fromList([1, 2, 3]);
        await request.initialize(connection, input);
        await request.queue(target);
        if (detach) {
          fixture.action('removeDevice');
          expect(await manager.getDeviceList(), isEmpty);
        }
        await connection.close().timeout(deadline);
        expect(target, [1, 2, 3]);
        expect(request.transferredLength, isNull);
        expect(request.getEndpoint(), isNull);
        expect(await request.cancel(), isFalse);
        await request.close();
      },
    );
  }

  for (final detach in [false, true]) {
    testWidgets('admitted bulk outlives ${detach ? 'detach' : 'close'}', (
      _,
    ) async {
      final bulk = connection.bulkTransfer(input, null);
      // Attach a handler before awaiting anything else so early JNI failures
      // are attributed to this transfer.
      final bulkCheck = expectLater(bulk, completion(0));
      try {
        await fixture.waitForBulkEntry();
        expect(await control(3, null).timeout(deadline), 0);

        if (detach) {
          fixture.action('removeDevice');
          expect(await manager.getDeviceList(), isEmpty);
          await expectAndroidError(
            connection.bulkTransfer(input, null),
            _illegalState,
          );
        }
        var closeCompleted = false;
        final closed = connection.close().then((_) => closeCompleted = true);
        await expectAndroidError(control(3, null), _illegalState);
        expect(closeCompleted, isFalse);
        fixture.action('resumeTransfer');
        await bulkCheck.timeout(deadline);
        await closed.timeout(deadline);
      } finally {
        fixture.action('resumeTransfer');
      }
    });
  }
}

Matcher _throwsUsb(UsbErrorType type) =>
    throwsA(isA<UsbException>().having((error) => error.type, 'type', type));
