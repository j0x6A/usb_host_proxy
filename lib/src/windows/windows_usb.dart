import 'dart:async';
import 'dart:convert';
import 'dart:ffi';
import 'dart:isolate';
import 'dart:typed_data';
import 'dart:ui';

import 'package:flutter/services.dart';

import '../transfer_buffer.dart';
import '../usb_configuration.dart';
import '../usb_constants.dart';
import '../usb_device.dart';
import '../usb_device_connection.dart';
import '../usb_endpoint.dart';
import '../usb_exception.dart';
import '../usb_interface.dart';
import '../usb_request.dart';

Never unsupportedWindowsFeature(String operation) => throw UsbException(
  'Unsupported feature under Windows x64',
  type: UsbErrorType.unsupported,
  source: '$operation/Dart/Windows',
);

/// The root-isolate adapter. C++ owns device state and all connection resources.
final class WindowsUsb {
  static final WindowsUsb instance = WindowsUsb._();
  static const _channel = MethodChannel('usb_host_proxy/windows');

  late final StreamController<UsbDevice> _attached = StreamController.broadcast(
    onListen: () => _listen(_attached, 'UsbManager.deviceAttached'),
  );
  late final StreamController<UsbDevice> _detached = StreamController.broadcast(
    onListen: () => _listen(_detached, 'UsbManager.deviceDetached'),
  );
  Future<_WindowsSession>? _sessionFuture;

  WindowsUsb._();

  Future<_WindowsSession> _session(String operation) =>
      _sessionFuture ??= _bind(operation);

  void _checkEngine(String operation) {
    if (RootIsolateToken.instance == null) {
      throw UsbException(
        'USB objects must be used in the engine root isolate',
        type: UsbErrorType.state,
        source: '$operation/Dart/root isolate',
      );
    }
    if (PlatformDispatcher.instance.engineId == null) {
      throw UsbException(
        'No Flutter engine is attached',
        type: UsbErrorType.state,
        source: '$operation/Dart/engine',
      );
    }
  }

  Future<_WindowsSession> _bind(String operation) async {
    _checkEngine(operation);
    final api = _WindowsApi.instance;
    final int? id;
    try {
      id = await _channel.invokeMethod<int>('getSession');
    } on PlatformException catch (error, stack) {
      if (error.code != 'usb_session') rethrow;
      final code = error.details as int?;
      Error.throwWithStackTrace(
        _WindowsSession._nativeFailure(
          operation,
          code == null ? 'getSession/usb_session' : 'getSession/usb_session/Win32',
          error.message ?? 'Could not create a Windows USB session',
          value: code ?? 0,
        ),
        stack,
      );
    }
    if (id == null) {
      throw UsbException(
        'No Windows USB session is attached',
        type: UsbErrorType.state,
        source: '$operation/Windows/getSession/null result',
      );
    }
    final session = _WindowsSession(
      api,
      id,
      (kind, device) => (kind == 1 ? _attached : _detached).add(device),
      () {
        unawaited(_attached.close());
        unawaited(_detached.close());
      },
    );
    await session.bind(operation);
    return session;
  }

  void _listen(StreamController<UsbDevice> controller, String operation) {
    unawaited(
      _session(operation).then<void>(
        (_) {},
        onError: (Object error, StackTrace stack) {
          if (!controller.isClosed) controller.addError(error, stack);
        },
      ),
    );
  }

  Stream<UsbDevice> get deviceAttached {
    _checkEngine('UsbManager.deviceAttached');
    return _attached.stream;
  }

  Stream<UsbDevice> get deviceDetached {
    _checkEngine('UsbManager.deviceDetached');
    return _detached.stream;
  }

  Future<Map<String, UsbDevice>> getDeviceList() =>
      _getDeviceList(_Operation.list.publicName);

  Future<Map<String, UsbDevice>> _getDeviceList(String operation) async {
    final session = await _session(operation);
    final bytes = (await session.asyncBytes(
      _Operation.list, 0, publicOperation: operation,
    ))!;
    final fields = ByteData.sublistView(bytes);
    final devices = <String, UsbDevice>{};
    var offset = 0;
    while (offset < bytes.length) {
      final id = fields.getInt64(offset, Endian.little);
      final nameLength = fields.getUint32(offset + 8, Endian.little);
      offset += 12;
      final end = offset + nameLength;
      final name = utf8.decode(Uint8List.sublistView(bytes, offset, end));
      devices[name] = _WindowsDevice(session, id, name);
      offset = end;
    }
    return devices;
  }

  Future<int> deviceId(String name) async {
    final devices = await _getDeviceList('UsbDevice.getDeviceIdFromName');
    return (devices[name] as _WindowsDevice?)?._id ?? -1;
  }

  Future<String?> deviceName(int id) async {
    final devices = await _getDeviceList('UsbDevice.getDeviceNameFromId');
    for (final device in devices.values) {
      if ((device as _WindowsDevice)._id == id) return device.getDeviceName();
    }
    return null;
  }

  Future<UsbDeviceConnection> openDevice(UsbDevice device) async {
    final operation = _Operation.open.publicName;
    final session = await _session(operation);
    if (device is! _WindowsDevice || !identical(device._session, session)) {
      throw UsbException(
        'Expected a Windows USB device from this engine',
        type: UsbErrorType.argument,
        source: '$operation/Dart/device',
      );
    }
    final id = session.integer(_Operation.open, device._id);
    return _WindowsConnection(device, id);
  }
}

