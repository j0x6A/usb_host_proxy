import 'dart:ui';

import 'package:flutter_test/flutter_test.dart';
import 'package:jni/jni.dart';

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

Matcher javaError(String className) => isA<JThrowable>().having(
  (error) => JClass.forName(className).use(error.isInstanceOf),
  'Java class',
  isTrue,
);

Future<void> expectJavaError(
  Future<void> operation,
  String className, {
  String? message,
  String? javaFrame,
  String? cause,
}) async {
  try {
    await operation;
    fail('Expected $className');
  } on JThrowable catch (error) {
    try {
      expect(error, javaError(className));
      if (message != null) expect(error.message, contains(message));
      if (javaFrame != null) expect(error.javaStackTrace, contains(javaFrame));
      if (cause != null) {
        JClass.forName('java.lang.Throwable').use((type) {
          final originalCause = type
              .instanceMethodId('getCause', '()Ljava/lang/Throwable;')
              .callNullable(error, JObject.type, []);
          originalCause.use((value) {
            expect(value?.toString(), contains(cause));
          });
        });
      }
    } finally {
      error.release();
    }
  }
}
