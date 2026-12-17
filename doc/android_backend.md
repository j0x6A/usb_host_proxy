# Android backend: a maintainer's guide

Start with the [public usage guide](../README.md). This document explains how an
operation crosses the Dart/Java boundary and who cleans up its resources.
The Android implementation supports management and information calls, bulk and
control transfers, and queued requests.

## Source map

| File | Responsibility |
| --- | --- |
| `lib/usb_host_proxy.dart` and its `lib/src/usb_*.dart` exports | Public classes, contracts, descriptor meanings, constants and placeholders. |
| `lib/src/android/android_usb.dart` | JNI references, Dart error translation, completion-to-Future conversion and event streams. |
| `lib/src/android/bindings.g.dart` | Generated Java bindings; do not edit by hand. |
| `android/src/main/java/dev/jx6A78/usb_host_proxy/UsbHostProxy.java` | Sessions, discovery, permissions, workers and native connection lifetime. |
| `android/src/main/java/dev/jx6A78/usb_host_proxy/UsbHostProxyPlugin.java` | Flutter Engine/Activity callbacks and intent-listener registration. |
| `tool/jnigen.dart` | Regenerates committed private bindings. |
| `android/src/test/java` | Robolectric backend/plugin tests with mocked USB objects. |
| `example/lib/main.dart`, `example/test` | Diagnostic screen and desktop Flutter tests. |
| `example/integration_test`, `example/android/app/src/jniTest` | Android transfer tests through public Dart APIs and JNI with mocked framework USB objects. |

For a descriptor read, follow `UsbDevice.getProductName()` to `_AndroidDevice`
and the generated getter to Java `Device.getProductName()`. Java checks the
shared lifetime, then reads the original Android descriptor. No worker or open
connection is needed for these getters.

Connection operations such as `claimInterface()` call Java through `_call`.
Java resolves descriptor views before `Connection.submit()`. The worker calls
Android and returns through `Completion`. `openDevice()` has a separate path
because invalidation can require cleanup of a late result before delivery.

## Platform routing

`UsbManager`, `UsbRequest` and the static `UsbDevice` name/ID helpers check
`Platform.isAndroid`. On Android, management and conversion calls go directly
to `AndroidUsb`, and `UsbRequest` uses the concrete `AndroidUsbRequest` adapter.
The public classes provide the existing fallback behavior on other platforms.

Obtaining `AndroidUsb.instance` does not bind JNI to an engine session. Its
nullable session reference has a lazy initializer, first read by a management
operation or event getter. Disposal clears the initialized reference; subsequent
operations fail without rebinding the ended isolate. Name/ID conversions do not
read that reference or install event listeners. Async entry points still report
initialization/validation failures through their returned futures.

## Objects and owners

| Object | What it retains | How its lifetime ends |
| --- | --- | --- |
| `Session` | Application context, receivers, workers, pending work and connections for one engine. | Engine restart/shutdown ends it permanently. |
| `Device` | A Java-owned descriptor holder with the owning session and shared `Lifetime`. | Detach/observed absence/session end clears all snapshots' descriptors and permanently invalidates them. |
| `Lifetime` | Immutable Android name/hash, an active flag and weak descriptor-holder registrations. | Ends before removal notification; it retains no USB descriptor after invalidation. |
| `Configuration`, `Interface`, `Endpoint` | A Java-owned reference to the original Android descriptor, sharing the device lifetime. | Removal/session end clears the reference, even if Dart retains the view. |
| `Connection` | One native connection; its name matches detach cleanup. | Close/detach/session end permanently blocks new native access. |
| `Request` | One initialized Android handle registered by identity on its connection. | Idle request close, failed publication or connection cleanup releases the handle. |
| `Transfer` | One queue attempt, its token, staging buffer and discard listener. | A wait receives the result or cleanup discards the submission. |
| `Permission` | The device's `Lifetime`, a plugin-created `PendingIntent` and one pending `Call`. | A reply, submission error, detach or session end cancels that `PendingIntent` and settles the call. |
| `Call` | A callback that a worker or cleanup may finish, at most once. | The callback is cleared before delivery, so late workers cannot deliver again. |

