import 'dart:io';
import 'dart:typed_data';

import 'android/android_usb.dart';
import 'usb_device_connection.dart';
import 'usb_endpoint.dart';
import 'usb_exception.dart';
import 'windows/windows_usb.dart';

/// A reusable asynchronous request for a bulk or interrupt endpoint.
///
/// Queued requests use Android's USB host API or a claimed WinUSB pipe on
/// Windows.
///
/// After [queue] succeeds, wait for [UsbDeviceConnection.requestWait] to return
/// this request before queueing it again, reinitializing or closing it. Closing
/// the connection can also discard an outstanding transfer. Earlier calls can
/// report [UsbErrorType.state]. Android can make the request available after its
/// native wait has received the completion, before Dart delivers it. Windows
/// keeps it busy until Dart handles the completion or discards it.
class UsbRequest {
  /// Creates an uninitialized request, matching Android's public constructor.
  UsbRequest();

  late final _android = Platform.isAndroid ? AndroidUsbRequest(this) : null;
  late final _windows = Platform.isWindows ? WindowsUsbRequest(this) : null;
  Object? _clientData;

  /// Byte count of the most recently delivered completion for this object.
  ///
  /// Null until the first completion. A detected transfer failure throws
  /// [UsbException]. Read the result when [UsbDeviceConnection.requestWait]
  /// returns this request. Android reports the byte count exposed by the framework.
  int? get transferredLength =>
      _windows?.transferredLength ?? _android?.transferredLength;

  /// Returns the caller's context data.
  Object? getClientData() => _clientData;

  /// Sets the caller's context data.
  ///
  /// On Android and Windows this stays in Dart and survives initialization and
  /// close.
  void setClientData(Object? data) {
    if (Platform.isAndroid || Platform.isWindows) _clientData = data;
  }

  /// Returns the endpoint associated with this request.
  ///
  /// The plugin returns null when there is no successful live binding, including
  /// after Android declines initialization.
  UsbEndpoint? getEndpoint() => _windows?.getEndpoint() ?? _android?.getEndpoint();

  /// Initializes this request for [endpoint] on [connection].
  ///
  /// Rebinding an idle request releases the old handle first. If Android
  /// declines initialization, the request remains unbound. A failed attempt to
  /// rebind a busy request leaves the binding intact.
  /// On Windows, the endpoint's interface must be claimed before [queue].
  Future<void> initialize(
    UsbDeviceConnection connection,
    UsbEndpoint endpoint,
  ) async {
    final windows = _windows;
    return windows == null
        ? _requireAndroid('UsbRequest.initialize').initialize(
            connection,
            endpoint,
          )
        : windows.initialize(connection, endpoint);
  }

  /// Queues the specified buffer slice; the future reports acceptance only.
  ///
  /// [offset] is relative to [buffer]; omitted [length] denotes its remainder.
  ///
  /// OUT snapshots the slice at submission. A nonempty IN slice must be writable
  /// and remains reserved until the transfer is delivered or discarded on close.
  /// A null buffer requests a zero-length transfer. Receive completion through
  /// [UsbDeviceConnection.requestWait].
  Future<void> queue(Uint8List? buffer, {int offset = 0, int? length}) async {
    final windows = _windows;
    return windows == null
        ? _requireAndroid('UsbRequest.queue').queue(
            buffer,
            offset: offset,
            length: length,
          )
        : windows.queue(buffer, offset: offset, length: length);
  }

  /// Requests cancellation of a queued operation.
  ///
  /// An unbound request or a released handle returns false. Android returns
  /// false if the pending transfer changes before the cancellation worker
  /// runs. Otherwise it returns the framework's decision. Windows returns
  /// false when no I/O remains and throws [UsbException] for other failures.
  /// Use [UsbDeviceConnection.requestWait] to receive a canceled transfer,
  /// or close the connection to discard it.
  Future<bool> cancel() async =>
      _windows?.cancel() ?? _requireAndroid('UsbRequest.cancel').cancel();

  /// Releases request resources.
  ///
  /// Closing a busy request fails, including after [cancel]. Receive the
  /// completion before retrying, or close the whole connection.
  /// Closing an unbound or already closed request succeeds.
  Future<void> close() async {
    await (_windows?.close() ?? _android?.close());
  }

  AndroidUsbRequest _requireAndroid(String operation) {
    return _android ??
        (throw UsbException(
          'USB request transport is not implemented',
          type: UsbErrorType.unsupported,
          source: '$operation/Dart',
        ));
  }
}
