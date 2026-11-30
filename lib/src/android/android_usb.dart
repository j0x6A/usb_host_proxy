import 'dart:async';
import 'dart:typed_data';
import 'dart:ui';

import 'package:jni/jni.dart';

import '../usb_configuration.dart';
import '../usb_constants.dart';
import '../usb_device.dart';
import '../usb_device_connection.dart';
import '../usb_endpoint.dart';
import '../usb_interface.dart';
import '../usb_request.dart';
import 'bindings.g.dart' as j;

// Java owns USB resources and validity. Dart owns only JNI references to Java
// views: temporaries are released eagerly, escaping views use native finalizers.
/// Translates Java state/argument failures; other Java exceptions remain intact.
///
/// The caught exception reference is released here only when it is replaced by a
/// Dart error. A rethrown [JThrowable] remains owned by the receiving caller.
T _java<T>(T Function() operation) {
  try {
    return operation();
  } on JThrowable catch (error) {
    if (error.isA(j.IllegalStateException.type)) {
      final message = error.message;
      error.release();
      throw StateError(message);
    }
    if (error.isA(j.IllegalArgumentException.type)) {
      final message = error.message;
      error.release();
      throw ArgumentError(message);
    }
    rethrow;
  }
}

/// Consumes a temporary Java string reference and preserves native null.
String? _string(JString? value) => value?.toDartString(releaseOriginal: true);

/// Adapts one Java completion listener to a Dart future.
///
/// [start] submits work, while [decode] reads the callback's borrowed result.
/// Callback arguments are released after decoding; any escaping object must
/// retain its own JNI reference, as the connection cast below does. Java keeps
/// the listener alive until completion, so Dart releases its proxy after start.
Future<T> _call<T>(
  void Function(j.UsbHostProxy$Completion) start,
  T Function(JObject?) decode,
) {
  final result = Completer<T>();
  final callback = j.UsbHostProxy$Completion.implement(
    j.$UsbHostProxy$Completion(
      success$async: true,
      failure$async: true,
      success: (value) {
        try {
          if (!result.isCompleted) result.complete(decode(value));
        } catch (error, stack) {
          if (!result.isCompleted) result.completeError(error, stack);
        } finally {
          value?.release();
        }
      },
      failure: (error) {
        try {
          // Throw on the JNI thread so JNIgen preserves the original Java
          // exception type, message and stack trace, just like direct calls.
          _java(() => j.UsbHostProxy.rethrowError(error));
          if (!result.isCompleted) {
            result.completeError(StateError('Missing Android error'));
          }
        } catch (failure, stack) {
          if (!result.isCompleted) result.completeError(failure, stack);
        } finally {
          error?.release();
        }
      },
    ),
  );
  try {
    _java(() => start(callback));
  } catch (error, stack) {
    if (!result.isCompleted) result.completeError(error, stack);
  } finally {
    // Android now owns the proxy until the operation finishes. Keeping a Dart
    // JNI reference here would create a Java -> closure -> JNI reference cycle.
    callback.release();
  }
  return result.future;
}

/// Decodes a non-null boxed Boolean without retaining its temporary typed view.
bool _boolean(JObject? value) =>
    value!.as(JBoolean.type).use((v) => v.booleanValue());

/// Decodes an optional callback string; [_call] releases the incoming reference.
String? _resultString(JObject? value) =>
    value?.as(JString.type).use((v) => v.toDartString());

void _checkJniInt(int value, String name) {
  RangeError.checkValueInInterval(value, -0x80000000, 0x7fffffff, name);
}

/// Stages the exact slice in Java memory and snapshots OUT before yielding.
({JByteArray? bytes, int count}) _prepareTransfer(
  Uint8List? buffer,
  int offset,
  int? length,
  bool input,
) {
  final size = buffer?.length ?? 0;
  RangeError.checkValueInInterval(offset, 0, size, 'offset');
  final count = length ?? size - offset;
  RangeError.checkValueInInterval(count, 0, size - offset, 'length');
  _checkJniInt(count, 'length');

  if (input && count > 0) {
    // Uint8List has no writability flag. Check before submitting USB I/O.
    final target = buffer!;
    try {
      target[offset] = target[offset];
    } on UnsupportedError {
      throw ArgumentError(
        'A non-empty USB IN transfer requires a writable buffer',
      );
    }
  }

  final bytes = buffer == null ? null : JByteArray(count);
  try {
    if (!input && count > 0) bytes!.setRange(0, count, buffer!, offset);
    return (bytes: bytes, count: count);
  } catch (_) {
    bytes?.release();
    rethrow;
  }
}