enum _Operation {
  list(1, 'UsbManager.getDeviceList'),
  deviceInt(2),
  deviceString(3),
  configurationInt(4),
  configurationName(5, 'UsbConfiguration.getName'),
  interfaceInt(6),
  interfaceName(7, 'UsbInterface.getName'),
  endpointInt(8),
  open(9, 'UsbManager.openDevice'),
  claim(10, 'UsbDeviceConnection.claimInterface'),
  release(11, 'UsbDeviceConnection.releaseInterface'),
  setAlternate(12, 'UsbDeviceConnection.setInterface'),
  close(13, 'UsbDeviceConnection.close'),
  serial(14, 'UsbDeviceConnection.getSerial'),
  raw(15, 'UsbDeviceConnection.getRawDescriptors'),
  winUsbSupported(16, 'UsbDevice.isWinUsbSupported'),
  interfacePosition(17, 'UsbDevice.getInterface'),
  deviceSerial(18, 'UsbDevice.getSerialNumber'),
  getAlternate(19, 'UsbDeviceConnection.getCurrentAlternateSetting'),
  connectionActive(20),
  transfer(21, 'UsbDeviceConnection.bulkTransfer'),
  control(22, 'UsbDeviceConnection.controlTransfer'),
  queue(23, 'UsbRequest.queue'),
  cancel(24, 'UsbRequest.cancel'),
  requestWait(25, 'UsbDeviceConnection.requestWait'),
  resetPipe(26, 'UsbDeviceConnection.resetPipe'),
  abortPipe(27, 'UsbDeviceConnection.abortPipe'),
  flushPipe(28, 'UsbDeviceConnection.flushPipe'),
  getPipePolicy(29, 'UsbDeviceConnection.getPipePolicy'),
  setPipePolicy(30, 'UsbDeviceConnection.setPipePolicy'),
  getDescriptor(31, 'UsbDeviceConnection.getDescriptor'),
  getPowerPolicy(32, 'UsbDeviceConnection.getPowerPolicy'),
  setPowerPolicy(33, 'UsbDeviceConnection.setPowerPolicy');

  const _Operation(this.code, [this._publicName]);
  final int code;
  final String? _publicName;

  String get publicName => _publicName!;
}

final class _NativeResult extends Struct {
  @Int32()
  external int status;

  @Int32()
  external int length;

  @Int64()
  external int value;

  external Pointer<Uint8> data;

  external Pointer<Uint8> errorSource;

  @Int32()
  external int errorSourceLength;

  Uint8List get bytes => length == 0 ? Uint8List(0) : data.asTypedList(length);
}

final class _WindowsApi {
  static final instance = _WindowsApi();

  final _library = DynamicLibrary.open('usb_host_proxy_plugin.dll');

  late final sessionFinalizer = NativeFinalizer(
    _library.lookup<NativeFinalizerFunction>('usb_host_proxy_end'),
  );

  late final bind = _library
      .lookupFunction<
        Int64 Function(Uint64, Pointer<Void>, Int64, Int64),
        int Function(int, Pointer<Void>, int, int)
      >('usb_host_proxy_bind');

  late final submit = _library
      .lookupFunction<
        Int64 Function(
          Uint64,
          Int64,
          Int32,
          Int64,
          Int64,
          Int32,
          Int32,
        ),
        int Function(int, int, int, int, int, int, int)
      >('usb_host_proxy_submit');

  late final call = _library
      .lookupFunction<
        Pointer<_NativeResult> Function(
          Uint64,
          Int32,
          Int64,
          Int32,
          Int32,
          Int32,
          Int32,
        ),
        Pointer<_NativeResult> Function(int, int, int, int, int, int, int)
      >('usb_host_proxy_call');

  late final free = _library
      .lookupFunction<
        Void Function(Pointer<_NativeResult>),
        void Function(Pointer<_NativeResult>)
      >('usb_host_proxy_free');

  late final allocateBuffer = _library
      .lookupFunction<
        Pointer<Uint8> Function(Uint32),
        Pointer<Uint8> Function(int)
      >('usb_host_proxy_allocate_buffer');

  late final freeBuffer = _library
      .lookupFunction<Void Function(Pointer<Uint8>), void Function(Pointer<Uint8>)>(
        'usb_host_proxy_free_buffer',
      );

  late final submitIo = _library
      .lookupFunction<
        Int64 Function(
          Uint64, Int64, Int32, Int64, Int64, Int32, Int32, Int32, Uint64,
          Int64, Uint32, Pointer<Uint8>,
        ),
        int Function(
          int, int, int, int, int, int, int, int, int, int, int, Pointer<Uint8>,
        )
      >('usb_host_proxy_submit_io');
}

typedef _Reply = ({
  int status,
  int value,
  Uint8List? data,
  UsbRequest? completed,
  String? errorSource,
  int? win32Error,
  int? transferred,
});

final class _WindowsSession implements Finalizable {
  static const _absent = 5;
  final _WindowsApi _api;
  final int _id;
  final void Function(int, _WindowsDevice) _onDeviceEvent;
  final void Function() _onEnded;
  final _pending = <int, ({String operation, Completer<_Reply> completion})>{};
  final _queued = <int, _QueuedTransfer>{};
  late final RawReceivePort _port;
  int _nextRequest = 0;
  bool _ended = false;

  _WindowsSession(this._api, this._id, this._onDeviceEvent, this._onEnded) {
    _port = RawReceivePort(_receive)..keepIsolateAlive = false;
  }

  Future<void> bind(String operation) async {
    try {
      // Hot restart retires the old isolate group's native session even when
      // the Windows plugin registrar survives.
      _api.sessionFinalizer.attach(this, Pointer<Void>.fromAddress(_id));
      final reply = await _request(
        operation,
        'usb_host_proxy_bind',
        (request) => _api.bind(
          _id,
          NativeApi.initializeApiDLData,
          _port.sendPort.nativePort,
          request,
        ),
      );
      _decodeReply(operation, reply, () => reply.value);
    } catch (_) {
      if (!_ended) _port.close();
      rethrow;
    }
  }

