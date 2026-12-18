// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --turbolev

function includes(array, value, from) {
  return array.includes(value, from);
}

function indexOf(array, value, from) {
  return array.indexOf(value, from);
}

function at(array, index) {
  return array.at(index);
}

const smis = [1, 2, 3];
const objects = ['a', 'b', undefined];
const doubles = [1.5, 2.5, 3.5];
const holey = [-0, , NaN];

function check() {
  assertTrue(includes(smis, 2, -2));
  assertFalse(includes(objects, 'a', 1));
  assertTrue(includes(doubles, 2.5, 0));
  assertTrue(includes(holey, NaN, -1));
  assertTrue(includes(holey, undefined, 0));

  assertEquals(1, indexOf(smis, 2, 0));
  assertEquals(2, indexOf(objects, undefined, 1));
  assertEquals(1, indexOf(doubles, 2.5, -2));
  assertEquals(-1, indexOf(holey, NaN, 0));
  assertEquals(-1, indexOf(holey, undefined, 0));

  assertEquals(3, at(smis, -1));
  assertEquals('b', at(objects, 1));
  assertEquals(2.5, at(doubles, -2));
  assertSame(-0, at(holey, 0));
  assertEquals(undefined, at(holey, 1));
  assertEquals(undefined, at(doubles, 3));
}

%PrepareFunctionForOptimization(includes);
%PrepareFunctionForOptimization(indexOf);
%PrepareFunctionForOptimization(at);
// Repeat the calls so each site sees all four maps after feedback allocation.
for (let i = 0; i < 4; ++i) check();
%OptimizeFunctionOnNextCall(includes);
%OptimizeFunctionOnNextCall(indexOf);
%OptimizeFunctionOnNextCall(at);
check();

// Empty double arrays can share the empty fixed array with tagged arrays.
doubles.length = 0;
assertFalse(includes(doubles, undefined, 0));
assertEquals(-1, indexOf(doubles, undefined, 0));
assertEquals(undefined, at(doubles, 0));
assertOptimized(includes);
assertOptimized(indexOf);
assertOptimized(at);

// Give each call site two maps. Only one representation has holes, so
// either representation alone must trigger the protector dependency.
const packedDoubles = [1.5, 2.5, 3.5];
const holeySmis = [1, , 3];
const holeyObjects = ['a', , 'c'];
const holeChecks = [
  [a => a.includes(42), smis, false, holey, false, true],
  [a => a.indexOf(42), smis, -1, holey, -1, 1],
  [a => a.at(1), smis, 2, holey, undefined, 42],

  [a => a.includes(undefined), packedDoubles, false, holeySmis, true, false],
  [a => a.indexOf(42), packedDoubles, -1, holeySmis, -1, 1],
  [a => a.at(1), packedDoubles, 2.5, holeySmis, undefined, 42],

  [a => a.includes(undefined), packedDoubles, false, holeyObjects, true, false],
  [a => a.indexOf(42), packedDoubles, -1, holeyObjects, -1, 1],
  [a => a.at(1), packedDoubles, 2.5, holeyObjects, undefined, 42],
];
for (const [f, packed, packedResult, withHole, before] of holeChecks) {
  %PrepareFunctionForOptimization(f);
  // A single pass can leave only the holey map in the feedback.
  for (let i = 0; i < 4; ++i) {
    f(packed);
    f(withHole);
  }
  %OptimizeFunctionOnNextCall(f);
  assertEquals(before, f(withHole));
  assertEquals(packedResult, f(packed));
  assertOptimized(f);
}

Array.prototype[1] = 42;
try {
  for (const [f, , , withHole, , after] of holeChecks) {
    assertUnoptimized(f);
    assertNotMaglevved(f);
    assertEquals(after, f(withHole));
  }
  assertTrue(includes(holey, 42, 0));
  assertEquals(1, indexOf(holey, 42, 0));
  assertEquals(42, at(holey, 1));
} finally {
  delete Array.prototype[1];
}