/// Engine-root proxy. Java owns discovery, event admission and all USB lifecycle.
final class AndroidUsb {
  static final AndroidUsb instance = AndroidUsb._();

  /// Initialised once by management/events; conversions never read this field.
  /// Disposal sets it to null without permitting a new binding in the old isolate.
  late j.UsbHostProxy$Session? _reference = _bind();
  final _attached = StreamController<UsbDevice>.broadcast();
  final _detached = StreamController<UsbDevice>.broadcast();
  var _nextRequestToken = 0;
  final _pendingRequests =
      <
        int,
        ({AndroidUsbRequest request, Uint8List? target, int offset, int count})
      >{};

  AndroidUsb._();

  j.UsbHostProxy$Session _bind() {
    if (RootIsolateToken.instance == null) {
      throw StateError('USB objects must be used in the engine root isolate');
    }
    final engineId = PlatformDispatcher.instance.engineId;
    if (engineId == null) throw StateError('No Flutter engine is attached');
    final reference = _java(() => j.UsbHostProxy.session(engineId))!;
    final listener = j.UsbHostProxy$Events.implement(
      j.$UsbHostProxy$Events(
        attached$async: true,
        detached$async: true,
        requestDiscarded$async: true,
        disposed$async: true,
        attached: (device) => _event(_attached, device, false),
        detached: (device) => _event(_detached, device, true),
        requestDiscarded: _discardRequest,
        disposed: () {
          _reference?.release();
          _reference = null;
          unawaited(_attached.close());
          unawaited(_detached.close());
        },
      ),
    );
    try {
      _java(() => reference.listen(listener));
      return reference;
    } catch (_) {
      reference.release();
      rethrow;
    } finally {
      listener.release();
    }
  }

  j.UsbHostProxy$Session get _session =>
      _reference ?? (throw StateError('USB session has ended'));

  /// Java resolves delayed delivery. Dart only manages the callback references
  /// and forwards the accepted payload to its public stream subscribers.
  void _event(
    StreamController<UsbDevice> stream,
    j.UsbHostProxy$Device? device,
    bool detached,
  ) {
    if (device == null) return;
    try {
      if (!stream.hasListener || stream.isClosed || _reference == null) return;
      final accepted = _java(() => _session.eventDevice(device, detached));
      if (accepted != null) stream.add(_AndroidDevice(accepted));
    } catch (error, stack) {
      if (!stream.isClosed && stream.hasListener) stream.addError(error, stack);
    } finally {
      device.release();
    }
  }

  Stream<UsbDevice> get deviceAttached {
    // Bind on first event access; an ended stream stays closed.
    final _ = _reference;
    return _attached.stream;
  }

  Stream<UsbDevice> get deviceDetached {
    final _ = _reference;
    return _detached.stream;
  }

  /// Keeps the returned Java views, releasing only the temporary JNI array.
  Future<Map<String, UsbDevice>> getDeviceList() async => _java(() {
    final array = _session.deviceList()!;
    try {
      final result = <String, UsbDevice>{};
      for (var i = 0; i < array.length; i++) {
        final handle = array[i]!;
        try {
          final device = _AndroidDevice(handle);
          result[device.getDeviceName()] = device;
        } catch (_) {
          handle.release();
          rethrow;
        }
      }
      return result;
    } finally {
      array.release();
    }
  });

  _AndroidDevice _device(UsbDevice device) {
    if (device is! _AndroidDevice) {
      throw ArgumentError.value(
        device,
        'device',
        'Expected an Android USB device',
      );
    }
    return device;
  }

