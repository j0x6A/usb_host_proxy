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
import '../usb_interface.dart';
import '../usb_request.dart';

Never unsupportedWindowsFeature() =>
    throw UnsupportedError('Unsupported feature under Windows x64');

/// The root-isolate adapter. C++ owns device state and all connection resources.
final class WindowsUsb {
  static final WindowsUsb instance = WindowsUsb._();
  static const _channel = MethodChannel('usb_host_proxy/windows');

  late final StreamController<UsbDevice> _attached = StreamController.broadcast(
    onListen: () => _listen(_attached),
  );
  late final StreamController<UsbDevice> _detached = StreamController.broadcast(
    onListen: () => _listen(_detached),
  );
  late final Future<_WindowsSession> _session = _bind();

  WindowsUsb._();

  void _checkEngine() {
    if (RootIsolateToken.instance == null) {
      throw StateError('USB objects must be used in the engine root isolate');
    }
    if (PlatformDispatcher.instance.engineId == null) {
      throw StateError('No Flutter engine is attached');
    }
  }

  Future<_WindowsSession> _bind() async {
    _checkEngine();
    final api = _WindowsApi.instance;
    final id = await _channel.invokeMethod<int>('getSession');
    if (id == null) throw StateError('No Windows USB session is attached');
    final session = _WindowsSession(
      api,
      id,
      (kind, device) => (kind == 1 ? _attached : _detached).add(device),
      () {
        unawaited(_attached.close());
        unawaited(_detached.close());
      },
    );
    await session.bind();
    return session;
  }

  void _listen(StreamController<UsbDevice> controller) {
    unawaited(
      _session.then<void>(
        (_) {},
        onError: (Object error, StackTrace stack) {
          if (!controller.isClosed) controller.addError(error, stack);
        },
      ),
    );
  }

  Stream<UsbDevice> get deviceAttached {
    _checkEngine();
    return _attached.stream;
  }

  Stream<UsbDevice> get deviceDetached {
    _checkEngine();
    return _detached.stream;
  }

  Future<Map<String, UsbDevice>> getDeviceList() async {
    final session = await _session;
    final bytes = (await session.asyncBytes(_Operation.list, 0))!;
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

  Future<int> deviceId(String name) async =>
      ((await getDeviceList())[name] as _WindowsDevice?)?._id ?? -1;

  Future<String?> deviceName(int id) async {
    for (final device in (await getDeviceList()).values) {
      if ((device as _WindowsDevice)._id == id) return device.getDeviceName();
    }
    return null;
  }

  Future<UsbDeviceConnection?> openDevice(UsbDevice device) async {
    final session = await _session;
    if (device is! _WindowsDevice || !identical(device._session, session)) {
      throw ArgumentError.value(
        device,
        'device',
        'Expected a Windows USB device from this engine',
      );
    }
    final id = session.integer(_Operation.open, device._id);
    return _WindowsConnection(device, id);
  }
}

enum _Operation {
  list(1),
  deviceInt(2),
  deviceString(3),
  configurationInt(4),
  configurationName(5),
  interfaceInt(6),
  interfaceName(7),
  endpointInt(8),
  open(9),
  claim(10),
  release(11),
  setAlternate(12),
  close(13),
  serial(14),
  raw(15),
  winUsbSupported(16),
  interfacePosition(17),
  deviceSerial(18),
  getAlternate(19),
  connectionActive(20),
  transfer(21),
  control(22),
  queue(23),
  cancel(24),
  requestWait(25),
  resetPipe(26),
  abortPipe(27),
  flushPipe(28),
  getPipePolicy(29),
  setPipePolicy(30),
  getDescriptor(31),
  getPowerPolicy(32),
  setPowerPolicy(33);

  const _Operation(this.code);
  final int code;
}

final class _NativeResult extends Struct {
  @Int32()
  external int status;

  @Int32()
  external int length;

  @Int64()
  external int value;

  external Pointer<Uint8> data;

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
        Int32 Function(Uint64, Pointer<Void>, Int64, Int64),
        int Function(int, Pointer<Void>, int, int)
      >('usb_host_proxy_bind');

