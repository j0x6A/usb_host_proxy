import 'dart:ffi';
import 'dart:io';

import 'package:flutter_test/flutter_test.dart';

const windowsFixtureDeviceName = r'\\?\usb#physical';
const windowsFixtureUnavailableName = r'\\?\usb#no-snapshot';

bool get windowsFixtureEnabled =>
    Platform.isWindows &&
    Platform.environment['USB_HOST_PROXY_FFI_TEST'] == 'true';

enum WindowsReadMode { inlineResult, pending, refused, failedCompletion }
enum WindowsPipeOperation { reset, abort, flush }

/// Controls compiled only into the integration fixture DLL.
final class WindowsUsbFixture {
  final _library = DynamicLibrary.open('usb_host_proxy_plugin.dll');

  late final _submit = _library
      .lookupFunction<
        Int64 Function(Uint64, Int64, Int32, Int64, Int64, Int32, Int32),
        int Function(int, int, int, int, int, int, int)
      >('usb_host_proxy_submit');

  // The export looks up the session before validating the operation. Open (9)
  // is synchronous, so Submit rejects it before checking the session's state.
  // This distinguishes a stopped session from one removed by usb_host_proxy_end.
  bool sessionRegistered(int id) {
    final status = _submit(id, 0, 9, 0, 0, 0, 0);
    return switch (status) {
      1 => false, // No registry entry.
      6 => true, // Session found, operation rejected.
      _ => throw StateError('Unexpected session probe status $status'),
    };
  }

  late final _usePipe = _library
      .lookupFunction<Void Function(Bool), void Function(bool)>(
        'usb_host_proxy_test_use_pipe',
      );
  late final _readMode = _library
      .lookupFunction<Void Function(Int32), void Function(int)>(
        'usb_host_proxy_test_read_mode',
      );
  late final _completeRead = _library
      .lookupFunction<Void Function(Uint8), void Function(int)>(
        'usb_host_proxy_test_complete_read',
      );
  late final _devicePresent = _library
      .lookupFunction<Void Function(Bool), void Function(bool)>(
        'usb_host_proxy_test_device_present',
      );
  late final _outTransfers = _library
      .lookupFunction<Int32 Function(), int Function()>(
        'usb_host_proxy_test_out_transfers',
      );
  late final _waitRegistrations = _library
      .lookupFunction<Int32 Function(), int Function()>(
        'usb_host_proxy_test_wait_registrations',
      );
  late final _takePipeCall = _library
      .lookupFunction<
        Bool Function(Int32, Int32, Uint8),
        bool Function(int, int, int)
      >('usb_host_proxy_test_take_pipe_call');

  int get outTransfers => _outTransfers();

  int get waitRegistrations => _waitRegistrations();

  Future<void> waitForRegistrations(int count, Duration timeout) async {
    final elapsed = Stopwatch()..start();
    while (waitRegistrations < count) {
      if (elapsed.elapsed >= timeout) {
        fail(
          'Expected $count native wait registrations, saw $waitRegistrations',
        );
      }
      await Future<void>.delayed(const Duration(milliseconds: 10));
    }
  }

  bool takePipeCall(WindowsPipeOperation operation, int intf, int address) =>
      _takePipeCall(operation.index, intf, address);

  /// Selects a named pipe for the next claim. Close the connection before
  /// releasing the server.
  void usePipe() {
    _usePipe(true);
    addTearDown(releasePipe);
  }

  void releasePipe() => _usePipe(false);

  void setReadMode(WindowsReadMode mode) => _readMode(mode.index);

  void completeRead(int byte) => _completeRead(byte);

  void setDevicePresent(bool present) => _devicePresent(present);
}