There is no private device identifier. The `devices` map keeps the latest
observed framework view and notification flag by name. `remember()` reuses a
wrapper if it holds the same Java reference; this saves an allocation and never
decides validity. New framework views inherit the name's notification flag
without updating old descriptor fields. Those views share a `Lifetime` that
represents ownership of resources during observed presence, not a hardware ID.
An observed removal ends it permanently; a later presence starts a new owner,
even if Android reuses the same name. Equality/hashing still follow Android's
name rules and do not authorize access through an invalidated view.

Enumeration checks the known device names and names from tracked connections.
Removing a name ends its lifetime and settles its pending permission requests.
Session disposal schedules every owned connection for
close. Removing the last device does not dispose the session, manager, workers
or receivers. If the USB service is unavailable, enumeration returns an empty
list and attach handling makes no device visible.

## Permission replies and open attempts

Each `requestPermission()` call submits a separate request to Android, even when
another request for the device is pending or the app already has access. Each
request has its own request code, `PendingIntent` and callback. The session-specific action and
request code route a reply to its caller regardless of reply order. For a
matching reply with the expected device name and an active lifetime, the
callback returns Android's `EXTRA_PERMISSION_GRANTED` decision.

A pending request cancelled by detach resolves false. Starting another request
with an invalidated view reports `UsbErrorType.state` in Dart. A decision
already completed by Java keeps its result even if Dart receives it after removal.
Use `hasPermission()` to query current access on a valid device view.

`requestPermissionWithPendingIntent()` passes a caller-owned `PendingIntent`
unchanged to Android. The existing worker checks device validity before
submission and settles the future when the framework call returns. Android
delivers the decision to the caller's intent. That intent stays outside the
plugin's permission-reply registry and cancellation.

An open worker checks the original device's `Lifetime` under the session monitor
before entering Android and again before publishing the connection. Detach
ends that lifetime even if a replacement already has the same name.
A worker not yet in Android fails before opening. A worker already in Android
closes any returned connection instead of publishing it. A cleanup failure is
reported to the waiting caller and logged. When Android returns null, Dart
reports an open failure with `UsbException.value` equal to zero.

Session shutdown settles callbacks immediately. An already-running open remains
responsible for closing its late result, even after its caller receives an error.
Permission requests and open attempts have no extra polling, timeout or retry.

## Concurrency and close

The session uses a cached worker pool for open, serial reads, permission
submission, interface/configuration calls, transfers and close.
Operations have no per-connection queues or FIFO promise. No worker waits for a
permission dialog.
Enumeration, permission checks, descriptor getters and FD/raw reads call JNI on
the caller's thread.

Three synchronization boundaries have separate jobs:

1. The `UsbHostProxy` class monitor protects the engine-to-session registry.
2. The session monitor protects lifecycle state, resource sets, pending callbacks
   and event bookkeeping. Worker connection operations run outside it.
3. A connection's `nativeLifetime` read/write lock prevents native close from
   freeing an object still in use. Ordinary calls take shared read access and may
   run concurrently; close alone needs exclusive write access.

An operation is **admitted** when it passes its final lifecycle check while
holding shared native access. Pending work can be rejected; admitted work must
return before native close proceeds.

Close sets the volatile `closing` flag under the session monitor before dispatch.
It wakes waiters for a reservation, and the close worker attempts to cancel
outstanding requests under shared access. The worker then waits for exclusive
access without holding the session monitor. It receives available completions,
calls native close once and clears the connection reference even if close throws.
Cancellation exceptions are carried into cleanup and reported to waiting close
callers.
It releases native access before connection bookkeeping and close callbacks.

Device removal and session disposal submit closes to the same worker pool.
Disposal shuts the pool down after submitting its closes, allowing accepted
tasks to finish. If a submission fails, Java logs the error, resets `closing`
and leaves the connection tracked with its native handle. An explicit close
also reports the error to its caller, who can retry while the worker pool
accepts tasks. A submission failure during removal or disposal can leave that
native handle open while other accepted closes proceed.

