import 'dart:io';
import 'dart:typed_data';

import 'android/android_usb.dart';
import 'usb_device_connection.dart';
import 'usb_endpoint.dart';
import 'windows/windows_usb.dart';

/// A reusable asynchronous request for a bulk or interrupt endpoint.
///
/// Queued requests use Android's USB host API or a claimed WinUSB pipe on
/// Windows.
///
/// After [queue] succeeds, wait for [UsbDeviceConnection.requestWait] to return
/// this request before queueing it again, reinitializing or closing it. Closing
/// the connection can also discard an outstanding transfer. Earlier calls can
/// fail with Java's `IllegalStateException` as `JThrowable` on Android and
/// [StateError] on Windows. Android can make the request available after its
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
  /// Null until the first completion. On Windows, a failed or canceled
  /// transfer also has a null count. Read it when
  /// [UsbDeviceConnection.requestWait] returns this request.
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
  /// after Android returns false from initialization.
  UsbEndpoint? getEndpoint() => _windows?.getEndpoint() ?? _android?.getEndpoint();

  /// Initializes this request for [endpoint] on [connection].
  ///
  /// Rebinding an idle request releases the old handle first. A false result
  /// leaves the request unbound. A failed attempt to rebind a busy request
  /// leaves the binding intact.
  /// On Windows, the endpoint's interface must be claimed before [queue].
  Future<bool> initialize(
    UsbDeviceConnection connection,
    UsbEndpoint endpoint,
  ) async {
    final windows = _windows;
    return windows == null
        ? _requireAndroid().initialize(connection, endpoint)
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
  Future<bool> queue(Uint8List? buffer, {int offset = 0, int? length}) async {
    final windows = _windows;
    return windows == null
        ? _requireAndroid().queue(buffer, offset: offset, length: length)
        : windows.queue(buffer, offset: offset, length: length);
  }

  /// Requests cancellation of a queued operation; returns native acceptance.
  ///
  /// An unbound request or a released handle returns false. On Windows, this
  /// also returns false if the current submission has already completed.
  /// Use [UsbDeviceConnection.requestWait] to receive a canceled transfer,
  /// or close the connection to discard it.
  Future<bool> cancel() async => _windows?.cancel() ?? _requireAndroid().cancel();

  /// Releases request resources.
  ///
  /// Closing a busy request fails, including after [cancel]. Receive the
  /// completion before retrying, or close the whole connection.
  /// Closing an unbound or already closed request succeeds.
  Future<void> close() async {
    await (_windows?.close() ?? _android?.close());
  }

  AndroidUsbRequest _requireAndroid() {
    return _android ??
        (throw UnsupportedError('USB request transport is not implemented'));
  }
}
