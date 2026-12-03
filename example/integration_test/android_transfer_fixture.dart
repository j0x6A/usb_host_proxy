import 'dart:ui';

import 'package:flutter_test/flutter_test.dart';
import 'package:jni/jni.dart';
import 'package:usb_host_proxy/usb_host_proxy.dart';

const androidFixtureDeadline = Duration(seconds: 5);

final class AndroidTransferFixture {
  AndroidTransferFixture() {
    addTearDown(_type.release);
    _type.staticMethodId('install', '(J)V').call(_type, jvoid.type, [
      _engineId,
    ]);
    addTearDown(dispose);
  }

  final _type = JClass.forName('dev.jx6A78.usb_host_proxy.TransferFixture');
  final _engineId = PlatformDispatcher.instance.engineId!;

  void action(String name) =>
      _type.staticMethodId(name, '()V').call(_type, jvoid.type, []);

  int count(String name) =>
      _type.staticMethodId(name, '()I').call(_type, jint.type, []);

  int get lastTimedWaitTimeout => _type
      .staticMethodId('lastTimedWaitTimeout', '()J')
      .call(_type, jlong.type, []);

  JObject permissionIntent() => _type
      .staticMethodId('permissionIntent', '()Landroid/app/PendingIntent;')
      .call(_type, JObject.type, []);

  void verifyPermissionSubmission(JObject intent) => _type
      .staticMethodId(
        'verifyPermissionSubmission',
        '(Landroid/app/PendingIntent;)V',
      )
      .call(_type, jvoid.type, [intent]);

  void dispose() => _type.staticMethodId('dispose', '(J)V').call(
    _type,
    jvoid.type,
    [_engineId],
  );

  Future<void> waitForBulkEntry() async {
    final method = _type.staticMethodId('transferEntered', '()Z');
    final elapsed = Stopwatch()..start();
    while (!method.call(_type, jboolean.type, [])) {
      if (elapsed.elapsed >= androidFixtureDeadline) {
        fail('Bulk transfer did not reach Android');
      }
      await Future<void>.delayed(const Duration(milliseconds: 10));
    }
  }
}

TypeMatcher<UsbException> androidError(String className) => isA<UsbException>()
    .having((error) => error.source, 'source', endsWith('/$className'))
    .having((error) => error.type, 'type', switch (className) {
      'java.lang.IllegalArgumentException' || 'java.lang.NumberFormatException' =>
        UsbErrorType.argument,
      'java.lang.IllegalStateException' => UsbErrorType.state,
      'java.util.concurrent.TimeoutException' => UsbErrorType.timeout,
      _ => UsbErrorType.other,
    })
    .having((error) => error.value, 'value', 0);

Future<void> expectAndroidError(
  Future<void> operation,
  String className, {
  String? message,
  String? javaFrame,
  String? cause,
}) async {
  var matcher = androidError(className);
  for (final detail in [message, javaFrame, cause].whereType<String>()) {
    matcher = matcher.having((error) => error.message, 'message', contains(detail));
  }
  await expectLater(operation, throwsA(matcher));
}
