// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev --maglev-osr --turbofan --use-osr
// Flags: --deopt-every-n-times=0
// Flags: --no-stress-maglev --no-always-sparkplug --no-always-osr
// Flags: --no-baseline-batch-compilation --concurrent-osr
// Flags: --concurrent-recompilation
// Flags: --invocation-count-for-maglev=100
// Flags: --invocation-count-for-maglev-osr=20
// Flags: --invocation-count-for-turbofan=2000
// Flags: --invocation-count-for-osr=500

// Verify that entering Maglev OSR does not immediately trigger TurboFan OSR
// using a stale osr_urgency or pending Maglev tiering request, while still
// allowing nested outer loops to OSR to Maglev promptly and long-running loops
// to OSR from Maglev to TurboFan after the TurboFan and OSR budgets.

// Part 1: Tight loop (no JS calls) where concurrent Maglev OSR finalizes inside
// BytecodeBudgetInterruptWithStackCheck. Running well below the TurboFan budget
// must stay in Maglev and must not trigger TurboFan OSR.
function shortAfterMaglevOsr() {
  let sum = 0;
  let maglev_iters = 0;
  let saw_maglev = false;
  let saw_tf = false;
  let guard = 500000;
  while (--guard > 0) {
    sum += guard & 1;
    if (%CurrentFrameIsTurbofan()) {
      saw_tf = true;
      break;
    }
    const in_maglev =
        (%GetOptimizationStatus(shortAfterMaglevOsr) &
         V8OptimizationStatus.kTopmostFrameIsMaglev) !== 0;
    // Update counters unconditionally so BinaryOp and Compare feedback is
    // populated before entering Maglev OSR.
    maglev_iters += in_maglev ? 1 : 0;
    if (in_maglev) saw_maglev = true;
    if (maglev_iters === 50) {
      // If Maglev OSR erroneously queued a TurboFan OSR job immediately on
      // entry, finalizing here ensures it becomes visible before we exit.
      %FinalizeOptimization();
    }
    if (maglev_iters >= 200) break;
  }
  return {saw_maglev, saw_tf, sum};
}

// Part 2: Loop with a JS callee so Maglev OSR can finalize outside
// BytecodeBudgetInterruptWithStackCheck (entering with osr_urgency == 0).
// Staying below the TurboFan budget must still not trigger TurboFan OSR.
function helper(x) {
  return x & 1;
}
%NeverOptimizeFunction(helper);

function shortWithCalleeAfterMaglevOsr() {
  let sum = 0;
  let maglev_iters = 0;
  let saw_maglev = false;
  let saw_tf = false;
  let guard = 500000;
  while (--guard > 0) {
    sum += helper(guard);
    if (%CurrentFrameIsTurbofan()) {
      saw_tf = true;
      break;
    }
    const in_maglev =
        (%GetOptimizationStatus(shortWithCalleeAfterMaglevOsr) &
         V8OptimizationStatus.kTopmostFrameIsMaglev) !== 0;
    maglev_iters += in_maglev ? 1 : 0;
    if (in_maglev) saw_maglev = true;
    if (maglev_iters === 50) {
      %FinalizeOptimization();
    }
    if (maglev_iters >= 200) break;
  }
  return {saw_maglev, saw_tf, sum};
}

// Part 3: Nested loops where the inner loop OSRs to Maglev first; the
// enclosing outer loop must still OSR to Maglev promptly without waiting for
// the TurboFan budget, and must not prematurely OSR to TurboFan.
function nestedLoopOuterOsrsToMaglev() {
  let sum = 0;
  let outer_maglev = false;
  let saw_tf = false;
  let outer_maglev_iters = 0;
  for (let i = 0; i < 5000; i++) {
    if (%CurrentFrameIsTurbofan()) {
      saw_tf = true;
      break;
    }
    const in_maglev =
        (%GetOptimizationStatus(nestedLoopOuterOsrsToMaglev) &
         V8OptimizationStatus.kTopmostFrameIsMaglev) !== 0;
    outer_maglev_iters += in_maglev ? 1 : 0;
    if (in_maglev) outer_maglev = true;
    if (outer_maglev_iters === 10) {
      %FinalizeOptimization();
    }
    if (outer_maglev_iters >= 30) break;
    // Populate outer loop feedback on i = 0..1, then trigger inner Maglev OSR
    // on i = 2 without reaching the TurboFan budget.
    const inner_limit = i < 2 ? 10 : (i === 2 ? 15000 : 100);
    for (let j = 0; j < inner_limit; j++) {
      sum += (i + j) & 1;
    }
  }
  return {outer_maglev, saw_tf, sum};
}

// Part 4: A loop that runs past the TurboFan + OSR budgets in Maglev OSR must
// still tier up to TurboFan OSR.
function longAfterMaglevOsr() {
  let sum = 0;
  let saw_maglev = false;
  let saw_tf = false;
  let guard = 2000000;
  while (--guard > 0) {
    sum += guard & 1;
    if (%CurrentFrameIsTurbofan()) {
      saw_tf = true;
      break;
    }
    if ((%GetOptimizationStatus(longAfterMaglevOsr) &
         V8OptimizationStatus.kTopmostFrameIsMaglev) !== 0) {
      saw_maglev = true;
    }
  }
  return {saw_maglev, saw_tf, sum};
}

// Part 5: When a function is marked for manual optimization, finalizing an
// inner-loop Maglev OSR job must clamp osr_urgency to 0 rather than raising it
// to trigger heuristic outer-loop OSR.
function manualOptInnerLoopOsr() {
  let sum = 0;
  let saw_inner_maglev = false;
  let saw_outer_maglev = false;
  for (let i = 0; i < 50; i++) {
    const outer_in_maglev =
        (%GetOptimizationStatus(manualOptInnerLoopOsr) &
         V8OptimizationStatus.kTopmostFrameIsMaglev) !== 0;
    if (i > 1 && outer_in_maglev) saw_outer_maglev = true;
    for (let j = 0; j < 20; j++) {
      if (i === 1 && j === 10) %OptimizeOsr();
      const inner_in_maglev =
          (%GetOptimizationStatus(manualOptInnerLoopOsr) &
           V8OptimizationStatus.kTopmostFrameIsMaglev) !== 0;
      if (i === 1 && inner_in_maglev) saw_inner_maglev = true;
      sum += (i + j) & 1;
    }
    if (i === 1) %DeoptimizeNow();
    if (i === 2) %FinalizeOptimization();
  }
  return {saw_inner_maglev, saw_outer_maglev, sum};
}
%PrepareFunctionForOptimization(manualOptInnerLoopOsr);

function runTest() {
  if (!%IsMaglevEnabled() || !%IsTurbofanEnabled()) return;

  const r1 = shortAfterMaglevOsr();
  assertTrue(r1.saw_maglev);
  assertFalse(r1.saw_tf);

  const r2 = shortWithCalleeAfterMaglevOsr();
  assertTrue(r2.saw_maglev);
  assertFalse(r2.saw_tf);

  const r3 = nestedLoopOuterOsrsToMaglev();
  assertTrue(r3.outer_maglev);
  assertFalse(r3.saw_tf);

  const r4 = longAfterMaglevOsr();
  assertTrue(r4.saw_maglev);
  assertTrue(r4.saw_tf);

  const r5 = manualOptInnerLoopOsr();
  assertTrue(r5.saw_inner_maglev);
  assertFalse(r5.saw_outer_maglev);
}
%NeverOptimizeFunction(runTest);
runTest();
