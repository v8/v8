// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --expose-gc --bytecode-old-time=0

if (!%IsConcurrentRecompilationSupported() || isNeverOptimize()) {
  quit();
}

const kStartPoint = 'ConcurrentConcatenateStrings';
const kPausePoint = 'NewConsString';
const kTimeoutMs = 5000;

function caller(mode) {
  // Non-literal operands avoid parser folding so background compilation pauses
  // at ConcurrentConcatenateStrings before inlining `outer`.
  const left = 'hello_';
  const right = 'world_';
  const concat = left + right;
  function outer() {
    return (function inner(a, b) {
      if (a < 0) {
        // Multi-segment inferred name triggers NewConsString while finalizing
        // `inner`, after `outer`'s bytecode is installed and while `inner`'s
        // fresh SFI still holds Builtin::kCompileLazy.
        a.longPropertyPrefix.longPropertySuffix = function() {};
      }
      return a + b;
    });
  }
  if (mode === 1) return outer()(1, 2) + (concat.length - 12);
  if (mode === 2) return outer;
  return concat.length;
}

const targetIsMaglev = willBeMaglevved(caller);
if (targetIsMaglev ? !%IsMaglevEnabled() : !%IsTurbofanEnabled()) {
  quit();
}

function warmUp() {
  assertEquals(3, caller(1));
  assertEquals(3, caller(1));
  // Tier up `outer` without %PrepareFunctionForOptimization so its
  // FeedbackVector survives GC while its BytecodeArray can still be flushed.
  const outer = caller(2);
  for (let i = 0; i < 5; i++) {
    if (%ActiveTierIsMaglev(outer) || %ActiveTierIsTurbofan(outer)) break;
    %ExhaustInterruptBudget(outer);
    outer();
    %WaitForBackgroundOptimization();
  }
}
%NeverOptimizeFunction(warmUp);

function scrubStack(depth) {
  return depth <= 0 ? 0 : (scrubStack(depth - 1) ^ depth);
}
%NeverOptimizeFunction(scrubStack);

function workerMain() {
  onmessage = function({data: msg}) {
    const ctrl = new Int32Array(msg.sab);
    %BlockAt(msg.donePoint, msg.timeoutMs);
    %BlockAt(msg.pausePoint, msg.timeoutMs);
    Atomics.store(ctrl, 0, 1);
    Atomics.notify(ctrl, 0);

    if (%WaitUntilBlocked(msg.pausePoint, msg.timeoutMs)) {
      Atomics.store(ctrl, 0, 2);
      %Resume(msg.startPoint);
      %WaitUntilBlocked(msg.donePoint, msg.timeoutMs);
      %Resume(msg.donePoint);
      %Resume(msg.pausePoint);
    } else {
      %Resume(msg.startPoint);
      %Resume(msg.donePoint);
    }

    Atomics.store(ctrl, 1, 1);
    Atomics.notify(ctrl, 1);
  };
}

%PrepareFunctionForOptimization(caller);
warmUp();
scrubStack(16);
gc({type: 'major', execution: 'sync'});

const outer = caller(2);
if (isLazy(outer)) {
  if (isOptimized(caller)) {
    %DeoptimizeFunction(caller);
    %PrepareFunctionForOptimization(caller);
  }
  const donePoint =
      targetIsMaglev ? 'MaglevCodeAssembly' : 'TurboshaftMachineLowering';

  // Allocate the worker before blocking the background compiler thread, since
  // ConcurrentConcatenateStrings does not park its LocalHeap.
  const sab = new SharedArrayBuffer(2 * Int32Array.BYTES_PER_ELEMENT);
  const ctrl = new Int32Array(sab);
  const worker = new Worker(workerMain, {type: 'function'});

  %BlockAt(kStartPoint, kTimeoutMs);
  %OptimizeFunctionOnNextCall(caller, 'concurrent');
  assertEquals(12, caller(0));

  if (%WaitUntilBlocked(kStartPoint, kTimeoutMs)) {
    worker.postMessage({
      sab,
      startPoint: kStartPoint,
      pausePoint: kPausePoint,
      donePoint,
      timeoutMs: kTimeoutMs,
    });
    while (Atomics.load(ctrl, 0) === 0) {
      Atomics.wait(ctrl, 0, 0);
    }

    outer();

    if (Atomics.load(ctrl, 0) === 1) {
      %Resume(kPausePoint);
    }
    while (Atomics.load(ctrl, 1) === 0) {
      Atomics.wait(ctrl, 1, 0);
    }
  } else {
    %Resume(kStartPoint);
  }
  worker.terminateAndWait();
}

%WaitForBackgroundOptimization();
assertEquals(3, caller(1));