  void _receive(dynamic message) {
    final fields = message as List<Object?>;
    final kind = fields[0] as int;
    switch (kind) {
      case 0:
        final pending = _pending.remove(fields[1] as int)?.completion;
        if (pending == null) return;
        try {
          final value = fields[3] as int;
          final data = fields[4] as Uint8List?;
          final token = fields[5] as int;
          final errorSource = fields[6] as String?;
          final win32Error = fields[7] as int?;
          final transferred = fields[8] as int?;
          UsbRequest? completed;
          if (token != 0) {
            final transfer = _queued.remove(token);
            if (transfer == null) throw StateError('Unknown Windows USB request');
            completed = transfer.deliver(value, data, errorSource, win32Error, transferred);
          }
          pending.complete((
            status: fields[2] as int,
            value: value,
            data: data,
            completed: completed,
            errorSource: errorSource,
            win32Error: win32Error,
            transferred: transferred,
          ));
        } catch (error, stack) {
          pending.completeError(error, stack);
        }
      case 1:
      case 2:
        _onDeviceEvent(
          kind,
          _WindowsDevice(this, fields[1] as int, fields[2] as String),
        );
      case 3:
        _ended = true;
        for (final pending in _pending.values) {
          pending.completion.completeError(_inactive(pending.operation));
        }
        _pending.clear();
        for (final transfer in _queued.values) {
          transfer.discard();
        }
        _queued.clear();
        _port.close();
        _onEnded();
      case 4:
        final connection = fields[1] as int;
        _queued.removeWhere((_, transfer) {
          if (transfer.connection._id != connection) return false;
          transfer.discard();
          return true;
        });
    }
  }

  static UsbException _inactive(String operation) => UsbException(
    'USB session, device, or connection is no longer active',
    type: UsbErrorType.state,
    source: '$operation/Dart/session',
  );

  static UsbErrorType _win32Type(int code) => switch (code) {
    50 => UsbErrorType.unsupported, // ERROR_NOT_SUPPORTED
    87 => UsbErrorType.argument, // ERROR_INVALID_PARAMETER
    121 || 1460 => UsbErrorType.timeout, // ERROR_SEM_TIMEOUT, ERROR_TIMEOUT
    _ => UsbErrorType.other,
  };

  static UsbException _nativeFailure(
    String operation,
    String origin,
    String message, {
    int value = 0,
    UsbErrorType? type,
  }) {
    final errorType = type ?? switch (origin) {
      'Connection::Resolve' => UsbErrorType.state,
      'Connection::ResolveControl' => UsbErrorType.argument,
      'Connection::Claim/inactive configuration/false result' =>
        UsbErrorType.state,
      // ERROR_INSUFFICIENT_BUFFER applies to the caller's descriptor capacity.
      'WinUsb_GetDescriptor/GetLastError' when value == 122 =>
        UsbErrorType.range,
      _ when origin.endsWith('/GetLastError') || origin.endsWith('/Win32') =>
        _win32Type(value),
      _ => UsbErrorType.other,
    };
    return UsbException(
      message.isEmpty ? 'Windows USB operation failed' : message,
      type: errorType,
      source: '$operation/Windows/$origin',
      value: value,
    );
  }

  static UsbException _statusFailure(
    String operation,
    int status,
    UsbErrorType type,
    String message,
  ) => UsbException(
    message,
    type: type,
    source: '$operation/Windows/FFI/status',
    value: status,
  );

  static T? _decode<T>(
    String operation,
    int status,
    int value,
    T Function() decode,
    List<int> Function() errorData,
    String Function() errorSource,
  ) => switch (status) {
    0 => decode(),
    1 => throw _statusFailure(
      operation, status, UsbErrorType.state,
      'USB session, device, or connection is no longer active',
    ),
    2 => throw _statusFailure(
      operation, status, UsbErrorType.argument,
      'USB descriptor belongs to a different device or session',
    ),
    3 => throw _statusFailure(
      operation, status, UsbErrorType.range, 'USB descriptor index is out of range',
    ),
    4 => throw _statusFailure(
      operation, status, UsbErrorType.state,
      'Not possible before claimInterface under Windows x64',
    ),
    _absent => null,
    6 => throw _nativeFailure(
      operation,
      errorSource(),
      utf8.decode(errorData(), allowMalformed: true),
      value: value,
    ),
    7 => throw _statusFailure(
      operation, status, UsbErrorType.argument, 'Invalid USB endpoint or transfer arguments',
    ),
    8 => throw _statusFailure(
      operation, status, UsbErrorType.timeout, 'No USB request completed',
    ),
    9 => throw StateError(
      '$operation/Windows/${errorSource()}: '
      '${utf8.decode(errorData(), allowMalformed: true)}',
    ),
    _ => throw StateError('Unexpected Windows USB status $status'),
  };

  static T? _decodeReply<T>(
    String operation,
    _Reply reply,
    T Function() decode,
  ) => _decode(
    operation,
    reply.status,
    reply.value,
    decode,
    () => reply.data ?? const <int>[],
    () => reply.errorSource!,
  );

  Future<_Reply> _request(
    String operation,
    String entryPoint,
    int Function(int) submit, {
    bool close = false,
  }) async {
    const closed = (
      status: 0, value: 0, data: null, completed: null, errorSource: null,
      win32Error: null, transferred: null,
    );
    if (_ended) {
      if (close) return closed;
      throw _inactive(operation);
    }
    final request = ++_nextRequest;
    final completion = Completer<_Reply>();
    _pending[request] = (operation: operation, completion: completion);
    var accepted = false;
    try {
      final status = submit(request);
      accepted = status == 0;
      if (accepted) return await completion.future;
      if (status == 1) {
        if (close) return closed;
        throw _statusFailure(
          operation, status, UsbErrorType.state,
          'USB session, device, or connection is no longer active',
        );
      }
      if (status < 0) {
        throw _nativeFailure(
          operation,
          'TrySubmitThreadpoolCallback/GetLastError',
          'Could not schedule a Windows USB operation',
          value: -status,
        );
      }
      if (status == 6) {
        throw _nativeFailure(
          operation,
          '$entryPoint/status',
          'Could not submit a Windows USB operation',
          value: status,
        );
      }
      throw StateError(
        'Could not submit a Windows USB operation (status $status)',
      );
    } finally {
      if (!accepted) _pending.remove(request);
    }
  }

