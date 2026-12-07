// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle-reprl --allow-natives-syntax --expose-gc
// Flags: --logfile=- --log-timer-events

// JS_BUNDLE_SCRIPT
// Part 1: Schedule a GC interrupt at the end of the script so it is not
// consumed during V8.Execute and must be drained in ResetIsolateStateForReprl.
// CHECK: timer-event-start,V8.Execute,
// CHECK-NOT: timer-event-start,V8.GC.Event.MainThread.Full.Finalize.
// CHECK: timer-event-end,V8.Execute,
// CHECK-NOT: timer-event-start,V8.Execute,
// CHECK: timer-event-start,V8.GC.Event.MainThread.Full.Finalize.
%ScheduleGCInStackCheck();

// JS_BUNDLE_SCRIPT
// Part 2: Empty script (no allocations) so no GC should run during V8.Execute.
// CHECK: timer-event-start,V8.Execute,
// CHECK-NOT: timer-event-start,V8.GC.Event.MainThread.Full.Finalize.
// CHECK: timer-event-end,V8.Execute,
;

// JS_BUNDLE_SCRIPT
// Part 3: Schedule a GC interrupt and abort execution with
// %TerminateExecution(). Shell::ExecuteSource re-requests TERMINATE_EXECUTION,
// leaving both TERMINATE_EXECUTION and API_INTERRUPT pending entering
// ResetIsolateStateForReprl.
// CHECK: timer-event-start,V8.Execute,
// CHECK-NOT: timer-event-start,V8.GC.Event.MainThread.Full.Finalize.
// CHECK: timer-event-end,V8.Execute,
// CHECK-NOT: timer-event-start,V8.Execute,
// CHECK: timer-event-start,V8.GC.Event.MainThread.Full.Finalize.
%ScheduleGCInStackCheck();
%TerminateExecution();

// JS_BUNDLE_SCRIPT
// Part 4: Empty script verifying the scheduled GC from Part 3 did not leak.
// CHECK: timer-event-start,V8.Execute,
// CHECK-NOT: timer-event-start,V8.GC.Event.MainThread.Full.Finalize.
// CHECK: timer-event-end,V8.Execute,
;

// JS_BUNDLE_SCRIPT
// Part 5: Verify %ScheduleBreak() left pending across REPRL reset is drained
// cleanly after the debug delegate is cleared.
// CHECK: timer-event-start,V8.Execute,
// CHECK: timer-event-end,V8.Execute,
d8.debugger.enable();
%ScheduleBreak();

// JS_BUNDLE_SCRIPT
// Part 6: Run a loop with stack checks and verify execution completes normally.
// CHECK: timer-event-start,V8.Execute,
// CHECK: part 6
// CHECK: timer-event-end,V8.Execute,
for (let i = 0; i < 10; i++) {}
print("part 6");
