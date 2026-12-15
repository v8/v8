// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev --maglev-osr --use-osr
// Flags: --deopt-every-n-times=0
// Flags: --no-stress-maglev --no-always-osr
// Flags: --no-concurrent-recompilation
// Flags: --invocation-count-for-maglev=50 --invocation-count-for-turbofan=200

// Verify that OSR into Maglev still triggers when optimization requests are
// synchronous (under --no-concurrent-recompilation).
function osrToMaglev() {
  let sum = 0;
  let saw_maglev = false;
  for (let i = 0; i < 50000; i++) {
    sum += i & 1;
    if ((%GetOptimizationStatus(osrToMaglev) &
         V8OptimizationStatus.kTopmostFrameIsMaglev) !== 0) {
      saw_maglev = true;
      break;
    }
  }
  return {saw_maglev, sum};
}

function runTest() {
  if (!%IsMaglevEnabled()) return;
  const r = osrToMaglev();
  assertTrue(r.saw_maglev);
}
%NeverOptimizeFunction(runTest);
runTest();
