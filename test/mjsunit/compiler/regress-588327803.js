// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function g() {
  return 42;
}
%NeverOptimizeFunction(g);

const params = Array.from({length: 8500}, (_, i) => 'p' + i).join(',');
const hs = [];
for (let i = 7; i >= 0; i--) {
  const callee = i === 7 ? g : hs[0];
  const fn = new Function(
      'callee', `return function h${i}(${params}) { return callee(); }`)(
      callee);
  hs.unshift(fn);
}

for (const fn of hs) {
  %PrepareFunctionForOptimization(fn);
}

const h0 = hs[0];
assertEquals(42, h0());
assertEquals(42, h0());

%OptimizeFunctionOnNextCall(h0);
assertEquals(42, h0());
assertUnoptimized(h0);

// TurboFan aborted with kTurbofanCodeGenerationFailed, so future TurboFan
// optimization must be disabled.
%OptimizeFunctionOnNextCall(h0);
assertEquals(
    0, %GetOptimizationStatus(h0) & V8OptimizationStatus.kMarkedForOptimization);