  Future<bool> hasPermission(UsbDevice device) async =>
      _java(() => _session.hasPermission(_device(device).native));

  Future<bool> requestPermission(UsbDevice device) async {
    final session = _session;
    return _call(
      (callback) => session.requestPermission(_device(device).native, callback),
      _boolean,
    );
  }

  Future<void> requestPermissionWithPendingIntent(
    UsbDevice device,
    JObject pendingIntent,
  ) async {
    final session = _session;
    final native = _device(device).native;
    return _call<void>(
      (callback) => session.requestPermissionWithPendingIntent(
        native,
        pendingIntent,
        callback,
      ),
      (_) {},
    );
  }

  Future<UsbDeviceConnection?> openDevice(UsbDevice device) async {
    final session = _session;
    return _call((callback) => session.open(_device(device).native, callback), (
      value,
    ) {
      if (value == null) return null;
      final native = value.as(j.UsbHostProxy$Connection.type);
      try {
        _java(native.checkResult);
        return _AndroidConnection(native);
      } catch (_) {
        native.release();
        rethrow;
      }
    });
  }

  int _registerRequest(
    AndroidUsbRequest request,
    Uint8List? target,
    int offset,
    int count,
  ) {
    final token = ++_nextRequestToken;
    _pendingRequests[token] = (
      request: request,
      target: target,
      offset: offset,
      count: count,
    );
    return token;
  }

  void _discardRequest(int token) {
    _pendingRequests.remove(token);
  }

  UsbRequest? _receiveRequest(
    JObject? value,
  ) => value?.as(j.UsbHostProxy$RequestResult.type).use((result) {
    final pending = _pendingRequests.remove(result.token());
    if (pending == null) throw StateError('Unknown completed USB transfer');
    final count = result.length;
    if (count < 0 || count > pending.count) {
      throw StateError(
        'Android returned $count bytes for a ${pending.count}-byte USB transfer',
      );
    }
    final target = pending.target;
    if (target != null && count > 0) {
      result.data!.use((bytes) {
        target.setRange(
          pending.offset,
          pending.offset + count,
          bytes.getRange(0, count),
        );
      });
    }
    // This is a delivered result, independent of the object's current binding.
    pending.request._transferredLength = count;
    return pending.request.request;
  });

  Future<int> deviceId(String name) async => _java(() {
    final string = name.toJString();
    try {
      return j.UsbDevice.getDeviceId(string);
    } finally {
      string.release();
    }
  });

  Future<String?> deviceName(int id) async {
    _checkJniInt(id, 'id');
    return _java(() => _string(j.UsbDevice.getDeviceName(id)));
  }
}

/// Retains a Java view, which stays inert after Java clears its USB descriptor.
final class _AndroidDevice implements UsbDevice {
  final j.UsbHostProxy$Device native;
  _AndroidDevice(this.native);

  @override
  bool operator ==(Object other) =>
      other is _AndroidDevice && _java(() => native.equals(other.native));
  @override
  int get hashCode => _java(native.hashCode$1);
  @override
  String toString() => _java(native.toString);
  @override
  UsbConfiguration getConfiguration(int index) {
    _checkJniInt(index, 'index');
    return _java(() => _AndroidConfiguration(native.getConfiguration(index)!));
  }
  @override
  int getConfigurationCount() => _java(() => native.configurationCount);
  @override
  int getDeviceClass() => _java(() => native.deviceClass);
  @override
  int getDeviceId() => _java(() => native.deviceId);
  @override
  String getDeviceName() => _java(() => _string(native.deviceName)!);
  @override
  int getDeviceProtocol() => _java(() => native.deviceProtocol);
  @override
  int getDeviceSubclass() => _java(() => native.deviceSubclass);
  @override
  UsbInterface getInterface(int index) {
    _checkJniInt(index, 'index');
    return _java(() => _AndroidInterface(native.getInterface(index)!));
  }
  @override
  int getInterfaceCount() => _java(() => native.interfaceCount);
  @override
  String? getManufacturerName() =>
      _java(() => _string(native.manufacturerName));
  @override
  int getProductId() => _java(() => native.productId);
  @override
  String? getProductName() => _java(() => _string(native.productName));
  @override
  Future<String?> getSerialNumber() => _call(native.serial, _resultString);
  @override
  int getSpeed() => _unsupportedAndroidFeature();
  @override
  int getVendorId() => _java(() => native.vendorId);
  @override
  String getVersion() => _java(() => _string(native.version)!);
  @override
  bool isWinUsbSupported() => _unsupportedAndroidFeature();
}

