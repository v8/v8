// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function Box() {}
function clobber() {}
%NeverOptimizeFunction(clobber);

function readA(o) {
  return o.a;
}
%PrepareFunctionForOptimization(readA);
for (let i = 0; i < 5; i++) {
  readA({a: {}, ['p' + i]: i});
}

const expected = {};
const target = new Box();

function storeAndRead(o, run) {
  if (!run) return;
  o.a = expected;
  clobber();
  return readA(o);
}
function trigger(run) {
  return storeAndRead(target, run);
}

%PrepareFunctionForOptimization(storeAndRead);
%PrepareFunctionForOptimization(trigger);
storeAndRead(new Box(), true);
trigger(false);
%OptimizeFunctionOnNextCall(trigger);
assertSame(expected, trigger(true));