  T? _call<T>(
    _Operation operation,
    int subject,
    T Function(_NativeResult) decode, {
    int a = 0,
    int b = 0,
    int c = 0,
    int d = 0,
    String? publicOperation,
  }) {
    final name = publicOperation ?? operation.publicName;
    final result = _api.call(_id, operation.code, subject, a, b, c, d);
    if (result == nullptr) {
      throw _nativeFailure(
        name, 'usb_host_proxy_call/null result', 'Windows USB call failed to return a result',
      );
    }
    try {
      final response = result.ref;
      return _decode(
        name,
        response.status,
        response.value,
        () => decode(response),
        () => response.bytes,
        () => utf8.decode(
          response.errorSource.asTypedList(response.errorSourceLength),
        ),
      );
    } finally {
      _api.free(result);
    }
  }

  int integer(
    _Operation operation,
    int subject, {
    int a = 0,
    int b = 0,
    int c = 0,
    int d = 0,
    String? publicOperation,
  }) => _call(
    operation,
    subject,
    (result) => result.value,
    a: a,
    b: b,
    c: c,
    d: d,
    publicOperation: publicOperation,
  )!;

  String? string(
    _Operation operation,
    int subject, {
    int a = 0,
    int b = 0,
    String? publicOperation,
  }) => _call(
    operation,
    subject,
    (result) => utf8.decode(result.bytes),
    a: a,
    b: b,
    publicOperation: publicOperation,
  );

  Future<T?> _callAsync<T>(
    _Operation operation,
    int subject,
    T Function(_Reply) decode, {
    int related = 0,
    int a = 0,
    int b = 0,
    String? publicOperation,
  }) async {
    final name = publicOperation ?? operation.publicName;
    final reply = await _request(
      name,
      'usb_host_proxy_submit',
      (request) =>
          _api.submit(_id, request, operation.code, subject, related, a, b),
      close: operation == _Operation.close,
    );
    return _decodeReply(name, reply, () => decode(reply));
  }

  Future<int> asyncInteger(
    _Operation operation,
    int subject, {
    int related = 0,
    int a = 0,
    int b = 0,
  }) async => (await _callAsync(
    operation,
    subject,
    (reply) => reply.value,
    related: related,
    a: a,
    b: b,
  ))!;

  Future<String?> asyncString(_Operation operation, int subject) =>
      _callAsync(
        operation,
        subject,
        (reply) => utf8.decode(reply.data ?? const <int>[]),
      );

  Future<Uint8List?> asyncBytes(
    _Operation operation,
    int subject, {
    String? publicOperation,
  }) => _callAsync(
    operation, subject, (reply) => reply.data ?? Uint8List(0),
    publicOperation: publicOperation,
  );

  Future<_Reply> io(
    _Operation operation,
    int connection, {
    _WindowsInterface? intf,
    int endpoint = -1,
    int value = 0,
    int timeout = 0,
    Uint8List? source,
    int offset = 0,
    int length = 0,
    _QueuedTransfer? queued,
  }) async {
    final name = operation.publicName;
    final reply = await _request(name, 'usb_host_proxy_submit_io', (request) {
      final submit = _api.submitIo;
      Pointer<Uint8> staging = nullptr;
      try {
        if (source != null && length > 0) {
          staging = _api.allocateBuffer(length);
          if (staging == nullptr) {
            throw _nativeFailure(
              name,
              'usb_host_proxy_allocate_buffer/null result',
              'Could not allocate a Windows USB buffer',
            );
          }
          staging.asTypedList(length).setRange(0, length, source, offset);
        }
        if (queued != null) {
          queued.token = request;
          _queued[request] = queued;
        }
      } catch (_) {
        if (staging != nullptr) _api.freeBuffer(staging);
        rethrow;
      }
      // The native call consumes staging even when it rejects the submission.
      return submit(
        _id, request, operation.code, connection, intf?._device._id ?? 0,
        intf?._configuration._index ?? -1, intf?._index ?? -1, endpoint,
        value, timeout, length, staging,
      );
    });
    return _decodeReply(name, reply, () => reply)!;
  }
}

// Preserve native bounds checking even when the input does not fit an ABI int.
int _ordinal(int value) => value >= 0 && value <= 0x7fffffff ? value : -1;

String _describeUsb(String unavailable, String Function() describe) {
  try {
    return describe();
  } on UsbException {
    return unavailable;
  }
}

final class _WindowsDevice implements UsbDevice {
  final _WindowsSession _session;
  final int _id;
  final String _name;

  _WindowsDevice(this._session, this._id, this._name);

  int _int(int field, String member) => _session.integer(
    _Operation.deviceInt, _id, a: field, publicOperation: 'UsbDevice.$member',
  );
  String? _string(int field, String member) => _session.string(
    _Operation.deviceString, _id, a: field, publicOperation: 'UsbDevice.$member',
  );

  @override
  bool operator ==(Object other) =>
      other is _WindowsDevice &&
      identical(_session, other._session) &&
      _id == other._id;
  @override
  int get hashCode => Object.hash(_session, _id);
  @override
  String toString() => _describeUsb('UsbDevice(name=$_name, unavailable)', () {
    final vendor = getVendorId().toRadixString(16);
    final product = getProductId().toRadixString(16);
    return 'UsbDevice(name=$_name, vendorId=0x$vendor, productId=0x$product)';
  });

  @override
  UsbConfiguration getConfiguration(int index) {
    final configuration = _WindowsConfiguration(this, _ordinal(index));
    configuration._int(0, 'UsbDevice.getConfiguration');
    return configuration;
  }

  @override
  int getConfigurationCount() => _int(7, 'getConfigurationCount');
  @override
  int getDeviceClass() => _int(1, 'getDeviceClass');
  @override
  int getDeviceId() => _int(0, 'getDeviceId');
  @override
  String getDeviceName() => _name;
  @override
  int getDeviceProtocol() => _int(3, 'getDeviceProtocol');
  @override
  int getDeviceSubclass() => _int(2, 'getDeviceSubclass');
  @override
  UsbInterface getInterface(int index) {
    final position = _session.integer(
      _Operation.interfacePosition,
      _id,
      a: _ordinal(index),
    );
    final configuration = _WindowsConfiguration(this, position >> 32);
    return _WindowsInterface(configuration, position & 0xffffffff);
  }

