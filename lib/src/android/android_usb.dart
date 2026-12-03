import 'dart:async';
import 'dart:typed_data';
import 'dart:ui';

import 'package:jni/jni.dart';

import '../transfer_buffer.dart';
import '../usb_configuration.dart';
import '../usb_constants.dart';
import '../usb_device.dart';
import '../usb_device_connection.dart';
import '../usb_endpoint.dart';
import '../usb_exception.dart';
import '../usb_interface.dart';
import '../usb_request.dart';
import 'bindings.g.dart' as j;

// Java owns USB resources and validity. Dart owns only JNI references to Java
// views: temporaries are released eagerly, escaping views use native finalizers.

/// Consumes a temporary Java string reference and preserves native null.
String? _string(JString? value) => value?.toDartString(releaseOriginal: true);

String _javaClassName(JThrowable error) {
  return JClass.forName('java.lang.Class').use((metaClass) {
    final getName = metaClass.instanceMethodId('getName', '()Ljava/lang/String;');
    return error.jClass.use((type) {
      final name = getName.call(type, JString.type, []);
      return name.toDartString(releaseOriginal: true);
    });
  });
}

T _jni<T>(String operation, T Function() invoke, {String? entryPoint}) {
  try {
    return invoke();
  } on JThrowable catch (error, stack) {
    const types = {
      'java.lang.IndexOutOfBoundsException': UsbErrorType.range,
      'java.nio.BufferOverflowException': UsbErrorType.range,
      'java.lang.IllegalArgumentException': UsbErrorType.argument,
      'java.lang.IllegalStateException': UsbErrorType.state,
      'java.lang.UnsupportedOperationException': UsbErrorType.unsupported,
      'java.util.concurrent.TimeoutException': UsbErrorType.timeout,
      'java.lang.SecurityException': UsbErrorType.other,
      'java.lang.InterruptedException': UsbErrorType.other,
      'java.util.concurrent.RejectedExecutionException': UsbErrorType.other,
    };
    for (final entry in types.entries) {
      if (JClass.forName(entry.key).use(error.isInstanceOf)) {
        final origin = entryPoint == null ? '' : '$entryPoint/';
        final failure = error.use(
          (error) => UsbException(
            error.toString(),
            type: entry.value,
            source: '$operation/Android/$origin${_javaClassName(error)}',
          ),
        );
        Error.throwWithStackTrace(failure, stack);
      }
    }
    rethrow;
  }
}