/// Descriptor reads and validity checks are both performed by the Java view.
final class _AndroidConfiguration implements UsbConfiguration {
  final j.UsbHostProxy$Configuration native;
  _AndroidConfiguration(this.native);
  @override
  String toString() => _java(native.toString);
  @override
  int getId() => _java(() => native.id);
  @override
  UsbInterface getInterface(int index) {
    _checkJniInt(index, 'index');
    return _java(() => _AndroidInterface(native.getInterface(index)!));
  }
  @override
  int getInterfaceCount() => _java(() => native.interfaceCount);
  @override
  int getMaxPower() => _java(() => native.maxPower);
  @override
  String? getName() => _java(() => _string(native.name));
  @override
  bool isRemoteWakeup() => _java(() => native.isRemoteWakeup);
  @override
  bool isSelfPowered() => _java(() => native.isSelfPowered);
}

final class _AndroidInterface implements UsbInterface {
  final j.UsbHostProxy$Interface native;
  _AndroidInterface(this.native);
  @override
  String toString() => _java(native.toString);
  @override
  int getAlternateSetting() => _java(() => native.alternateSetting);
  @override
  UsbEndpoint getEndpoint(int index) {
    _checkJniInt(index, 'index');
    return _java(() => _AndroidEndpoint(native.getEndpoint(index)!));
  }
  @override
  int getEndpointCount() => _java(() => native.endpointCount);
  @override
  int getId() => _java(() => native.id);
  @override
  int getInterfaceClass() => _java(() => native.interfaceClass);
  @override
  int getInterfaceProtocol() => _java(() => native.interfaceProtocol);
  @override
  int getInterfaceSubclass() => _java(() => native.interfaceSubclass);
  @override
  String? getName() => _java(() => _string(native.name));
}

final class _AndroidEndpoint implements UsbEndpoint {
  final j.UsbHostProxy$Endpoint native;
  _AndroidEndpoint(this.native);
  @override
  String toString() => _java(native.toString);
  @override
  int getAddress() => _java(() => native.address);
  @override
  int getAttributes() => _java(() => native.attributes);
  @override
  int getDirection() => _java(() => native.direction);
  @override
  int getEndpointNumber() => _java(() => native.endpointNumber);
  @override
  int getInterval() => _java(() => native.interval);
  @override
  int getMaxPacketSize() => _java(() => native.maxPacketSize);
  @override
  int getType() => _java(() => native.type$1);
}

final class AndroidUsbRequest {
  final UsbRequest request;
  ({_AndroidEndpoint endpoint, j.UsbHostProxy$Request native})? _binding;
  bool _initializing = false;
  Future<void>? _closing;
  int? _transferredLength;

  AndroidUsbRequest(this.request);

  int? get transferredLength => _transferredLength;

  UsbEndpoint? getEndpoint() {
    final binding = _binding;
    return binding != null && _java(() => binding.native.isOpen)
        ? binding.endpoint
        : null;
  }

  void _checkBindingStable() {
    if (_initializing || _closing != null) {
      throw StateError('USB request binding is changing');
    }
  }

  Future<bool> initialize(
    UsbDeviceConnection connection,
    UsbEndpoint endpoint,
  ) async {
    _checkBindingStable();
    if (connection is! _AndroidConnection) {
      throw ArgumentError.value(
        connection,
        'connection',
        'Expected an Android USB connection',
      );
    }
    if (endpoint is! _AndroidEndpoint) {
      throw ArgumentError.value(
        endpoint,
        'endpoint',
        'Expected an Android USB endpoint',
      );
    }
    _initializing = true;
    try {
      await _releaseBinding();
      final native = await _call(
        (callback) =>
            connection.native.initializeRequest(endpoint.native, callback),
        (value) => value?.as(j.UsbHostProxy$Request.type),
      );
      if (native == null) return false;
      _binding = (endpoint: endpoint, native: native);
      return true;
    } finally {
      _initializing = false;
    }
  }