  @override
  int getInterfaceCount() => _int(8, 'getInterfaceCount');
  @override
  String? getManufacturerName() => _string(0, 'getManufacturerName');
  @override
  int getProductId() => _int(5, 'getProductId');
  @override
  String? getProductName() => _string(1, 'getProductName');
  @override
  Future<String?> getSerialNumber() =>
      _session.asyncString(_Operation.deviceSerial, _id);
  @override
  int getSpeed() => _int(9, 'getSpeed');
  @override
  int getVendorId() => _int(4, 'getVendorId');
  @override
  String getVersion() {
    final bcd = _int(6, 'getVersion');
    final major = (bcd >> 12) * 10 + ((bcd >> 8) & 0xf);
    return '$major.${(bcd >> 4) & 0xf}${bcd & 0xf}';
  }

  @override
  bool isWinUsbSupported() =>
      _session.integer(_Operation.winUsbSupported, _id) != 0;
}

final class _WindowsConfiguration implements UsbConfiguration {
  final _WindowsDevice _device;
  final int _index;

  _WindowsConfiguration(this._device, this._index);

  int _int(int field, String operation) => _device._session.integer(
    _Operation.configurationInt,
    _device._id,
    a: _index,
    b: field,
    publicOperation: operation,
  );

  @override
  String toString() => _describeUsb(
    'UsbConfiguration(unavailable)',
    () => 'UsbConfiguration(id=${getId()}, interfaces=${getInterfaceCount()})',
  );

  @override
  int getId() => _int(0, 'UsbConfiguration.getId');
  @override
  UsbInterface getInterface(int index) {
    final intf = _WindowsInterface(this, _ordinal(index));
    intf._int(0, 'UsbConfiguration.getInterface');
    return intf;
  }

  @override
  int getInterfaceCount() => _int(3, 'UsbConfiguration.getInterfaceCount');
  @override
  int getMaxPower() => _int(2, 'UsbConfiguration.getMaxPower');
  @override
  String? getName() => _device._session.string(
    _Operation.configurationName,
    _device._id,
    a: _index,
  );
  @override
  bool isRemoteWakeup() =>
      (_int(1, 'UsbConfiguration.isRemoteWakeup') & 0x20) != 0;
  @override
  bool isSelfPowered() =>
      (_int(1, 'UsbConfiguration.isSelfPowered') & 0x40) != 0;
}

final class _WindowsInterface implements UsbInterface {
  final _WindowsConfiguration _configuration;
  final int _index;

  _WindowsInterface(this._configuration, this._index);

  _WindowsDevice get _device => _configuration._device;

  int _int(int field, String operation) => _device._session.integer(
    _Operation.interfaceInt,
    _device._id,
    a: _configuration._index,
    b: _index,
    c: field,
    publicOperation: operation,
  );

  @override
  String toString() => _describeUsb(
    'UsbInterface(unavailable)',
    () => 'UsbInterface(id=${getId()}, alternateSetting=${getAlternateSetting()}, '
        'endpoints=${getEndpointCount()})',
  );

  @override
  int getAlternateSetting() => _int(1, 'UsbInterface.getAlternateSetting');
  @override
  UsbEndpoint getEndpoint(int index) {
    final endpoint = _WindowsEndpoint(this, _ordinal(index));
    endpoint._int(0, 'UsbInterface.getEndpoint');
    return endpoint;
  }

  @override
  int getEndpointCount() => _int(5, 'UsbInterface.getEndpointCount');
  @override
  int getId() => _int(0, 'UsbInterface.getId');
  @override
  int getInterfaceClass() => _int(2, 'UsbInterface.getInterfaceClass');
  @override
  int getInterfaceProtocol() => _int(4, 'UsbInterface.getInterfaceProtocol');
  @override
  int getInterfaceSubclass() => _int(3, 'UsbInterface.getInterfaceSubclass');
  @override
  String? getName() => _device._session.string(
    _Operation.interfaceName,
    _device._id,
    a: _configuration._index,
    b: _index,
  );
}

final class _WindowsEndpoint implements UsbEndpoint {
  final _WindowsInterface _interface;
  final int _index;

  _WindowsEndpoint(this._interface, this._index);

  int _int(int field, String operation) {
    final device = _interface._device;
    return device._session.integer(
      _Operation.endpointInt,
      device._id,
      a: _interface._configuration._index,
      b: _interface._index,
      c: _index,
      d: field,
      publicOperation: operation,
    );
  }

  @override
  String toString() => _describeUsb('UsbEndpoint(unavailable)', () {
    final address = getAddress().toRadixString(16);
    return 'UsbEndpoint(address=0x$address, type=${getType()}, '
        'maxPacketSize=${getMaxPacketSize()})';
  });

  int _direction(String operation) =>
      _int(0, operation) & UsbConstants.USB_ENDPOINT_DIR_MASK;

  int _type(String operation) =>
      _int(1, operation) & UsbConstants.USB_ENDPOINT_XFERTYPE_MASK;

  @override
  int getAddress() => _int(0, 'UsbEndpoint.getAddress');
  @override
  int getAttributes() => _int(1, 'UsbEndpoint.getAttributes');
  @override
  int getDirection() => _direction('UsbEndpoint.getDirection');
  @override
  int getEndpointNumber() =>
      _int(0, 'UsbEndpoint.getEndpointNumber') &
      UsbConstants.USB_ENDPOINT_NUMBER_MASK;
  @override
  int getInterval() => _int(3, 'UsbEndpoint.getInterval');
  @override
  int getMaxPacketSize() => _int(2, 'UsbEndpoint.getMaxPacketSize');
  @override
  int getType() => _type('UsbEndpoint.getType');
}

final class _WindowsConnection implements UsbDeviceConnection {
  final _WindowsDevice _device;
  final int _id;

  _WindowsConnection(this._device, this._id);

  _WindowsSession get _session => _device._session;