  late final submit = _library
      .lookupFunction<
        Int32 Function(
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
        Int32 Function(
          Uint64, Int64, Int32, Int64, Int64, Int32, Int32, Int32, Uint64,
          Int64, Uint32, Pointer<Uint8>,
        ),
        int Function(
          int, int, int, int, int, int, int, int, int, int, int, Pointer<Uint8>,
        )
      >('usb_host_proxy_submit_io');
}

typedef _Reply = ({int status, int value, Uint8List? data, UsbRequest? completed});

final class _WindowsSession implements Finalizable {
  static const _absent = 5;
  final _WindowsApi _api;
  final int _id;
  final void Function(int, _WindowsDevice) _onDeviceEvent;
  final void Function() _onEnded;
  final _pending = <int, Completer<_Reply>>{};
  final _queued = <int, _QueuedTransfer>{};
  late final RawReceivePort _port;
  int _nextRequest = 0;
  bool _ended = false;

  _WindowsSession(this._api, this._id, this._onDeviceEvent, this._onEnded) {
    _port = RawReceivePort(_receive)..keepIsolateAlive = false;
  }

  Future<void> bind() async {
    try {
      // Hot restart retires the old isolate group's native session even when
      // the Windows plugin registrar survives.
      _api.sessionFinalizer.attach(this, Pointer<Void>.fromAddress(_id));
      final reply = await _request(
        (request) => _api.bind(
          _id,
          NativeApi.initializeApiDLData,
          _port.sendPort.nativePort,
          request,
        ),
      );
      _decode(reply.status, () => reply.value, () => reply.data ?? const <int>[]);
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
        final pending = _pending.remove(fields[1] as int);
        if (pending == null) return;
        try {
          final value = fields[3] as int;
          final data = fields[4] as Uint8List?;
          final token = fields[5] as int;
          UsbRequest? completed;
          if (token != 0) {
            final transfer = _queued.remove(token);
            if (transfer == null) throw StateError('Unknown Windows USB request');
            completed = transfer.deliver(value, data);
          }
          pending.complete((
            status: fields[2] as int,
            value: value,
            data: data,
            completed: completed,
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
          pending.completeError(_inactive());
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

  static StateError _inactive() =>
      StateError('USB session, device, or connection is no longer active');

  static T? _decode<T>(
    int status,
    T Function() decode,
    List<int> Function() errorData,
  ) => switch (status) {
    0 => decode(),
    1 => throw _inactive(),
    2 => throw ArgumentError(
      'USB descriptor belongs to a different device or session',
    ),
    3 => throw RangeError('USB descriptor index is out of range'),
    4 => throw StateError(
      'Not possible before claimInterface under Windows x64',
    ),
    _absent => null,
    6 => throw StateError(utf8.decode(errorData(), allowMalformed: true)),
    7 => throw ArgumentError('Invalid USB endpoint or transfer arguments'),
    8 => throw TimeoutException('No USB request completed'),
    _ => throw StateError('Unexpected Windows USB status $status'),
  };

  Future<_Reply> _request(
    int Function(int) submit, {
    bool close = false,
  }) async {
    const closed = (status: 0, value: 0, data: null, completed: null);
    if (_ended) {
      if (close) return closed;
      throw _inactive();
    }
    final request = ++_nextRequest;
    final completion = Completer<_Reply>();
    _pending[request] = completion;
    var accepted = false;
    try {
      final status = submit(request);
      accepted = status == 0;
      if (accepted) return await completion.future;
      if (status == 1) {
        if (close) return closed;
        throw _inactive();
      }
      throw StateError(
        status == 6
            ? 'Could not schedule a Windows USB operation'
            : 'Could not submit a Windows USB operation (status $status)',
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
  }) {
    final result = _api.call(_id, operation.code, subject, a, b, c, d);
    if (result == nullptr) {
      throw StateError('Could not allocate a Windows USB result');
    }
    try {
      final response = result.ref;
      return _decode(
        response.status,
        () => decode(response),
        () => response.bytes,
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
  }) => _call(
    operation,
    subject,
    (result) => result.value,
    a: a,
    b: b,
    c: c,
    d: d,
  )!;

  String? string(_Operation operation, int subject, {int a = 0, int b = 0}) =>
      _call(
        operation,
        subject,
        (result) => utf8.decode(result.bytes),
        a: a,
        b: b,
      );

  Future<T?> _callAsync<T>(
    _Operation operation,
    int subject,
    T Function(_Reply) decode, {
    int related = 0,
    int a = 0,
    int b = 0,
  }) async {
    final reply = await _request(
      (request) =>
          _api.submit(_id, request, operation.code, subject, related, a, b),
      close: operation == _Operation.close,
    );
    return _decode(
      reply.status,
      () => decode(reply),
      () => reply.data ?? const <int>[],
    );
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

  Future<Uint8List?> asyncBytes(_Operation operation, int subject) =>
      _callAsync(operation, subject, (reply) => reply.data ?? Uint8List(0));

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
    final reply = await _request((request) {
      final submit = _api.submitIo;
      Pointer<Uint8> staging = nullptr;
      try {
        if (source != null && length > 0) {
          staging = _api.allocateBuffer(length);
          if (staging == nullptr) {
            throw StateError('Could not allocate a Windows USB buffer');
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
    return _decode(
      reply.status,
      () => reply,
      () => reply.data ?? const <int>[],
    ) ?? reply; // Status.absent is a valid pipe policy result.
  }
}

// Preserve native bounds checking even when the input does not fit an ABI int.
int _ordinal(int value) => value >= 0 && value <= 0x7fffffff ? value : -1;

final class _WindowsDevice implements UsbDevice {
  final _WindowsSession _session;
  final int _id;
  final String _name;

  _WindowsDevice(this._session, this._id, this._name);

  int _int(int field) => _session.integer(_Operation.deviceInt, _id, a: field);
  String? _string(int field) =>
      _session.string(_Operation.deviceString, _id, a: field);

  @override
  bool operator ==(Object other) =>
      other is _WindowsDevice &&
      identical(_session, other._session) &&
      _id == other._id;
  @override
  int get hashCode => Object.hash(_session, _id);
  @override
  String toString() {
    try {
      final vendor = getVendorId().toRadixString(16);
      final product = getProductId().toRadixString(16);
      return 'UsbDevice(name=$_name, vendorId=0x$vendor, productId=0x$product)';
    } on StateError {
      return 'UsbDevice(name=$_name, unavailable)';
    }
  }

  @override
  UsbConfiguration getConfiguration(int index) {
    final configuration = _WindowsConfiguration(this, _ordinal(index));
    configuration.getId();
    return configuration;
  }

  @override
  int getConfigurationCount() => _int(7);
  @override
  int getDeviceClass() => _int(1);
  @override
  int getDeviceId() => _int(0);
  @override
  String getDeviceName() => _name;
  @override
  int getDeviceProtocol() => _int(3);
  @override
  int getDeviceSubclass() => _int(2);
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
  int getInterfaceCount() => _int(8);
  @override
  String? getManufacturerName() => _string(0);
  @override
  int getProductId() => _int(5);
  @override
  String? getProductName() => _string(1);
  @override
  Future<String?> getSerialNumber() =>
      _session.asyncString(_Operation.deviceSerial, _id);
  @override
  int getSpeed() => _int(9);
  @override
  int getVendorId() => _int(4);
  @override
  String getVersion() {
    final bcd = _int(6);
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

  int _int(int field) => _device._session.integer(
    _Operation.configurationInt,
    _device._id,
    a: _index,
    b: field,
  );

  @override
  String toString() {
    try {
      return 'UsbConfiguration(id=${getId()}, interfaces=${getInterfaceCount()})';
    } on StateError {
      return 'UsbConfiguration(unavailable)';
    }
  }

  @override
  int getId() => _int(0);
  @override
  UsbInterface getInterface(int index) {
    final intf = _WindowsInterface(this, _ordinal(index));
    intf.getId();
    return intf;
  }

  @override
  int getInterfaceCount() => _int(3);
  @override
  int getMaxPower() => _int(2);
  @override
  String? getName() => _device._session.string(
    _Operation.configurationName,
    _device._id,
    a: _index,
  );
  @override
  bool isRemoteWakeup() => (_int(1) & 0x20) != 0;
  @override
  bool isSelfPowered() => (_int(1) & 0x40) != 0;
}

final class _WindowsInterface implements UsbInterface {
  final _WindowsConfiguration _configuration;
  final int _index;

  _WindowsInterface(this._configuration, this._index);

  _WindowsDevice get _device => _configuration._device;

  int _int(int field) => _device._session.integer(
    _Operation.interfaceInt,
    _device._id,
    a: _configuration._index,
    b: _index,
    c: field,
  );

  @override
  String toString() {
    try {
      return 'UsbInterface(id=${getId()}, alternateSetting=${getAlternateSetting()}, '
          'endpoints=${getEndpointCount()})';
    } on StateError {
      return 'UsbInterface(unavailable)';
    }
  }

  @override
  int getAlternateSetting() => _int(1);
  @override
  UsbEndpoint getEndpoint(int index) {
    final endpoint = _WindowsEndpoint(this, _ordinal(index));
    endpoint.getAddress();
    return endpoint;
  }

  @override
  int getEndpointCount() => _int(5);
  @override
  int getId() => _int(0);
  @override
  int getInterfaceClass() => _int(2);
  @override
  int getInterfaceProtocol() => _int(4);
  @override
  int getInterfaceSubclass() => _int(3);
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

  int _int(int field) {
    final device = _interface._device;
    return device._session.integer(
      _Operation.endpointInt,
      device._id,
      a: _interface._configuration._index,
      b: _interface._index,
      c: _index,
      d: field,
    );
  }

  @override
  String toString() {
    try {
      final address = getAddress().toRadixString(16);
      return 'UsbEndpoint(address=0x$address, type=${getType()}, '
          'maxPacketSize=${getMaxPacketSize()})';
    } on StateError {
      return 'UsbEndpoint(unavailable)';
    }
  }

  @override
  int getAddress() => _int(0);
  @override
  int getAttributes() => _int(1);
  @override
  int getDirection() => getAddress() & UsbConstants.USB_ENDPOINT_DIR_MASK;
  @override
  int getEndpointNumber() =>
      getAddress() & UsbConstants.USB_ENDPOINT_NUMBER_MASK;
  @override
  int getInterval() => _int(3);
  @override
  int getMaxPacketSize() => _int(2);
  @override
  int getType() => getAttributes() & UsbConstants.USB_ENDPOINT_XFERTYPE_MASK;
}

final class _WindowsConnection implements UsbDeviceConnection {
  final _WindowsDevice _device;
  final int _id;

  _WindowsConnection(this._device, this._id);

  _WindowsSession get _session => _device._session;

  bool get _active =>
      !_session._ended &&
      _session.integer(_Operation.connectionActive, _id) != 0;

  Future<int> _interfaceOperation(
    _Operation operation,
    UsbInterface intf,
  ) async {
    if (intf is! _WindowsInterface ||
        !identical(intf._device._session, _session)) {
      throw ArgumentError.value(
        intf,
        'intf',
        'Expected a Windows USB interface from this engine',
      );
    }
    return _session.asyncInteger(
      operation,
      _id,
      related: intf._device._id,
      a: intf._configuration._index,
      b: intf._index,
    );
  }

  _WindowsInterface _interface(UsbInterface intf) {
    if (intf is! _WindowsInterface || intf._device != _device) {
      throw ArgumentError.value(
        intf, 'intf', 'Expected an interface from this USB device',
      );
    }
    return intf;
  }

  _WindowsEndpoint _endpoint(UsbEndpoint endpoint) {
    if (endpoint is! _WindowsEndpoint || endpoint._interface._device != _device) {
      throw ArgumentError.value(
        endpoint, 'endpoint', 'Expected an endpoint from this USB device',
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
    final selected = _interface(intf);
    final pipe = endpoint == null ? null : _endpoint(endpoint);
    if (pipe != null) {
      final owner = pipe._interface;
      if (owner._configuration._index != selected._configuration._index ||
          (owner._index != selected._index && owner.getId() != selected.getId())) {
        throw ArgumentError.value(
          endpoint, 'endpoint', 'Endpoint belongs to another interface',
        );
      }
    }
    RangeError.checkValueInInterval(policyType, 0, 0xffffffff, 'policyType');
    final length = value?.length ?? 0;
    RangeError.checkValueInInterval(length, 0, 0xffffffff, 'value length');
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
  Future<bool> claimInterface(UsbInterface intf, {bool force = false}) async {
    if (force) unsupportedWindowsFeature();
    return await _interfaceOperation(_Operation.claim, intf) != 0;
  }

  @override
  Future<bool> releaseInterface(UsbInterface intf) async =>
      await _interfaceOperation(_Operation.release, intf) != 0;
  @override
  Future<bool> setInterface(UsbInterface intf) async =>
      await _interfaceOperation(_Operation.setAlternate, intf) != 0;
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
  Future<int> getFileDescriptor() async => unsupportedWindowsFeature();
  @override
  Future<bool> setConfiguration(UsbConfiguration configuration) async =>
      unsupportedWindowsFeature();
  @override
  Future<int> bulkTransfer(
    UsbEndpoint endpoint,
    Uint8List? buffer, {
    int offset = 0,
    int? length,
    int timeout = 0,
  }) async {
    final pipe = _endpoint(endpoint);
    return _transfer(
      _Operation.transfer, buffer, offset, length, timeout,
      input: pipe.getDirection() == UsbConstants.USB_DIR_IN,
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
    RangeError.checkValueInInterval(requestType, 0, 0xff, 'requestType');
    RangeError.checkValueInInterval(request, 0, 0xff, 'request');
    RangeError.checkValueInInterval(value, 0, 0xffff, 'value');
    RangeError.checkValueInInterval(index, 0, 0xffff, 'index');
    return _transfer(
      _Operation.control, buffer, offset, length, timeout,
      input: (requestType & UsbConstants.USB_ENDPOINT_DIR_MASK) != 0,
      intf: winUsbInterface == null ? null : _interface(winUsbInterface),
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
    RangeError.checkNotNegative(timeout, 'timeout');
    final count = checkedTransferLength(
      buffer,
      offset,
      length,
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
    if (input) _copyInput(buffer, offset, count, reply.value, reply.data);
    return reply.value;
  }
  @override
  Future<UsbRequest?> requestWait({int? timeout}) async {
    if (timeout != null) RangeError.checkNotNegative(timeout, 'timeout');
    final reply = await _session.io(
      _Operation.requestWait, _id, timeout: timeout ?? -1,
    );
    return reply.completed;
  }
  @override
  Future<int> getCurrentAlternateSetting(UsbInterface intf) =>
      _interfaceOperation(_Operation.getAlternate, intf);
  @override
  Future<Uint8List> getDescriptor(
    UsbInterface intf,
    int type,
    int index, {
    int languageId = 0,
    required int length,
  }) async {
    RangeError.checkValueInInterval(type, 0, 0xff, 'type');
    RangeError.checkValueInInterval(index, 0, 0xff, 'index');
    RangeError.checkValueInInterval(languageId, 0, 0xffff, 'languageId');
    RangeError.checkValueInInterval(length, 0, 0xffffffff, 'length');
    final reply = await _session.io(
      _Operation.getDescriptor,
      _id,
      intf: _interface(intf),
      value: index | (type << 8) | (languageId << 16),
      length: length,
    );
    return reply.data ?? Uint8List(0);
  }
  @override
  Future<Uint8List> getPowerPolicy(UsbInterface intf, int policyType) async {
    RangeError.checkValueInInterval(policyType, 0, 0xffffffff, 'policyType');
    final reply = await _session.io(
      _Operation.getPowerPolicy,
      _id,
      intf: _interface(intf),
      value: policyType,
    );
    return reply.data ?? Uint8List(0);
  }
  @override
  Future<bool> setPowerPolicy(
    UsbInterface intf,
    int policyType,
    Uint8List value,
  ) async {
    RangeError.checkValueInInterval(policyType, 0, 0xffffffff, 'policyType');
    final length = value.length;
    RangeError.checkValueInInterval(length, 0, 0xffffffff, 'value length');
    final reply = await _session.io(
      _Operation.setPowerPolicy,
      _id,
      intf: _interface(intf),
      value: policyType,
      source: value,
      length: length,
    );
    return reply.value != 0;
  }
  @override
  Future<bool> resetPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      (await _pipe(_Operation.resetPipe, intf, endpoint)).value != 0;
  @override
  Future<bool> abortPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      (await _pipe(_Operation.abortPipe, intf, endpoint)).value != 0;
  @override
  Future<bool> flushPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      (await _pipe(_Operation.flushPipe, intf, endpoint)).value != 0;
  @override
  Future<bool> setPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
    Uint8List value,
  ) async => (await _pipe(
    _Operation.setPipePolicy, intf, endpoint, policyType: policyType, value: value,
  )).value != 0;
  @override
  Future<Uint8List?> getPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
  ) async {
    final reply = await _pipe(
      _Operation.getPipePolicy, intf, endpoint, policyType: policyType,
    );
    return reply.status == _WindowsSession._absent
        ? null
        : reply.data ?? Uint8List(0);
  }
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
  int? transferredLength;

  WindowsUsbRequest(this.request);

  UsbEndpoint? getEndpoint() {
    final binding = _binding;
    return binding != null && binding.connection._active ? binding.endpoint : null;
  }

  Future<bool> initialize(UsbDeviceConnection connection, UsbEndpoint endpoint) async {
    _checkIdle();
    if (connection is! _WindowsConnection) {
      throw ArgumentError.value(
        connection, 'connection', 'Expected a Windows USB connection',
      );
    }
    if (!connection._active) throw _WindowsSession._inactive();
    final pipe = connection._endpoint(endpoint);
    final type = pipe.getType();
    if (type != UsbConstants.USB_ENDPOINT_XFER_BULK &&
        type != UsbConstants.USB_ENDPOINT_XFER_INT) {
      throw ArgumentError.value(
        endpoint, 'endpoint', 'Expected a bulk or interrupt USB endpoint',
      );
    }
    _binding = (
      connection: connection,
      endpoint: pipe,
      input: pipe.getDirection() == UsbConstants.USB_DIR_IN,
    );
    return true;
  }

  Future<bool> queue(Uint8List? buffer, {required int offset, int? length}) async {
    _checkIdle();
    final binding = _binding;
    if (binding == null) throw StateError('USB request is uninitialized');
    final count = checkedTransferLength(
      buffer,
      offset,
      length,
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

  Future<bool> _queue(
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
      return accepted = reply.value != 0;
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
      if (!await submission.accepted) return false;
    } catch (_) {
      // queue() owns the submission error. There is no accepted I/O to cancel.
      return false;
    }
    if (!identical(_outstanding, submission)) return false;
    final connection = submission.connection;
    final reply = await connection._session.io(
      _Operation.cancel, connection._id, value: submission.token,
    );
    return reply.value != 0;
  }

  Future<void> close() async {
    _checkIdle();
    _binding = null;
  }

  void _checkIdle() {
    if (_outstanding != null) {
      throw StateError('Receive the queued USB request before reusing or closing it');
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
  late final Future<bool> accepted;

  _QueuedTransfer(this.owner, this.connection, this.destination, this.offset, this.capacity);

  UsbRequest deliver(int count, Uint8List? data) {
    try {
      if (destination != null) _copyInput(destination, offset, capacity, count, data);
      owner.transferredLength = count < 0 ? null : count;
      return owner.request;
    } finally {
      discard();
    }
  }

  void discard() {
    if (identical(owner._outstanding, this)) owner._outstanding = null;
  }
}