Connection workers briefly take the session monitor while holding shared native
access for validation. They release native access before delivering callbacks.
Code holding the session monitor must not wait for the lifetime lock: reversing
this order could deadlock.

USBFS releases interface claims when the last reference to the open file is
closed. A caller-owned duplicate FD can outlive the plugin's connection.
Admitted calls return from Android before close takes exclusive access. A
native call that does not return can prevent close from finishing. Concurrent
close callers share the pending result. Later close calls succeed after that
attempt finishes.

## Bulk and control transfers

`_prepareTransfer()` validates the Dart slice and allocates a Java
`byte[]` sized to that slice, or passes null for an absent buffer. Java derives
the length from that array and passes offset zero to Android. Bulk direction
comes from the endpoint. Control direction comes from bit 7 of `requestType`.
The staging array captures OUT data at submission. For IN, Dart copies back
the positive returned count before resolving the public future. Dart reports a
negative count as `UsbException` with the original number. Zero and short counts
pass through. A count outside the submitted IN slice violates the adapter's
buffer invariant and raises `StateError`.

`Connection.submit()` holds shared native access while Android runs. The Java
worker retains the staging array even if session shutdown has already failed
the Dart future and Dart has released its JNI reference. A result already
completed by Java remains deliverable across detach.

The plugin forwards Android timeouts and uses the platform's size rules.
AOSP limits the bulk length to 16,384 bytes for applications targeting below
API 28, even when running on newer Android. See the
[AOSP bulk implementation](https://github.com/aosp-mirror/platform_frameworks_base/blob/android-16.0.0_r1/core/java/android/hardware/usb/UsbDeviceConnection.java#L312).

## Queued bulk and interrupt requests

`UsbRequest` keeps the Dart object and its client data. Each successful binding
creates one framework request owned by its Java `Connection`. The registry maps
framework requests by object identity. Its monitor protects registry membership,
the unreceived count and native receiver reservations. Under shared native
access, a request monitor protects its active transfer and excludes
queue/cancel/release transitions. The queue operation checks the connection
again under this request monitor so cancellation can account for work already
in flight. Framework `requestWait` runs under shared native access outside
these monitors.

Java uses `ByteBuffer.wrap` on the same exact-sized staging `byte[]` used by the
transfer bridge. Android may allocate and copy through a temporary direct
buffer. Java reads `position()` after completion and retains the array for the
result. Dart copies the positive IN prefix before delivering the wait future
and reports the position as returned by the framework, including zero on a
completion whose buffer position stayed unchanged.

Dart registers a token and its destination before JNI submission. A Java
completion carries that token and the length and bytes from that submission.
The Java request becomes available after the framework wait receives the
completion. That can precede delivery in Dart. The token survives a new binding
on the same Dart object and can be delivered before the queue acknowledgement.
Java sends `requestDiscarded(token)` for rejected or abandoned submissions,
including when session disposal has already settled a wait callback before the
worker can publish its result. A success already posted to Dart keeps its
destination until Dart handles it. This internal event does not depend on
listeners to the device streams.

Each native receiver needs a reservation. Java waits on the connection monitor
when every outstanding transfer is reserved or the queue is empty. Accepted
submissions, released reservations and connection shutdown notify waiters.
`timeout: 0` checks for a reservation once and calls `requestWait(0)` once if
admitted. An indefinite waiter calls Android's unparameterized `requestWait()`
after admission. A positive timeout uses one monotonic budget across Java
admission and the single native call. The remaining `long` value goes directly
to Android, which defines its native timeout behavior. Dart translates Java's
`TimeoutException` to `UsbErrorType.timeout` and a native null to a wait error
with `value: 0`. Android owns transfer queueing and the completion stream.

An unbound request or released handle returns false from `cancel()`.
`Request.cancel()` captures the volatile `pending` transfer before dispatch.
Under the request monitor, the worker compares that reference with the current
one. If a wait has consumed transfer A and the caller has queued B on the
same handle, A's delayed cancel returns false without calling Android.
For an unchanged binding and transfer, the framework supplies the result.
Connection shutdown uses `cancelPending()` to cancel whatever is pending
when cleanup acquires the monitor.

The plugin rejects closing or reinitializing a request while its transfer is still
pending in Java, including after successful cancellation. Closing an idle
binding frees the old handle before a new initialization. If the session has
ended while an idle handle is still present, request close reports `UsbErrorType.state`.
When framework initialization returns false, Java releases the rejected handle
and sends null. Dart reports the framework's false result with `value: 0` and
exposes no endpoint for that binding. A Java exception while closing the old
binding during reinitialization identifies `UsbHostProxy.Request.close`.
AOSP assigns `mEndpoint` before the native call, so the Java getter can behave differently.
[AOSP initialization](https://android.googlesource.com/platform/frameworks/base/+/refs/heads/main/core/java/android/hardware/usb/UsbRequest.java#102)

On connection close, detach or session disposal, Java stops admitting new
receivers and wakes waiters for reservations. The worker attempts to cancel
outstanding requests before awaiting exclusive access, so Android can wake the
native receivers. With exclusive access, the worker receives available leftover
completions via `requestWait(0)` and discards them to release their Dart
destinations. If Android leaves requests unreceived, their structures are freed
only after the native connection closes successfully. The framework's own
global JNI reference from queue can survive when Android never returns a
completion. The plugin clears its references and records this case. A completion
received by a public wait before that cleanup keeps its independent result.
[AOSP request JNI](https://github.com/aosp-mirror/platform_frameworks_base/blob/android-16.0.0_r1/core/jni/android_hardware_UsbRequest.cpp#L169-L222)

## JNI references and errors

Dart retains JNI references to Java views, not to the original Android
configuration/interface/endpoint objects. Java keeps each original descriptor in
a private holder, weakly registered with its device's `Lifetime`. Removal or
session disposal clears every live holder, independently of Dart subscribers.
Views no longer held by Dart can be collected without accumulating until unplug.

Getters that access framework descriptors check validity in Java. A
getter already admitted can finish with a local reference after removal. A child
view created from such a late result registers no descriptor if its lifetime has
ended. Saved views therefore cannot revive a disconnected device.

The retained JNI references may stay until Dart GC. After Java cleanup they point
to inert views. The device's name, equality and hash remain usable. Descriptor
getters report `UsbErrorType.state` in Dart.
`toString()` uses the framework representation while the descriptor is live
and an unavailable summary after invalidation.
Native connection close is owned by Java and is independent of JNI finalization.
The Dart adapter forwards explicit public `close()` calls and awaits Java's
completion callback. Java initiates cleanup on detach and session disposal.

`Session.eventDevice()` decides whether a queued JNI event is still deliverable.
Enumeration marks a lifetime as exposed; an accepted attach delivery does the
same. Java rejects an old detach only after a newer same-name lifetime has been
exposed. Discovering a replacement whose attach has not yet reached Dart does
not suppress the removal of the old view. Dart forwards Java's result without a
name registry, validity flags or event filtering of its own.

Callbacks decode the result already completed by Java. For a non-null Open
result, Dart asks `Connection.checkResult()`
to validate adoption in Java. A result invalidated before delivery fails without
reviving the native connection; Java is already responsible for its cleanup.

`deviceDetached` signals invalidation/start of cleanup, not completion of native
close. Caller-held Dart objects and copied FD integers/descriptor bytes cannot
be erased by the library. No polling is introduced: removal is observed through
Android events or the next enumeration.

`_call` supplies a nonblocking asynchronous JNIgen listener. Java retains the
proxy while work is pending, so Dart releases its temporary proxy reference after
submission. A result kept beyond a callback must retain its own reference before
the incoming callback argument is released.

JNI surfaces Java exceptions as `JThrowable`. For worker failures, `_call`
rethrows the original `Throwable` on the calling JNI thread and releases the
callback argument after delivery. Dart uses JNI subtype checks to classify known
throwables. `source` names the concrete Java class, and includes the JNI entry
point for operations with distinct native steps, such as validating an open
result or closing a request before rebinding. `message` contains the Java stack
trace with causes and suppressed exceptions. Dart releases each JNI exception
reference it translates. Unexpected throwables propagate as `JThrowable`.
`Call.finish()` clears the callback before invoking it. It returns false if
another path already settled the call or the listener throws a
`RuntimeException`. A successful return only confirms the Java invocation.
The asynchronous JNI proxy provides no acknowledgement that Dart received or
decoded the result.

When `finish()` returns false, the owner cleans up the unpublished result.

- `Session.open()` schedules the registered connection's normal `close(null)`.
- For a newly initialized `Request`, the worker in `Connection.submit()`
  reacquires the `nativeLifetime` read lock outside the session monitor and
  calls `closeIdle()`. This removes the handle from the registry even if
  framework close throws. If exclusive connection cleanup already released
  the handle, the second release is harmless.
- For a `RequestResult`, the worker discards the specific transfer so Dart can
  release its destination without disturbing a subsequent submission.

The Java tests simulate throwing callbacks and hold the cancellation worker
until the same handle has accepted a second transfer. These cases exercise
the Java ownership rules independently of JNI delivery.

## Engine and Activity lifecycle

The root Dart isolate binds through Flutter's `engineId` and installs one event
listener. Managers share that binding; additional Dart isolates are unsupported.
Headless engines retain discovery and broadcast handling without an Activity.

| Callback/delivery | Effect |
| --- | --- |
| Engine attach | Register a session using application context; the session does not retain an Activity. |
| Stored Activity intent | Check live presence silently. Before the session installs its listener, consume the startup attach. With an installed listener, a later runtime attach remains eligible for delivery. |
| `onNewIntent()` or USB attach broadcast | Share name-based notification state; notify once until removal. |
| USB detach | End the device lifetime, cancel pending work and schedule close, then notify if the name was known. Do not ignore detach merely because the name is present again. |
| Activity detach/configuration change | Remove the exact old listener; preserve session resources. |
| Engine restart | End the old session, register a new one and treat the stored Activity intent as initial state; retain Activity registration. |
| Engine/plugin shutdown | Remove listeners, unregister receivers, fail pending calls and schedule close before worker shutdown. |

`handleActivityIntent()` returning true means a readable USB attach payload was
recognized, not that a device was found or an event emitted. Unrelated actions
and unreadable/missing payloads are not handled. A saved intent cannot restore a
device absent from Android's list.

## Configuration and binding generation

The library sets `minSdk = 28`, `compileSdk = 36` and Java 17 source/bytecode
compatibility. The example also sets minimum API 28; compile/target SDK values
come from Flutter. Consuming applications choose their own target SDK.

Android sources are Java; Gradle files remain Kotlin DSL. The example resolves
KGP tooling 2.4.0 with `apply false` for Flutter's version validation. Its
`android.newDsl=false` and `android.builtInKotlin=false` settings preserve current
toolchain compatibility. Their deprecation warnings require a future toolchain
migration, not a change of source language.

The Android example pairs AGP 9.1.0 with Gradle 9.3.1. AGP requires JDK 17 or
later, subject to the Gradle release's JVM support.
[AGP 9.1 requirements](https://developer.android.com/build/releases/agp-9-1-0-release-notes),
[Gradle Java compatibility](https://docs.gradle.org/9.3.1/userguide/compatibility.html)

The committed bindings use JNIgen 1.0.1. The development dependency pins that
version so a fresh checkout uses the same generator. Regenerate after changing
the Java surface or exported comments, using Android SDK Platform 36.

```sh
flutter pub get
dart run tool/jnigen.dart /path/to/Android/Sdk
```

The SDK directory can instead come from `ANDROID_SDK_ROOT`.
`JNIGEN_SUMMARIZER` optionally selects a prebuilt ApiSummarizer command. `jni` is
the runtime dependency; `jnigen` is a development tool. Constructors and Parcelable
members are deliberately excluded by the generator configuration.

Test commands and limits: [main README](../README.md#tests-and-verification-limits).