  bool _isActive(String operation) =>
      !_session._ended &&
      _session.integer(
        _Operation.connectionActive, _id, publicOperation: operation,
      ) != 0;

  Future<_Reply> _interfaceOperation(
    _Operation operation,
    UsbInterface intf,
  ) async {
    if (intf is! _WindowsInterface ||
        !identical(intf._device._session, _session)) {
      throw UsbException(
        'Expected a Windows USB interface from this engine',
        type: UsbErrorType.argument,
        source: '${operation.publicName}/Dart/intf',
      );
    }
    final reply = await _session._callAsync(
      operation,
      _id,
      (reply) => reply,
      related: intf._device._id,
      a: intf._configuration._index,
      b: intf._index,
    );
    return reply!;
  }

  _WindowsInterface _interface(UsbInterface intf, String operation) {
    if (intf is! _WindowsInterface || intf._device != _device) {
      throw UsbException(
        'Expected an interface from this USB device',
        type: UsbErrorType.argument,
        source: '$operation/Dart/intf',
      );
    }
    return intf;
  }

  _WindowsEndpoint _endpoint(UsbEndpoint endpoint, String operation) {
    if (endpoint is! _WindowsEndpoint || endpoint._interface._device != _device) {
      throw UsbException(
        'Expected an endpoint from this USB device',
        type: UsbErrorType.argument,
        source: '$operation/Dart/endpoint',
      );
    }
    return endpoint;
  }

  Future<_Reply> _pipe(
    _Operation operation,
    UsbInterface intf,
    UsbEndpoint? endpoint, {
    int policyType = 0,
    Uint8List? value,
  }) {
    final name = operation.publicName;
    final selected = _interface(intf, name);
    final pipe = endpoint == null ? null : _endpoint(endpoint, name);
    if (pipe != null) {
      final owner = pipe._interface;
      if (owner._configuration._index != selected._configuration._index ||
          (owner._index != selected._index &&
              owner._int(0, name) != selected._int(0, name))) {
        throw UsbException(
          'Endpoint belongs to another interface',
          type: UsbErrorType.argument,
          source: '$name/Dart/endpoint',
        );
      }
    }
    checkUsbRange(policyType, 0, 0xffffffff, 'policyType', name);
    final length = value?.length ?? 0;
    checkUsbRange(length, 0, 0xffffffff, 'value length', name);
    return _session.io(
      operation, _id,
      intf: pipe?._interface ?? selected,
      endpoint: pipe?._index ?? -1,
      value: policyType,
      source: value,
      length: length,
    );
  }

  @override
  Future<void> claimInterface(UsbInterface intf, {bool force = false}) async {
    const operation = _Operation.claim;
    final name = operation.publicName;
    if (force) unsupportedWindowsFeature(name);
    final reply = await _interfaceOperation(operation, intf);
    if (reply.value != 0) return;
    const failed = 'Could not claim the Windows USB interface';
    if (reply.win32Error case final code?) {
      throw _WindowsSession._nativeFailure(
        name,
        'Connection::Claim/last failed probe/${reply.errorSource!}',
        '$failed. The diagnostic is from the last failed Win32 probe.',
        value: code,
        type: UsbErrorType.other,
      );
    }
    final data = reply.data;
    throw _WindowsSession._nativeFailure(
      name,
      reply.errorSource ?? 'Connection::Claim/false result',
      data == null ? failed : utf8.decode(data, allowMalformed: true),
    );
  }

  @override
  Future<void> releaseInterface(UsbInterface intf) async {
    const operation = _Operation.release;
    final reply = await _interfaceOperation(operation, intf);
    _requireSuccess(
      operation, reply, 'This connection has no claim on the Windows USB interface',
      type: UsbErrorType.state,
    );
  }
  @override
  Future<void> setInterface(UsbInterface intf) async {
    const operation = _Operation.setAlternate;
    final reply = await _interfaceOperation(operation, intf);
    _requireSuccess(operation, reply, 'Could not set the WinUSB alternate setting');
  }
  @override
  Future<void> close() async {
    await _session.asyncInteger(_Operation.close, _id);
  }

  @override
  Future<String?> getSerial() => _session.asyncString(_Operation.serial, _id);
  @override
  Future<Uint8List?> getRawDescriptors() =>
      _session.asyncBytes(_Operation.raw, _id);
  @override
  Future<int> getFileDescriptor() async =>
      unsupportedWindowsFeature('UsbDeviceConnection.getFileDescriptor');
  @override
  Future<void> setConfiguration(UsbConfiguration configuration) async =>
      unsupportedWindowsFeature('UsbDeviceConnection.setConfiguration');
  @override
  Future<int> bulkTransfer(
    UsbEndpoint endpoint,
    Uint8List? buffer, {
    int offset = 0,
    int? length,
    int timeout = 0,
  }) async {
    final pipe = _endpoint(endpoint, _Operation.transfer.publicName);
    return _transfer(
      _Operation.transfer, buffer, offset, length, timeout,
      input: pipe._direction(_Operation.transfer.publicName) ==
          UsbConstants.USB_DIR_IN,
      intf: pipe._interface,
      endpoint: pipe._index,
    );
  }
  @override
  Future<int> controlTransfer(
    int requestType,
    int request,
    int value,
    int index,
    Uint8List? buffer, {
    int offset = 0,
    int? length,
    int timeout = 0,
    UsbInterface? winUsbInterface,
  }) async {
    final name = _Operation.control.publicName;
    checkUsbRange(requestType, 0, 0xff, 'requestType', name);
    checkUsbRange(request, 0, 0xff, 'request', name);
    checkUsbRange(value, 0, 0xffff, 'value', name);
    checkUsbRange(index, 0, 0xffff, 'index', name);
    return _transfer(
      _Operation.control, buffer, offset, length, timeout,
      input: (requestType & UsbConstants.USB_ENDPOINT_DIR_MASK) != 0,
      intf: winUsbInterface == null ? null : _interface(winUsbInterface, name),
      setup: requestType | (request << 8) | (value << 16) | (index << 32),
    );
  }