  Future<bool> queue(
    Uint8List? buffer, {
    required int offset,
    int? length,
  }) async {
    _checkBindingStable();
    final native = _binding?.native;
    if (native == null) throw StateError('USB request is uninitialized');
    final input = _java(() => native.input);
    final (bytes: bytes, count: count) = _prepareTransfer(
      buffer,
      offset,
      length,
      input,
    );
    final android = AndroidUsb.instance;
    final Future<bool> queued;
    try {
      queued = _call((callback) {
        final token = android._registerRequest(
          this,
          input ? buffer : null,
          offset,
          count,
        );
        try {
          native.queue(bytes, token, callback);
        } catch (_) {
          android._discardRequest(token);
          rethrow;
        }
      }, _boolean);
    } finally {
      // The worker holds the Java bytes after submission. No Dart view aliases them.
      bytes?.release();
    }
    return queued;
  }

  Future<bool> cancel() async {
    _checkBindingStable();
    final native = _binding?.native;
    return native == null ? false : _call(native.cancel, _boolean);
  }

  Future<void> close() async {
    final closing = _closing;
    if (closing != null) return closing;
    _checkBindingStable();
    if (_binding == null) return;
    return _closing = _releaseBinding().whenComplete(() => _closing = null);
  }

  Future<void> _releaseBinding() async {
    final binding = _binding;
    if (binding == null) return;
    await _call(binding.native.close, (_) {});
    _binding = null;
    binding.native.release();
  }
}

/// Only explicit API calls reach close. Java owns detach/session cleanup and
/// rejects closed connections; the retained JNI view is finalized independently.
final class _AndroidConnection implements UsbDeviceConnection {
  final j.UsbHostProxy$Connection native;
  _AndroidConnection(this.native);

  j.UsbHostProxy$Interface _interface(UsbInterface intf) {
    if (intf is! _AndroidInterface) {
      throw ArgumentError.value(
        intf,
        'intf',
        'Expected an Android USB interface',
      );
    }
    return intf.native;
  }

  @override
  Future<int> getFileDescriptor() async => _java(native.fileDescriptor);

  /// The copied bytes belong to Dart; Java owns the native connection and array.
  @override
  Future<Uint8List?> getRawDescriptors() async => _java(() {
    final array = native.rawDescriptors();
    if (array == null) return null;
    try {
      final bytes = array.getRange(0, array.length);
      return Uint8List.view(
        bytes.buffer,
        bytes.offsetInBytes,
        bytes.lengthInBytes,
      );
    } finally {
      array.release();
    }
  });
  @override
  Future<String?> getSerial() => _call(native.serial, _resultString);
  @override
  Future<bool> claimInterface(UsbInterface intf, {bool force = false}) => _call(
    (callback) => native.claimInterface(_interface(intf), force, callback),
    _boolean,
  );
  @override
  Future<bool> releaseInterface(UsbInterface intf) => _call(
    (callback) => native.releaseInterface(_interface(intf), callback),
    _boolean,
  );
  @override
  Future<bool> setInterface(UsbInterface intf) => _call(
    (callback) => native.setInterface(_interface(intf), callback),
    _boolean,
  );
  @override
  Future<bool> setConfiguration(UsbConfiguration configuration) =>
      _call((callback) {
        if (configuration is! _AndroidConfiguration) {
          throw ArgumentError.value(
            configuration,
            'configuration',
            'Expected an Android USB configuration',
          );
        }
        native.setConfiguration(configuration.native, callback);
      }, _boolean);
  @override
  Future<void> close() => _call(native.close, (_) {});

