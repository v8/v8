// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

const inputs = [
  3, -3, 0.375, -0.375, Math.PI, -Math.PI, 0, -0, -0x80000000, 0x7fffffff,
  Number.MIN_VALUE, -Number.MIN_VALUE,
  3 * Number.MIN_VALUE, -3 * Number.MIN_VALUE,
  2 ** -1022, -(2 ** -1022), Number.MAX_VALUE, -Number.MAX_VALUE,
  Infinity, -Infinity, NaN,
];

function reference(x, divisor) {
  return x / divisor;
}
%NeverOptimizeFunction(reference);

function test(divide, divisor, expected = reference) {
  %PrepareFunctionForOptimization(divide);
  divide(3.25);
  %OptimizeMaglevOnNextCall(divide);
  for (const x of inputs) {
    assertSame(expected(x, divisor), divide(x));
  }
  assertMaglevved(divide);
}

test(function divTwo(x) { return x / 2; }, 2);
test(function divMinusOne(x) { return x / -1; }, -1);
test(function divMinusEight(x) { return x / -8; }, -8);
test(function divQuarter(x) { return x / 0.25; }, 0.25);
test(function divMinNormal(x) { return x / 2 ** -1022; }, 2 ** -1022);
// The reciprocal of 2^1022 is the smallest normal double.
test(function divPower1022(x) { return x / 2 ** 1022; }, 2 ** 1022);
test(function divNegPower1022(x) { return x / -(2 ** 1022); }, -(2 ** 1022));

function quarter() { return 0.25; }
%DisableEagerInlining(quarter);
%PrepareFunctionForOptimization(quarter);
test(function divAfterInlining(x) { return x / quarter(); }, 0.25);

// Check divisors for which the reciprocal reduction does not apply.
function divTen(x) { return x / 10; }
test(divTen, 10);
assertSame(0.3, divTen(3));  // Not 3 * 0.1.
test(function divPower1023(x) { return x / 2 ** 1023; }, 2 ** 1023);
test(function divMinSubnormal(x) { return x / 5e-324; }, Number.MIN_VALUE);
test(function divInfinity(x) { return x / Infinity; }, Infinity);
test(function divMinusInfinity(x) { return x / -Infinity; }, -Infinity);

// Truncate after scaling. For example, (0.375 / 0.25) | 0 must give 1.
function truncatedReference(x, divisor) {
  return reference(x, divisor) | 0;
}
test(function truncDivTwo(x) { return (x / 2) | 0; }, 2, truncatedReference);
test(function truncDivQuarter(x) { return (x / 0.25) | 0; }, 0.25,
     truncatedReference);

// The sum can overflow Int32. Wrapping it before division changes the sign.
function divSum(x, y) {
  return (((x | 0) + (y | 0)) / 2) | 0;
}
%PrepareFunctionForOptimization(divSum);
assertEquals(1073741824, divSum(0x7fffffff, 1));
%OptimizeMaglevOnNextCall(divSum);
assertEquals(1073741824, divSum(0x7fffffff, 1));
assertEquals(-1073741825, divSum(-0x80000000, -2));
assertMaglevved(divSum);

// With an Int32 dividend the product by four can safely wrap.
function divQuarterInt32(x) {
  return ((x | 0) / 0.25) | 0;
}
%PrepareFunctionForOptimization(divQuarterInt32);
assertEquals(-4, divQuarterInt32(0x7fffffff));
%OptimizeMaglevOnNextCall(divQuarterInt32);
assertEquals(-4, divQuarterInt32(0x7fffffff));
assertEquals(0, divQuarterInt32(-0x80000000));
assertMaglevved(divQuarterInt32);