  Future<int> _transfer(
    _Operation operation,
    Uint8List? buffer,
    int offset,
    int? length,
    int timeout, {
    required bool input,
    _WindowsInterface? intf,
    int endpoint = -1,
    int setup = 0,
  }) async {
    final name = operation.publicName;
    checkUsbRange(timeout, 0, 0x7fffffffffffffff, 'timeout', name);
    final count = checkedTransferLength(
      buffer,
      offset,
      length,
      operation: name,
      input: input,
      maximum: operation == _Operation.control ? 4096 : 0xffffffff,
    );
    final reply = await _session.io(
      operation, _id,
      intf: intf,
      endpoint: endpoint,
      value: setup,
      timeout: timeout,
      source: input ? null : buffer,
      offset: offset,
      length: count,
    );
    if (input) {
      _copyInput(
        buffer, offset, count, reply.transferred ?? reply.value, reply.data,
      );
    }
    if (reply.value < 0) {
      throw _transferFailure(
        name, reply.value, reply.transferred, reply.win32Error, reply.errorSource,
      );
    }
    return reply.value;
  }
  @override
  Future<UsbRequest> requestWait({int? timeout}) async {
    const operation = _Operation.requestWait;
    if (timeout != null) {
      checkUsbRange(timeout, 0, 0x7fffffffffffffff, 'timeout', operation.publicName);
    }
    final reply = await _session.io(
      operation, _id, timeout: timeout ?? -1,
    );
    return reply.completed!;
  }
  @override
  Future<int> getCurrentAlternateSetting(UsbInterface intf) async =>
      (await _interfaceOperation(_Operation.getAlternate, intf)).value;
  @override
  Future<Uint8List> getDescriptor(
    UsbInterface intf,
    int type,
    int index, {
    int languageId = 0,
    required int length,
  }) async {
    const operation = _Operation.getDescriptor;
    final name = operation.publicName;
    checkUsbRange(type, 0, 0xff, 'type', name);
    checkUsbRange(index, 0, 0xff, 'index', name);
    checkUsbRange(languageId, 0, 0xffff, 'languageId', name);
    checkUsbRange(length, 0, 0xffffffff, 'length', name);
    final reply = await _session.io(
      operation,
      _id,
      intf: _interface(intf, name),
      value: index | (type << 8) | (languageId << 16),
      length: length,
    );
    return reply.data ?? Uint8List(0);
  }
  @override
  Future<Uint8List> getPowerPolicy(UsbInterface intf, int policyType) async {
    const operation = _Operation.getPowerPolicy;
    final name = operation.publicName;
    checkUsbRange(policyType, 0, 0xffffffff, 'policyType', name);
    final reply = await _session.io(
      operation,
      _id,
      intf: _interface(intf, name),
      value: policyType,
    );
    return reply.data ?? Uint8List(0);
  }
  @override
  Future<void> setPowerPolicy(
    UsbInterface intf,
    int policyType,
    Uint8List value,
  ) async {
    const operation = _Operation.setPowerPolicy;
    final name = operation.publicName;
    checkUsbRange(policyType, 0, 0xffffffff, 'policyType', name);
    final length = value.length;
    checkUsbRange(length, 0, 0xffffffff, 'value length', name);
    final reply = await _session.io(
      operation,
      _id,
      intf: _interface(intf, name),
      value: policyType,
      source: value,
      length: length,
    );
    _requireSuccess(operation, reply, 'Could not set the WinUSB power policy');
  }
  @override
  Future<void> resetPipe(UsbInterface intf, UsbEndpoint endpoint) async {
    const operation = _Operation.resetPipe;
    final reply = await _pipe(operation, intf, endpoint);
    _requireSuccess(operation, reply, 'Could not reset the WinUSB pipe');
  }
  @override
  Future<void> abortPipe(UsbInterface intf, UsbEndpoint endpoint) async {
    const operation = _Operation.abortPipe;
    final reply = await _pipe(operation, intf, endpoint);
    _requireSuccess(operation, reply, 'Could not abort the WinUSB pipe');
  }
  @override
  Future<void> flushPipe(UsbInterface intf, UsbEndpoint endpoint) async {
    const operation = _Operation.flushPipe;
    final reply = await _pipe(operation, intf, endpoint);
    _requireSuccess(operation, reply, 'Could not flush the WinUSB pipe');
  }
  @override
  Future<void> setPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
    Uint8List value,
  ) async {
    const operation = _Operation.setPipePolicy;
    final reply = await _pipe(operation, intf, endpoint, policyType: policyType, value: value);
    _requireSuccess(operation, reply, 'Could not set the WinUSB pipe policy');
  }
  @override
  Future<Uint8List> getPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
  ) async {
    final reply = await _pipe(
      _Operation.getPipePolicy,
      intf,
      endpoint,
      policyType: policyType,
    );
    return reply.data ?? Uint8List(0);
  }
}

void _requireSuccess(
  _Operation operation,
  _Reply reply,
  String message, {
  UsbErrorType? type,
}) {
  if (reply.value != 0) return;
  if (reply.win32Error case final code?) {
    throw _WindowsSession._nativeFailure(
      operation.publicName, reply.errorSource!, message, value: code, type: type,
    );
  }
  throw UsbException(
    message,
    type: type ?? UsbErrorType.other,
    source: '${operation.publicName}/Windows/false result',
  );
}

UsbException _transferFailure(
  String operation,
  int result,
  int? transferred,
  int? win32Error,
  String? origin,
) {
  const message = 'Windows USB transfer failed';
  if (transferred != null) {
    final code = win32Error!;
    return UsbException(
      '$message (Win32 error $code)',
      type: _WindowsSession._win32Type(code),
      value: transferred,
      source: '$operation/Windows/${origin!}/bytes transferred',
    );
  }
  if (win32Error != null && win32Error != 0) {
    return _WindowsSession._nativeFailure(operation, origin!, message, value: win32Error);
  }
  return UsbException(
    message,
    type: UsbErrorType.other,
    value: result,
    source: '$operation/Windows/${origin ?? 'transfer'}/negative result',
  );
}

