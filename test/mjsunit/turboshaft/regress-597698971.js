// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Turboshaft's StaticCanonicalForLoopMatcher::CountIterationsImpl must not
// elide loop stack checks when wrapping addition can wrap past the exit
// interval without terminating.

function assertLoopInterruptible(loopHeader) {
  const workerCode = `
    const terminate = d8.terminate;
    function spin(cb) {
      let sum = 0;
      let k = 0;
      ${loopHeader} {
        if (k === 1) cb();
        sum = (sum + i) | 0;
        if (++k > 100000) break;
      }
      return sum;
    }

    onmessage = function() {
      %PrepareFunctionForOptimization(spin);
      spin(() => {});
      spin(() => {});
      %OptimizeFunctionOnNextCall(spin);
      spin(() => {});
      postMessage('ready');
      spin(terminate);
      postMessage('not interrupted');
    };
  `;

  const w = new Worker(workerCode, {type: 'string'});
  w.postMessage('start');
  assertEquals('ready', w.getMessage());
  assertEquals(undefined, w.getMessage());
  w.terminateAndWait();
}

// Signed `<` wrapping across INT32_MAX: 0 -> 0x40000000 -> -0x80000000 -> ...
assertLoopInterruptible(
    'for (let i = 0; i < 0x7fffffff; i = (i + 0x40000000) | 0)');

// Signed `<=` wrapping across INT32_MAX.
assertLoopInterruptible(
    'for (let i = 0; i <= 0x40000000; i = (i + 0x40000000) | 0)');

// Signed `<=` with empty exit interval (max == INT32_MAX).
assertLoopInterruptible(
    'for (let i = 0; i <= 0x7fffffff; i = (i + 0x40000000) | 0)');

// Signed `>` wrapping across INT32_MIN: -1 -> -0x40000001 -> 0x7fffffff -> ...
assertLoopInterruptible(
    'for (let i = -1; i > -0x80000000; i = (i + -0x40000000) | 0)');

// Signed `>=` wrapping across INT32_MIN.
assertLoopInterruptible(
    'for (let i = -1; i >= -0x40000001; i = (i + -0x40000000) | 0)');

// Signed `>=` with empty exit interval (max == INT32_MIN).
assertLoopInterruptible(
    'for (let i = -1; i >= -0x80000000; i = (i + -0x40000000) | 0)');

// Unsigned `<` wrapping across UINT32_MAX: 0 -> 0x80000000u -> 0 -> ...
assertLoopInterruptible(
    'for (let i = 0; (i >>> 0) < (0x80000001 >>> 0); ' +
    'i = ((i | 0) + -0x80000000) | 0)');

// Unsigned `<=` wrapping across UINT32_MAX.
assertLoopInterruptible(
    'for (let i = 0; (i >>> 0) <= (0x80000000 >>> 0); ' +
    'i = ((i | 0) + -0x80000000) | 0)');

// Unsigned `<` with negative-looking increment (-1 == 0xffffffffu).
assertLoopInterruptible(
    'for (let i = 200000; (i >>> 0) < (0x7fffffff >>> 0); ' +
    'i = ((i | 0) + -1) | 0)');
