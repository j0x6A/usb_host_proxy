import 'dart:async';
import 'dart:io';

import 'package:jni/jni.dart' show JObject;

import 'android/android_usb.dart';
import 'usb_device.dart';
import 'usb_device_connection.dart';
import 'usb_exception.dart';
import 'windows/windows_usb.dart';

// Preserve Android's public constant names.
// ignore_for_file: constant_identifier_names

/// USB host discovery, permissions, connections, and device lifecycle events.
///
/// Android uses JNI references to the original framework objects. Windows x64
/// uses Dart FFI with the native Windows USB APIs.
///
/// Managers in the engine's root Dart isolate share one session. On Windows,
/// the first discovery, name/ID lookup, open or device event subscription
/// starts binding. Creating another manager in that isolate cannot retry a
/// failed binding or replace an ended session.
class UsbManager {
  /// Creates a manager without enumerating or opening devices.
  UsbManager();

  /// Android's host device attachment action identifier.
  static const String ACTION_USB_DEVICE_ATTACHED =
      'android.hardware.usb.action.USB_DEVICE_ATTACHED';

  /// Android's host device detachment action identifier.
  static const String ACTION_USB_DEVICE_DETACHED =
      'android.hardware.usb.action.USB_DEVICE_DETACHED';

  /// Android's device extra key; retained for API correspondence.
  static const String EXTRA_DEVICE = 'device';

  /// Android's permission reply extra key; retained for API correspondence.
  static const String EXTRA_PERMISSION_GRANTED = 'permission';

  /// Stream of newly attached devices.
  ///
  /// Broadcast stream without replay. Use [getDeviceList] for initial state.
  /// On Android, runtime Activity intents and broadcasts share attachment
  /// deduplication. Stored Activity intents are treated as silent initial state.
  /// Windows attach events report observed transitions. An attachment may be
  /// invalidated by the time a listener receives its event.
  /// The stream closes when Dart receives notification that the session ended.
  Stream<UsbDevice> get deviceAttached {
    if (Platform.isAndroid) return AndroidUsb.instance.deviceAttached;
    if (Platform.isWindows) return WindowsUsb.instance.deviceAttached;
    return const Stream.empty();
  }

  /// Stream of device views for names removed from the observed device list.
  ///
  /// Device views and all their descendants are invalidated before notification.
  /// Android cleanup may still be finishing admitted calls when the event is
  /// published. Windows publishes the event after closing native handles.
  /// The payload refers to an inert native view. Its name, equality and hash
  /// remain usable.
  /// Cleanup does not require a subscriber. The manager remains usable when the
  /// device list becomes empty.
  /// Before Dart adds an event to the stream, Android drops a queued detach if
  /// enumeration or an attach event has already exposed a newer same-name view.
  /// A subscription can still deliver a detach buffered before that exposure.
  /// The stream follows the same session lifetime as [deviceAttached].
  Stream<UsbDevice> get deviceDetached {
    if (Platform.isAndroid) return AndroidUsb.instance.deviceDetached;
    if (Platform.isWindows) return WindowsUsb.instance.deviceDetached;
    return const Stream.empty();
  }

  /// Returns devices keyed by the name returned by [UsbDevice.getDeviceName].
  ///
  /// Does not open devices or request permission. Enumeration can report detach
  /// for a previously known device that is now absent, but does not emit attach
  /// for every listed device. Returns views of native descriptors. Observed
  /// removal or session termination permanently invalidates those views.
  /// Android adapter equality and hashing follow the device name, independently
  /// of wrapper identity.
  ///
  /// On Android the enumeration itself is synchronous JNI work and returns an
  /// empty map if the USB service is unavailable. Windows discovers devices
  /// independently of their function drivers. Its list reflects attachments
  /// that were valid when native code published the reply.
  Future<Map<String, UsbDevice>> getDeviceList() async {
    if (Platform.isAndroid) return AndroidUsb.instance.getDeviceList();
    if (Platform.isWindows) return WindowsUsb.instance.getDeviceList();
    return <String, UsbDevice>{};
  }

  /// Whether the application currently has permission to access [device].
  ///
  /// Android's result is returned for a still-valid descriptor view. Objects
  /// from another engine or implementation are rejected. The framework check runs
  /// synchronously despite this method returning a Future. Invalidated views
  /// report [UsbErrorType.state]. Windows reports access at claim time and this
  /// method reports [UsbErrorType.unsupported].
  Future<bool> hasPermission(UsbDevice device) async {
    if (Platform.isAndroid) return AndroidUsb.instance.hasPermission(device);
    if (Platform.isWindows) unsupportedWindowsFeature('UsbManager.hasPermission');
    return false;
  }

  /// Requests access and waits for Android's decision for this request.
  ///
  /// Each call requests permission independently from Android, including when
  /// the app already has access. Denial or observed detach while waiting returns
  /// false. Session termination completes pending requests with an error.
  /// Requests have no timeout.
  /// Another engine's device or a foreign implementation fails before native access.
  /// Starting a new request with an invalidated device reports [UsbErrorType.state].
  /// A decision already completed by Java is preserved despite delayed delivery.
  /// Use [hasPermission] to check current access.
  /// On Windows, reports [UsbErrorType.unsupported].
  Future<bool> requestPermission(UsbDevice device) async {
    if (Platform.isAndroid) {
      return AndroidUsb.instance.requestPermission(device);
    }
    if (Platform.isWindows) {
      unsupportedWindowsFeature('UsbManager.requestPermission');
    }
    return false;
  }

  /// Submits an Android USB permission request using the caller's PendingIntent.
  ///
  /// [pendingIntent] must reference an `android.app.PendingIntent`. Android
  /// delivers the decision to that intent. This future completes when the
  /// framework call returns. The caller owns the intent and its JNI
  /// reference. The plugin does not cancel the intent or receive its reply.
  /// A different Java object reports [UsbErrorType.argument]. An invalidated
  /// device or a session ending during submission can report [UsbErrorType.state].
  /// This operation requires Android.
  Future<void> requestPermissionWithPendingIntent(
    UsbDevice device,
    JObject pendingIntent,
  ) async {
    if (Platform.isAndroid) {
      return AndroidUsb.instance.requestPermissionWithPendingIntent(
        device,
        pendingIntent,
      );
    }
    const operation = 'UsbManager.requestPermissionWithPendingIntent';
    if (Platform.isWindows) unsupportedWindowsFeature(operation);
    throw const UsbException(
      'USB permission requests require Android',
      type: UsbErrorType.unsupported,
      source: '$operation/Dart',
    );
  }

  /// Opens [device], throwing [UsbException] on open failure.
  ///
  /// Does not request permission implicitly. An invalidated view reports
  /// [UsbErrorType.state]. A foreign implementation reports [UsbErrorType.argument].
  /// On Android, observed detach invalidates pending opens and closes any late
  /// native connection. Windows validates the attachment when creating an
  /// independent logical connection. Native function access starts with
  /// `claimInterface()`. Session termination fails pending opens.
  Future<UsbDeviceConnection> openDevice(UsbDevice device) async {
    if (Platform.isAndroid) return AndroidUsb.instance.openDevice(device);
    if (Platform.isWindows) return WindowsUsb.instance.openDevice(device);
    throw const UsbException(
      'USB device opening requires a supported platform',
      type: UsbErrorType.unsupported,
      source: 'UsbManager.openDevice/Dart',
    );
  }
}