void _copyInput(
  Uint8List? destination, int offset, int capacity, int count, Uint8List? data,
) {
  if (count <= 0) return;
  if (count > capacity || data == null || data.length != count) {
    throw StateError('Invalid Windows USB input length');
  }
  destination!.setRange(offset, offset + count, data);
}

final class WindowsUsbRequest {
  final UsbRequest request;
  ({_WindowsConnection connection, _WindowsEndpoint endpoint, bool input})? _binding;
  _QueuedTransfer? _outstanding;
  ({int count, UsbException? failure})? _completion;

  WindowsUsbRequest(this.request);

  int? get transferredLength {
    final completion = _completion;
    if (completion?.failure case final failure?) throw failure;
    return completion?.count;
  }

  UsbEndpoint? getEndpoint() {
    final binding = _binding;
    return binding != null && binding.connection._isActive('UsbRequest.getEndpoint')
        ? binding.endpoint
        : null;
  }

  Future<void> initialize(UsbDeviceConnection connection, UsbEndpoint endpoint) async {
    const operation = 'UsbRequest.initialize';
    _checkIdle(operation);
    if (connection is! _WindowsConnection) {
      throw const UsbException(
        'Expected a Windows USB connection',
        type: UsbErrorType.argument,
        source: '$operation/Dart/connection',
      );
    }
    if (!connection._isActive(operation)) throw _WindowsSession._inactive(operation);
    final pipe = connection._endpoint(endpoint, operation);
    final type = pipe._type(operation);
    if (type != UsbConstants.USB_ENDPOINT_XFER_BULK &&
        type != UsbConstants.USB_ENDPOINT_XFER_INT) {
      throw const UsbException(
        'Expected a bulk or interrupt USB endpoint',
        type: UsbErrorType.argument,
        source: '$operation/Dart/endpoint',
      );
    }
    _binding = (
      connection: connection,
      endpoint: pipe,
      input: pipe._direction(operation) == UsbConstants.USB_DIR_IN,
    );
  }

  Future<void> queue(Uint8List? buffer, {required int offset, int? length}) async {
    final operation = _Operation.queue.publicName;
    _checkIdle(operation);
    final binding = _binding;
    if (binding == null) {
      throw UsbException(
        'USB request is uninitialized',
        type: UsbErrorType.state,
        source: '$operation/Dart/binding',
      );
    }
    final count = checkedTransferLength(
      buffer,
      offset,
      length,
      operation: operation,
      input: binding.input,
      maximum: 0xffffffff,
    );
    final submission = _QueuedTransfer(
      this, binding.connection, binding.input ? buffer : null, offset, count,
    );
    _outstanding = submission;
    submission.accepted = _queue(
      submission, binding.endpoint, binding.input ? null : buffer,
    );
    return submission.accepted;
  }

  Future<void> _queue(
    _QueuedTransfer submission, _WindowsEndpoint endpoint, Uint8List? source,
  ) async {
    final connection = submission.connection;
    final session = connection._session;
    var accepted = false;
    try {
      final reply = await session.io(
        _Operation.queue, connection._id,
        intf: endpoint._interface,
        endpoint: endpoint._index,
        source: source,
        offset: submission.offset,
        length: submission.capacity,
        queued: submission,
      );
      if (reply.transferred case final count?) {
        final destination = submission.destination;
        if (destination != null) {
          _copyInput(destination, submission.offset, submission.capacity, count, reply.data);
        }
        throw _transferFailure(
          _Operation.queue.publicName, reply.value, count, reply.win32Error, reply.errorSource,
        );
      }
      _requireSuccess(_Operation.queue, reply, 'Could not queue the Windows USB request');
      accepted = true;
    } finally {
      if (!accepted) {
        session._queued.remove(submission.token);
        submission.discard();
      }
    }
  }

  Future<bool> cancel() async {
    final submission = _outstanding;
    if (submission == null) return false;
    try {
      await submission.accepted;
    } catch (_) {
      // queue() owns the submission error. There is no accepted I/O to cancel.
      return false;
    }
    if (!identical(_outstanding, submission)) return false;
    final connection = submission.connection;
    const operation = _Operation.cancel;
    final reply = await connection._session.io(
      operation, connection._id, value: submission.token,
    );
    const errorNotFound = 1168;
    final error = reply.win32Error;
    if (error != null && error != errorNotFound) {
      throw _WindowsSession._nativeFailure(
        operation.publicName,
        reply.errorSource!,
        'Could not cancel the Windows USB request',
        value: error,
      );
    }
    return reply.value != 0;
  }

  Future<void> close() async {
    _checkIdle('UsbRequest.close');
    _binding = null;
  }

  void _checkIdle(String operation) {
    if (_outstanding != null) {
      throw UsbException(
        'Receive the queued USB request before reusing or closing it',
        type: UsbErrorType.state,
        source: '$operation/Dart/outstanding request',
      );
    }
  }
}

// One immutable destination and token per submission, independent of rebinding.
final class _QueuedTransfer {
  final WindowsUsbRequest owner;
  final _WindowsConnection connection;
  final Uint8List? destination;
  final int offset, capacity;
  int token = 0;
  late final Future<void> accepted;

  _QueuedTransfer(this.owner, this.connection, this.destination, this.offset, this.capacity);

  UsbRequest deliver(
    int result,
    Uint8List? data,
    String? errorSource,
    int? win32Error,
    int? transferred,
  ) {
    try {
      final count = transferred ?? result;
      if (destination != null) _copyInput(destination, offset, capacity, count, data);
      final failure = result < 0
          ? _transferFailure(
              'UsbRequest.transferredLength', result, transferred, win32Error, errorSource,
            )
          : null;
      owner._completion = (count: count, failure: failure);
      return owner.request;
    } finally {
      discard();
    }
  }

  void discard() {
    if (identical(owner._outstanding, this)) owner._outstanding = null;
  }
}