/// Adapts one Java completion listener to a Dart future.
///
/// [start] submits work, while [decode] reads the callback's borrowed result.
/// Callback arguments are released after decoding; any escaping object must
/// retain its own JNI reference, as the connection cast below does. Java keeps
/// the listener alive until completion, so Dart releases its proxy after start.
Future<T> _call<T>(
  String operation,
  void Function(j.UsbHostProxy$Completion) start,
  T Function(JObject?) decode, {
  String? entryPoint,
}) {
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
          _jni(
            operation,
            () => j.UsbHostProxy.rethrowError(error),
            entryPoint: entryPoint,
          );
        } catch (failure, stack) {
          if (!result.isCompleted) result.completeError(failure, stack);
        } finally {
          error?.release();
        }
      },
    ),
  );
  try {
    _jni(operation, () => start(callback), entryPoint: entryPoint);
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

void _requireSuccess(JObject? value, String operation, String message) {
  if (!_boolean(value)) {
    throw UsbException(
      message,
      type: UsbErrorType.other,
      source: '$operation/Android/false result',
    );
  }
}

/// Decodes an optional callback string; [_call] releases the incoming reference.
String? _resultString(JObject? value) =>
    value?.as(JString.type).use((v) => v.toDartString());

void _checkJniInt(int value, String name, String operation) {
  checkUsbRange(value, -0x80000000, 0x7fffffff, name, operation);
}

/// Stages the exact slice in Java memory and snapshots OUT before yielding.
({JByteArray? bytes, int count}) _prepareTransfer(
  Uint8List? buffer,
  int offset,
  int? length,
  bool input,
  String operation,
) {
  final count = checkedTransferLength(
    buffer,
    offset,
    length,
    operation: operation,
    input: input,
    maximum: 0x7fffffff,
  );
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
      throw const UsbException(
        'USB objects must be used in the engine root isolate',
        type: UsbErrorType.state,
        source: 'Android USB session binding/Dart/root isolate',
      );
    }
    final engineId = PlatformDispatcher.instance.engineId;
    if (engineId == null) {
      throw const UsbException(
        'No Flutter engine is attached',
        type: UsbErrorType.state,
        source: 'Android USB session binding/Dart/engine',
      );
    }
    final reference = j.UsbHostProxy.session(engineId)!;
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
      reference.listen(listener);
      return reference;
    } catch (_) {
      reference.release();
      rethrow;
    } finally {
      listener.release();
    }
  }

  j.UsbHostProxy$Session _session(String operation) =>
      _jni(
        operation,
        () => _reference,
        entryPoint: 'UsbHostProxy session binding',
      ) ??
      (throw UsbException(
        'USB session has ended',
        type: UsbErrorType.state,
        source: '$operation/Dart/session',
      ));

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
      final operation = detached
          ? 'UsbManager.deviceDetached'
          : 'UsbManager.deviceAttached';
      final accepted = _jni(
        operation,
        () => _reference!.eventDevice(device, detached),
      );
      if (accepted != null) stream.add(_AndroidDevice(accepted));
    } catch (error, stack) {
      if (!stream.isClosed && stream.hasListener) stream.addError(error, stack);
    } finally {
      device.release();
    }
  }

  Stream<UsbDevice> get deviceAttached {
    // Bind on first event access; an ended stream stays closed.
    _jni(
      'UsbManager.deviceAttached',
      () => _reference,
      entryPoint: 'UsbHostProxy session binding',
    );
    return _attached.stream;
  }

  Stream<UsbDevice> get deviceDetached {
    _jni(
      'UsbManager.deviceDetached',
      () => _reference,
      entryPoint: 'UsbHostProxy session binding',
    );
    return _detached.stream;
  }

  /// Keeps the returned Java views, releasing only the temporary JNI array.
  Future<Map<String, UsbDevice>> getDeviceList() async {
    const operation = 'UsbManager.getDeviceList';
    final session = _session(operation);
    final array = _jni(operation, session.deviceList)!;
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
  }

  _AndroidDevice _device(UsbDevice device, String operation) {
    if (device is! _AndroidDevice) {
      throw UsbException(
        'Expected an Android USB device',
        type: UsbErrorType.argument,
        source: '$operation/Dart/device',
      );
    }
    return device;
  }

  Future<bool> hasPermission(UsbDevice device) async {
    const operation = 'UsbManager.hasPermission';
    final session = _session(operation);
    return _jni(
      operation,
      () => session.hasPermission(_device(device, operation).native),
    );
  }

  Future<bool> requestPermission(UsbDevice device) async {
    const operation = 'UsbManager.requestPermission';
    final session = _session(operation);
    return _call(
      operation,
      (callback) => session.requestPermission(
        _device(device, operation).native,
        callback,
      ),
      _boolean,
    );
  }

  Future<void> requestPermissionWithPendingIntent(
    UsbDevice device,
    JObject pendingIntent,
  ) async {
    const operation = 'UsbManager.requestPermissionWithPendingIntent';
    final session = _session(operation);
    final native = _device(device, operation).native;
    return _call<void>(
      operation,
      (callback) => session.requestPermissionWithPendingIntent(
        native,
        pendingIntent,
        callback,
      ),
      (_) {},
    );
  }

  Future<UsbDeviceConnection> openDevice(UsbDevice device) async {
    const operation = 'UsbManager.openDevice';
    final session = _session(operation);
    return _call(
      operation,
      (callback) => session.open(_device(device, operation).native, callback),
      (value) {
        if (value == null) {
          throw const UsbException(
            'Android could not open the USB device',
            type: UsbErrorType.other,
            source: '$operation/Android/null result',
          );
        }
        final native = value.as(j.UsbHostProxy$Connection.type);
        try {
          _jni(
            operation,
            native.checkResult,
            entryPoint: 'UsbHostProxy.Connection.checkResult',
          );
          return _AndroidConnection(native);
        } catch (_) {
          native.release();
          rethrow;
        }
      },
    );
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

  UsbRequest _receiveRequest(JObject? value) {
    if (value == null) {
      throw const UsbException(
        'Android could not receive a USB request',
        type: UsbErrorType.other,
        source: 'UsbDeviceConnection.requestWait/Android/null result',
      );
    }
    return value.as(j.UsbHostProxy$RequestResult.type).use((result) {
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
  }

  Future<int> deviceId(String name) async {
    final string = name.toJString();
    try {
      return _jni<int>(
        'UsbDevice.getDeviceIdFromName',
        () => j.UsbDevice.getDeviceId(string),
      );
    } finally {
      string.release();
    }
  }

  Future<String?> deviceName(int id) async {
    const operation = 'UsbDevice.getDeviceNameFromId';
    _checkJniInt(id, 'id', operation);
    return _string(_jni(operation, () => j.UsbDevice.getDeviceName(id)));
  }
}

/// Retains a Java view, which stays inert after Java clears its USB descriptor.
final class _AndroidDevice implements UsbDevice {
  final j.UsbHostProxy$Device native;
  _AndroidDevice(this.native);

  @override
  bool operator ==(Object other) =>
      other is _AndroidDevice && native.equals(other.native);
  @override
  int get hashCode => native.hashCode$1();
  @override
  String toString() => native.toString();
  @override
  UsbConfiguration getConfiguration(int index) {
    const operation = 'UsbDevice.getConfiguration';
    _checkJniInt(index, 'index', operation);
    return _AndroidConfiguration(_jni(operation, () => native.getConfiguration(index))!);
  }
  @override
  int getConfigurationCount() =>
      _jni('UsbDevice.getConfigurationCount', () => native.configurationCount);
  @override
  int getDeviceClass() =>
      _jni('UsbDevice.getDeviceClass', () => native.deviceClass);
  @override
  int getDeviceId() =>
      _jni('UsbDevice.getDeviceId', () => native.deviceId);
  @override
  String getDeviceName() => _string(native.deviceName)!;
  @override
  int getDeviceProtocol() =>
      _jni('UsbDevice.getDeviceProtocol', () => native.deviceProtocol);
  @override
  int getDeviceSubclass() =>
      _jni('UsbDevice.getDeviceSubclass', () => native.deviceSubclass);
  @override
  UsbInterface getInterface(int index) {
    const operation = 'UsbDevice.getInterface';
    _checkJniInt(index, 'index', operation);
    return _AndroidInterface(_jni(operation, () => native.getInterface(index))!);
  }
  @override
  int getInterfaceCount() =>
      _jni('UsbDevice.getInterfaceCount', () => native.interfaceCount);
  @override
  String? getManufacturerName() =>
      _string(_jni('UsbDevice.getManufacturerName', () => native.manufacturerName));
  @override
  int getProductId() =>
      _jni('UsbDevice.getProductId', () => native.productId);
  @override
  String? getProductName() =>
      _string(_jni('UsbDevice.getProductName', () => native.productName));
  @override
  Future<String?> getSerialNumber() =>
      _call('UsbDevice.getSerialNumber', native.serial, _resultString);
  @override
  int getSpeed() => _unsupportedAndroidFeature('UsbDevice.getSpeed');
  @override
  int getVendorId() =>
      _jni('UsbDevice.getVendorId', () => native.vendorId);
  @override
  String getVersion() =>
      _string(_jni('UsbDevice.getVersion', () => native.version))!;
  @override
  bool isWinUsbSupported() => _unsupportedAndroidFeature('UsbDevice.isWinUsbSupported');
}

/// Descriptor reads and validity checks are both performed by the Java view.
final class _AndroidConfiguration implements UsbConfiguration {
  final j.UsbHostProxy$Configuration native;
  _AndroidConfiguration(this.native);
  @override
  String toString() => native.toString();
  @override
  int getId() =>
      _jni('UsbConfiguration.getId', () => native.id);
  @override
  UsbInterface getInterface(int index) {
    const operation = 'UsbConfiguration.getInterface';
    _checkJniInt(index, 'index', operation);
    return _AndroidInterface(_jni(operation, () => native.getInterface(index))!);
  }
  @override
  int getInterfaceCount() =>
      _jni('UsbConfiguration.getInterfaceCount', () => native.interfaceCount);
  @override
  int getMaxPower() =>
      _jni('UsbConfiguration.getMaxPower', () => native.maxPower);
  @override
  String? getName() =>
      _string(_jni('UsbConfiguration.getName', () => native.name));
  @override
  bool isRemoteWakeup() =>
      _jni('UsbConfiguration.isRemoteWakeup', () => native.isRemoteWakeup);
  @override
  bool isSelfPowered() =>
      _jni('UsbConfiguration.isSelfPowered', () => native.isSelfPowered);
}

final class _AndroidInterface implements UsbInterface {
  final j.UsbHostProxy$Interface native;
  _AndroidInterface(this.native);
  @override
  String toString() => native.toString();
  @override
  int getAlternateSetting() =>
      _jni('UsbInterface.getAlternateSetting', () => native.alternateSetting);
  @override
  UsbEndpoint getEndpoint(int index) {
    const operation = 'UsbInterface.getEndpoint';
    _checkJniInt(index, 'index', operation);
    return _AndroidEndpoint(_jni(operation, () => native.getEndpoint(index))!);
  }
  @override
  int getEndpointCount() =>
      _jni('UsbInterface.getEndpointCount', () => native.endpointCount);
  @override
  int getId() =>
      _jni('UsbInterface.getId', () => native.id);
  @override
  int getInterfaceClass() =>
      _jni('UsbInterface.getInterfaceClass', () => native.interfaceClass);
  @override
  int getInterfaceProtocol() =>
      _jni('UsbInterface.getInterfaceProtocol', () => native.interfaceProtocol);
  @override
  int getInterfaceSubclass() =>
      _jni('UsbInterface.getInterfaceSubclass', () => native.interfaceSubclass);
  @override
  String? getName() =>
      _string(_jni('UsbInterface.getName', () => native.name));
}

final class _AndroidEndpoint implements UsbEndpoint {
  final j.UsbHostProxy$Endpoint native;
  _AndroidEndpoint(this.native);
  @override
  String toString() => native.toString();
  @override
  int getAddress() =>
      _jni('UsbEndpoint.getAddress', () => native.address);
  @override
  int getAttributes() =>
      _jni('UsbEndpoint.getAttributes', () => native.attributes);
  @override
  int getDirection() =>
      _jni('UsbEndpoint.getDirection', () => native.direction);
  @override
  int getEndpointNumber() =>
      _jni('UsbEndpoint.getEndpointNumber', () => native.endpointNumber);
  @override
  int getInterval() =>
      _jni('UsbEndpoint.getInterval', () => native.interval);
  @override
  int getMaxPacketSize() =>
      _jni('UsbEndpoint.getMaxPacketSize', () => native.maxPacketSize);
  @override
  int getType() =>
      _jni('UsbEndpoint.getType', () => native.type$1);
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
    return binding != null && binding.native.isOpen
        ? binding.endpoint
        : null;
  }

  void _checkBindingStable(String operation) {
    if (_initializing || _closing != null) {
      throw UsbException(
        'USB request binding is changing',
        type: UsbErrorType.state,
        source: '$operation/Dart/binding',
      );
    }
  }

  Future<void> initialize(
    UsbDeviceConnection connection,
    UsbEndpoint endpoint,
  ) async {
    const operation = 'UsbRequest.initialize';
    _checkBindingStable(operation);
    if (connection is! _AndroidConnection) {
      throw const UsbException(
        'Expected an Android USB connection',
        type: UsbErrorType.argument,
        source: '$operation/Dart/connection',
      );
    }
    if (endpoint is! _AndroidEndpoint) {
      throw const UsbException(
        'Expected an Android USB endpoint',
        type: UsbErrorType.argument,
        source: '$operation/Dart/endpoint',
      );
    }
    _initializing = true;
    try {
      await _releaseBinding(operation);
      final native = await _call(
        operation,
        (callback) =>
            connection.native.initializeRequest(endpoint.native, callback),
        (value) => value?.as(j.UsbHostProxy$Request.type),
        entryPoint: 'UsbHostProxy.Connection.initializeRequest',
      );
      if (native == null) {
        // The proxy returns null after the framework declines initialization.
        throw const UsbException(
          'Android could not initialize the USB request',
          type: UsbErrorType.other,
          source: '$operation/Android/framework/false result',
        );
      }
      _binding = (endpoint: endpoint, native: native);
    } finally {
      _initializing = false;
    }
  }

  Future<void> queue(
    Uint8List? buffer, {
    required int offset,
    int? length,
  }) async {
    const operation = 'UsbRequest.queue';
    _checkBindingStable(operation);
    final native = _binding?.native;
    if (native == null) {
      throw const UsbException(
        'USB request is uninitialized',
        type: UsbErrorType.state,
        source: '$operation/Dart/binding',
      );
    }
    final input = native.input;
    final (bytes: bytes, count: count) = _prepareTransfer(
      buffer,
      offset,
      length,
      input,
      operation,
    );
    final android = AndroidUsb.instance;
    final Future<void> queued;
    try {
      queued = _call<void>(
        operation,
        (callback) {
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
        },
        (value) => _requireSuccess(
          value,
          operation,
          'Android could not queue the USB request',
        ),
      );
    } finally {
      // The worker holds the Java bytes after submission. No Dart view aliases them.
      bytes?.release();
    }
    return queued;
  }

  Future<bool> cancel() async {
    const operation = 'UsbRequest.cancel';
    _checkBindingStable(operation);
    final native = _binding?.native;
    return native == null ? false : _call(operation, native.cancel, _boolean);
  }

  Future<void> close() async {
    const operation = 'UsbRequest.close';
    final closing = _closing;
    if (closing != null) return closing;
    _checkBindingStable(operation);
    if (_binding == null) return;
    return _closing = _releaseBinding(operation).whenComplete(
      () => _closing = null,
    );
  }

  Future<void> _releaseBinding(String operation) async {
    final binding = _binding;
    if (binding == null) return;
    await _call<void>(
      operation,
      binding.native.close,
      (_) {},
      entryPoint: 'UsbHostProxy.Request.close',
    );
    _binding = null;
    binding.native.release();
  }
}

/// Only explicit API calls reach close. Java owns detach/session cleanup and
/// rejects closed connections; the retained JNI view is finalized independently.
final class _AndroidConnection implements UsbDeviceConnection {
  final j.UsbHostProxy$Connection native;
  _AndroidConnection(this.native);

  j.UsbHostProxy$Interface _interface(UsbInterface intf, String operation) {
    if (intf is! _AndroidInterface) {
      throw UsbException(
        'Expected an Android USB interface',
        type: UsbErrorType.argument,
        source: '$operation/Dart/intf',
      );
    }
    return intf.native;
  }

  @override
  Future<int> getFileDescriptor() async {
    const operation = 'UsbDeviceConnection.getFileDescriptor';
    final descriptor = _jni(operation, native.fileDescriptor);
    if (descriptor < 0) {
      throw UsbException(
        'Android could not provide the USB file descriptor',
        type: descriptor == -1 ? UsbErrorType.state : UsbErrorType.other,
        value: descriptor,
        source: '$operation/Android/negative result',
      );
    }
    return descriptor;
  }

  /// The copied bytes belong to Dart; Java owns the native connection and array.
  @override
  Future<Uint8List?> getRawDescriptors() async {
    final array = _jni(
      'UsbDeviceConnection.getRawDescriptors',
      native.rawDescriptors,
    );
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
  }
  @override
  Future<String?> getSerial() =>
      _call('UsbDeviceConnection.getSerial', native.serial, _resultString);
  @override
  Future<void> claimInterface(UsbInterface intf, {bool force = false}) {
    const operation = 'UsbDeviceConnection.claimInterface';
    return _call<void>(
      operation,
      (callback) => native.claimInterface(_interface(intf, operation), force, callback),
      (value) => _requireSuccess(
        value,
        operation,
        'Android could not claim the USB interface',
      ),
    );
  }
  @override
  Future<void> releaseInterface(UsbInterface intf) {
    const operation = 'UsbDeviceConnection.releaseInterface';
    return _call<void>(
      operation,
      (callback) => native.releaseInterface(_interface(intf, operation), callback),
      (value) => _requireSuccess(
        value,
        operation,
        'Android could not release the USB interface',
      ),
    );
  }
  @override
  Future<void> setInterface(UsbInterface intf) {
    const operation = 'UsbDeviceConnection.setInterface';
    return _call<void>(
      operation,
      (callback) => native.setInterface(_interface(intf, operation), callback),
      (value) => _requireSuccess(
        value,
        operation,
        'Android could not set the USB interface',
      ),
    );
  }
  @override
  Future<void> setConfiguration(UsbConfiguration configuration) {
    const operation = 'UsbDeviceConnection.setConfiguration';
    return _call<void>(
      operation,
      (callback) {
        if (configuration is! _AndroidConfiguration) {
          throw const UsbException(
            'Expected an Android USB configuration',
            type: UsbErrorType.argument,
            source: '$operation/Dart/configuration',
          );
        }
        native.setConfiguration(configuration.native, callback);
      },
      (value) => _requireSuccess(
        value,
        operation,
        'Android could not set the USB configuration',
      ),
    );
  }
  @override
  Future<void> close() =>
      _call<void>('UsbDeviceConnection.close', native.close, (_) {});

  /// The worker owns its Java array until native return, even if the session
  /// ends earlier. Only a successful IN result is copied into the Dart view.
  Future<int> _transfer(
    String operation,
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
      operation,
    );
    try {
      final transferred = await _call(
        operation,
        (callback) => start(bytes, callback),
        (value) => value!.as(JInteger.type).use((n) => n.intValue()),
      );
      if (transferred < 0) {
        throw UsbException(
          'Android USB transfer failed',
          type: UsbErrorType.other,
          value: transferred,
          source: '$operation/Android/negative result',
        );
      }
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
    const operation = 'UsbDeviceConnection.bulkTransfer';
    if (endpoint is! _AndroidEndpoint) {
      throw const UsbException(
        'Expected an Android USB endpoint',
        type: UsbErrorType.argument,
        source: '$operation/Dart/endpoint',
      );
    }
    _checkJniInt(timeout, 'timeout', operation);
    return _transfer(
      operation,
      buffer,
      offset: offset,
      length: length,
      input: _jni(
        operation,
        () => endpoint.native.direction,
        entryPoint: 'UsbHostProxy.Endpoint.getDirection',
      ) == UsbConstants.USB_DIR_IN,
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
    const operation = 'UsbDeviceConnection.controlTransfer';
    if (winUsbInterface != null) _unsupportedAndroidFeature(operation);
    _checkJniInt(requestType, 'requestType', operation);
    _checkJniInt(request, 'request', operation);
    _checkJniInt(value, 'value', operation);
    _checkJniInt(index, 'index', operation);
    _checkJniInt(timeout, 'timeout', operation);
    return _transfer(
      operation,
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
  Future<UsbRequest> requestWait({int? timeout}) async {
    const operation = 'UsbDeviceConnection.requestWait';
    if (timeout != null && timeout < 0) {
      throw UsbException(
        'USB wait timeout must be non-negative',
        type: UsbErrorType.range,
        value: timeout,
        source: '$operation/Dart/timeout',
      );
    }
    return _call(
      operation,
      (callback) => native.requestWait(timeout ?? -1, callback),
      AndroidUsb.instance._receiveRequest,
    );
  }

  // WinUSB extensions remain unsupported on Android.
  @override
  Future<int> getCurrentAlternateSetting(UsbInterface intf) async =>
      _unsupportedAndroidFeature('UsbDeviceConnection.getCurrentAlternateSetting');
  @override
  Future<Uint8List> getDescriptor(
    UsbInterface intf,
    int type,
    int index, {
    int languageId = 0,
    required int length,
  }) async => _unsupportedAndroidFeature('UsbDeviceConnection.getDescriptor');
  @override
  Future<Uint8List> getPowerPolicy(UsbInterface intf, int policyType) async =>
      _unsupportedAndroidFeature('UsbDeviceConnection.getPowerPolicy');
  @override
  Future<void> setPowerPolicy(
    UsbInterface intf,
    int policyType,
    Uint8List value,
  ) async => _unsupportedAndroidFeature('UsbDeviceConnection.setPowerPolicy');
  @override
  Future<void> resetPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      _unsupportedAndroidFeature('UsbDeviceConnection.resetPipe');
  @override
  Future<void> abortPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      _unsupportedAndroidFeature('UsbDeviceConnection.abortPipe');
  @override
  Future<void> flushPipe(UsbInterface intf, UsbEndpoint endpoint) async =>
      _unsupportedAndroidFeature('UsbDeviceConnection.flushPipe');
  @override
  Future<void> setPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
    Uint8List value,
  ) async => _unsupportedAndroidFeature('UsbDeviceConnection.setPipePolicy');
  @override
  Future<Uint8List> getPipePolicy(
    UsbInterface intf,
    UsbEndpoint? endpoint,
    int policyType,
  ) async => _unsupportedAndroidFeature('UsbDeviceConnection.getPipePolicy');
}

Never _unsupportedAndroidFeature(String operation) => throw UsbException(
  'Unsupported feature under Android',
  type: UsbErrorType.unsupported,
  source: '$operation/Dart/Android',
);