  /// The worker owns its Java array until native return, even if the session
  /// ends earlier. Only a successful IN result is copied into the Dart view.
  Future<int> _transfer(
    Uint8List? buffer, {
    required int offset,
    required int? length,
    required bool input,
    required void Function(JByteArray?, j.UsbHostProxy$Completion) start,
  }) async {
    final (bytes: bytes, count: count) = _prepareTransfer(
      buffer,
      offset,
      length,
      input,
    );
    try {
      final transferred = await _call(
        (callback) => start(bytes, callback),
        (value) => value!.as(JInteger.type).use((n) => n.intValue()),
      );
      if (input && transferred > 0) {
        if (transferred > count) {
          throw StateError(
            'Android returned $transferred bytes for a $count-byte USB transfer',
          );
        }
        buffer!.setRange(
          offset,
          offset + transferred,
          bytes!.getRange(0, transferred),
        );
      }
      return transferred;
    } finally {
      bytes?.release();
    }
  }

  @override
  Future<int> bulkTransfer(
    UsbEndpoint endpoint,
    Uint8List? buffer, {
    int offset = 0,
    int? length,
    int timeout = 0,
  }) async {
    if (endpoint is! _AndroidEndpoint) {
      throw ArgumentError.value(
        endpoint,
        'endpoint',
        'Expected an Android USB endpoint',
      );
    }
    _checkJniInt(timeout, 'timeout');
    return _transfer(
      buffer,
      offset: offset,
      length: length,
      input: endpoint.getDirection() == UsbConstants.USB_DIR_IN,
      start: (bytes, callback) =>
          native.bulkTransfer(endpoint.native, bytes, timeout, callback),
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
    if (winUsbInterface != null) _unsupportedAndroidFeature();
    _checkJniInt(requestType, 'requestType');
    _checkJniInt(request, 'request');
    _checkJniInt(value, 'value');
    _checkJniInt(index, 'index');
    _checkJniInt(timeout, 'timeout');
    return _transfer(
      buffer,
      offset: offset,
      length: length,
      input: (requestType & UsbConstants.USB_ENDPOINT_DIR_MASK) != 0,
      start: (bytes, callback) => native.controlTransfer(
        requestType,
        request,
        value,
        index,
        bytes,
        timeout,
        callback,
      ),
    );
  }

  @override
  Future<UsbRequest?> requestWait({int? timeout}) async {
    if (timeout != null && timeout < 0) {
      throw ArgumentError.value(
        timeout,
        'timeout',
        'USB wait timeout must be non-negative',
      );
    }
    try {
      return await _call(
        (callback) => native.requestWait(timeout ?? -1, callback),
        AndroidUsb.instance._receiveRequest,
      );
    } on JThrowable catch (error) {
      if (!error.isA(j.TimeoutException.type)) rethrow;
      final message = error.message;
      error.release();
      throw TimeoutException(
        message.isEmpty ? 'No USB request completed' : message,
      );
    }
  }

  // WinUSB extensions remain unsupported on Android.
  @override
  Future<int> getCurrentAlternateSetting(UsbInterface intf) async =>
      _unsupportedAndroidFeature();
  @override
  Future<Uint8List> getDescriptor(
    UsbInterface intf,
    int type,
    int index, {
    int languageId = 0,
    required int length,
  }) async => _unsupportedAndroidFeature();
  @override
  Future<Uint8List> getPowerPolicy(UsbInterface intf, int policyType) async =>
      _unsupportedAndroidFeature();
  @override
  Future<bool> setPowerPolicy(
    UsbInterface intf,
    int policyType,
    Uint8List value,
  ) async => _unsupportedAndroidFeature();
  @override
  Future<bool> resetPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      _unsupportedAndroidFeature();
  @override
  Future<bool> abortPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      _unsupportedAndroidFeature();
  @override
  Future<bool> flushPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      _unsupportedAndroidFeature();
  @override
  Future<bool> setPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
    Uint8List value,
  ) async => _unsupportedAndroidFeature();
  @override
  Future<Uint8List?> getPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
  ) async => _unsupportedAndroidFeature();
}

Never _unsupportedAndroidFeature() =>
    throw UnsupportedError('Unsupported feature under Android');
