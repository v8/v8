// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev --no-maglev-osr --turbofan --use-osr
// Flags: --deopt-every-n-times=0
// Flags: --no-stress-maglev --no-always-osr
// Flags: --no-concurrent-recompilation
// Flags: --invocation-count-for-maglev=50 --invocation-count-for-turbofan=200

// Verify that OSR into TurboFan still triggers when --maglev-osr is disabled
// and optimization requests are synchronous (--no-concurrent-recompilation).
function osrToTurbofan() {
  let sum = 0;
  let saw_tf = false;
  for (let i = 0; i < 50000; i++) {
    sum += i & 1;
    if (%CurrentFrameIsTurbofan()) {
      saw_tf = true;
      break;
    }
  }
  return {saw_tf, sum};
}

function runTest() {
  if (!%IsTurbofanEnabled()) return;
  const r = osrToTurbofan();
  assertTrue(r.saw_tf);
}
%NeverOptimizeFunction(runTest);
runTest();
