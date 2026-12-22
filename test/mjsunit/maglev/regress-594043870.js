// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --no-turbofan

// Verify that Maglev materializes Uint32 constants consistently with the
// architecture's 32-bit register extension invariant across BitcastUint32ToInt32,
// bitwise operations, Int32 Phis, comparisons, runtime Uint32ToNumber /
// ChangeUint32ToFloat64 conversions, and String.prototype.slice / substring.

function sliceWithUint32ConstMask(str, i, n) {
  let m = -1;
  const mask = ~(m >>> 0);
  const from = mask | i;
  const to = mask | (i + n);
  return str.slice(from, to);
}

function substringWithUint32ConstMask(str, i, n) {
  let m = -1;
  const mask = ~(m >>> 0);
  const from = mask | i;
  const to = mask | (i + n);
  return str.substring(from, to);
}

function sliceWithConstNotPair(str) {
  let a = -2;
  let b = -3;
  const from = ~(a >>> 0);
  const to = ~(b >>> 0);
  return str.slice(from, to);
}

function sliceWithSignBitThreshold(str, i, n) {
  let m = -0x80000000;
  const mask = (~(m >>> 0)) ^ 0x7fffffff;
  const from = mask | i;
  const to = mask | (i + n);
  return str.slice(from, to);
}

function sliceWithInt32PhiFromUint32Const(str, cond, x, i, n) {
  let m = -1;
  const mask = cond ? ~(m >>> 0) : ~(x >>> 0);
  const from = mask | i;
  const to = mask | (i + n);
  return str.slice(from, to);
}

function sliceWithPositiveInt32PhiFromUint32Const(str, cond, x, i, n) {
  let m = 0x7fffffff;
  const mask = (cond ? ~(m >>> 0) : ~(x >>> 0)) ^ -0x80000000;
  const from = mask | i;
  const to = mask | (i + n);
  return str.slice(from, to);
}

function compareUint32Constants(x) {
  let a = -1;
  let b = -0x80000000;
  let c = 0x7fffffff;
  const uMax = a >>> 0;
  const uSign = b >>> 0;
  const uPos = c >>> 0;
  const u = x >>> 0;
  return [
    u === uMax,
    u < uMax,
    u >= uSign,
    u > uPos,
    (uMax & u) === (x | 0),
    (~uMax) | (x | 0),
  ];
}

// Runtime Uint32ToNumber on materialized Uint32Constant values via a tagged Phi
// (prevents constant-folding in GetTaggedValue).
function uint32ConstToTaggedNumberMax(cond, x) {
  let a = -1;
  return cond ? (a >>> 0) : (x >>> 0);
}

function uint32ConstToTaggedNumberSignBit(cond, x) {
  let a = -0x80000000;
  return cond ? (a >>> 0) : (x >>> 0);
}

function uint32ConstToTaggedNumberPosMax(cond, x) {
  let a = 0x7fffffff;
  return cond ? (a >>> 0) : (x >>> 0);
}

// Runtime ChangeUint32ToFloat64 on materialized Uint32Constant values via a
// Float64-untagged Phi (prevents TryFoldFloat64BinaryOperation).
function uint32ConstToFloat64Max(cond, x) {
  let a = -1;
  return (cond ? (a >>> 0) : (x >>> 0)) + 0.5;
}

function uint32ConstToFloat64SignBit(cond, x) {
  let a = -0x80000000;
  return (cond ? (a >>> 0) : (x >>> 0)) + 0.5;
}

function uint32ConstToFloat64PosMax(cond, x) {
  let a = 0x7fffffff;
  return (cond ? (a >>> 0) : (x >>> 0)) + 0.5;
}

const one_byte = 'abcdefghijklmnopqrstuvwxyz0123456789';
const two_byte = 'abcdef\u1234ghijklmnopqrstuvwxyz\u5678';

// 1. String.prototype.slice with ~(m >>> 0) mask on one-byte and two-byte
//    strings covering lengths 0, 1, 2..12, >= 13, and negative/clamped bounds.
%PrepareFunctionForOptimization(sliceWithUint32ConstMask);
assertEquals('', sliceWithUint32ConstMask(one_byte, 1, 0));
assertEquals('b', sliceWithUint32ConstMask(one_byte, 1, 1));
assertEquals('bcdef', sliceWithUint32ConstMask(one_byte, 1, 5));
assertEquals('bcdefghijklmnop', sliceWithUint32ConstMask(one_byte, 1, 15));
assertEquals('', sliceWithUint32ConstMask(two_byte, 6, 0));
assertEquals('\u1234', sliceWithUint32ConstMask(two_byte, 6, 1));
assertEquals('f\u1234g', sliceWithUint32ConstMask(two_byte, 5, 3));
assertEquals('bcdef\u1234ghijklmno', sliceWithUint32ConstMask(two_byte, 1, 15));
%OptimizeMaglevOnNextCall(sliceWithUint32ConstMask);
assertEquals('', sliceWithUint32ConstMask(one_byte, 1, 0));
assertEquals('b', sliceWithUint32ConstMask(one_byte, 1, 1));
assertEquals('bcdefghijklm', sliceWithUint32ConstMask(one_byte, 1, 12));
assertEquals('bcdefghijklmnop', sliceWithUint32ConstMask(one_byte, 1, 15));
assertEquals('78', sliceWithUint32ConstMask(one_byte, -3, 2));
assertEquals('', sliceWithUint32ConstMask(one_byte, -3, 3));
assertEquals('', sliceWithUint32ConstMask(two_byte, 6, 0));
assertEquals('\u1234', sliceWithUint32ConstMask(two_byte, 6, 1));
assertEquals('f\u1234g', sliceWithUint32ConstMask(two_byte, 5, 3));
assertEquals('bcdef\u1234ghijklmno', sliceWithUint32ConstMask(two_byte, 1, 15));
assertMaglevved(sliceWithUint32ConstMask);

// 2. String.prototype.substring with ~(m >>> 0) mask.
%PrepareFunctionForOptimization(substringWithUint32ConstMask);
assertEquals('', substringWithUint32ConstMask(one_byte, 1, 0));
assertEquals('b', substringWithUint32ConstMask(one_byte, 1, 1));
assertEquals('bcde', substringWithUint32ConstMask(one_byte, 1, 4));
assertEquals('bcdefghijklmnop', substringWithUint32ConstMask(one_byte, 1, 15));
assertEquals('f\u1234g', substringWithUint32ConstMask(two_byte, 5, 3));
assertEquals(
    'bcdef\u1234ghijklmno', substringWithUint32ConstMask(two_byte, 1, 15));
%OptimizeMaglevOnNextCall(substringWithUint32ConstMask);
assertEquals('', substringWithUint32ConstMask(one_byte, 1, 0));
assertEquals('b', substringWithUint32ConstMask(one_byte, 1, 1));
assertEquals('bcde', substringWithUint32ConstMask(one_byte, 1, 4));
assertEquals('bcdefghijklmnop', substringWithUint32ConstMask(one_byte, 1, 15));
assertEquals('\u1234', substringWithUint32ConstMask(two_byte, 6, 1));
assertEquals('f\u1234g', substringWithUint32ConstMask(two_byte, 5, 3));
assertEquals(
    'bcdef\u1234ghijklmno', substringWithUint32ConstMask(two_byte, 1, 15));
assertMaglevved(substringWithUint32ConstMask);

// 3. Direct ~(a >>> 0) / ~(b >>> 0) constant pair on one-byte and two-byte.
%PrepareFunctionForOptimization(sliceWithConstNotPair);
assertEquals('b', sliceWithConstNotPair(one_byte));
assertEquals('b', sliceWithConstNotPair(two_byte));
%OptimizeMaglevOnNextCall(sliceWithConstNotPair);
assertEquals('b', sliceWithConstNotPair(one_byte));
assertEquals('b', sliceWithConstNotPair(two_byte));
assertMaglevved(sliceWithConstNotPair);

// 4. Exact 2^31 (0x80000000) sign-bit threshold.
%PrepareFunctionForOptimization(sliceWithSignBitThreshold);
assertEquals('b', sliceWithSignBitThreshold(one_byte, 1, 1));
assertEquals('bcde', sliceWithSignBitThreshold(one_byte, 1, 4));
assertEquals('f\u1234g', sliceWithSignBitThreshold(two_byte, 5, 3));
%OptimizeMaglevOnNextCall(sliceWithSignBitThreshold);
assertEquals('b', sliceWithSignBitThreshold(one_byte, 1, 1));
assertEquals('bcde', sliceWithSignBitThreshold(one_byte, 1, 4));
assertEquals('f\u1234g', sliceWithSignBitThreshold(two_byte, 5, 3));
assertMaglevved(sliceWithSignBitThreshold);

// 5. Int32 Phi merging ~(Uint32Constant >= 2^31) with a runtime ~(x >>> 0).
%PrepareFunctionForOptimization(sliceWithInt32PhiFromUint32Const);
assertEquals(
    'bc', sliceWithInt32PhiFromUint32Const(one_byte, true, 0xffffffff, 1, 2));
assertEquals(
    'bc', sliceWithInt32PhiFromUint32Const(one_byte, false, 0xffffffff, 1, 2));
assertEquals('f\u1234g',
             sliceWithInt32PhiFromUint32Const(two_byte, true, 0xffffffff, 5, 3));
%OptimizeMaglevOnNextCall(sliceWithInt32PhiFromUint32Const);
assertEquals(
    'bc', sliceWithInt32PhiFromUint32Const(one_byte, true, 0xffffffff, 1, 2));
assertEquals(
    'bc', sliceWithInt32PhiFromUint32Const(one_byte, false, 0xffffffff, 1, 2));
assertEquals('f\u1234g',
             sliceWithInt32PhiFromUint32Const(two_byte, true, 0xffffffff, 5, 3));
assertMaglevved(sliceWithInt32PhiFromUint32Const);

// 6. Int32 Phi merging ~(Uint32Constant < 2^31) with a runtime ~(x >>> 0).
%PrepareFunctionForOptimization(sliceWithPositiveInt32PhiFromUint32Const);
assertEquals('bcde', sliceWithPositiveInt32PhiFromUint32Const(
                         one_byte, true, 0x7fffffff, 1, 4));
assertEquals('bcde', sliceWithPositiveInt32PhiFromUint32Const(
                         one_byte, false, 0x7fffffff, 1, 4));
assertEquals('f\u1234g', sliceWithPositiveInt32PhiFromUint32Const(
                             two_byte, true, 0x7fffffff, 5, 3));
%OptimizeMaglevOnNextCall(sliceWithPositiveInt32PhiFromUint32Const);
assertEquals('bcde', sliceWithPositiveInt32PhiFromUint32Const(
                         one_byte, true, 0x7fffffff, 1, 4));
assertEquals('bcde', sliceWithPositiveInt32PhiFromUint32Const(
                         one_byte, false, 0x7fffffff, 1, 4));
assertEquals('f\u1234g', sliceWithPositiveInt32PhiFromUint32Const(
                             two_byte, true, 0x7fffffff, 5, 3));
assertMaglevved(sliceWithPositiveInt32PhiFromUint32Const);

// 7. Non-regression check for Uint32 constant comparisons and bitwise ops.
%PrepareFunctionForOptimization(compareUint32Constants);
assertEquals([true, false, true, true, true, -1], compareUint32Constants(-1));
assertEquals([false, true, true, true, true, -0x80000000],
             compareUint32Constants(-0x80000000));
assertEquals([false, true, false, false, true, 0x7fffffff],
             compareUint32Constants(0x7fffffff));
assertEquals([false, true, false, false, true, 0], compareUint32Constants(0));
%OptimizeMaglevOnNextCall(compareUint32Constants);
assertEquals([true, false, true, true, true, -1], compareUint32Constants(-1));
assertEquals([false, true, true, true, true, -0x80000000],
             compareUint32Constants(-0x80000000));
assertEquals([false, true, false, false, true, 0x7fffffff],
             compareUint32Constants(0x7fffffff));
assertEquals([false, true, false, false, true, 0], compareUint32Constants(0));
assertMaglevved(compareUint32Constants);

// 8. Runtime Uint32ToNumber and ChangeUint32ToFloat64 on materialized
//    Uint32Constant values.
for (const [fn, expectedConst] of [
  [uint32ConstToTaggedNumberMax, 0xffffffff],
  [uint32ConstToTaggedNumberSignBit, 0x80000000],
  [uint32ConstToTaggedNumberPosMax, 0x7fffffff],
  [uint32ConstToFloat64Max, 0xffffffff + 0.5],
  [uint32ConstToFloat64SignBit, 0x80000000 + 0.5],
  [uint32ConstToFloat64PosMax, 0x7fffffff + 0.5],
]) {
  const isFloat = expectedConst !== Math.trunc(expectedConst);
  const expectedRuntime = isFloat ? 42.5 : 42;
  %PrepareFunctionForOptimization(fn);
  assertEquals(expectedConst, fn(true, 42));
  assertEquals(expectedRuntime, fn(false, 42));
  %OptimizeMaglevOnNextCall(fn);
  assertEquals(expectedConst, fn(true, 42));
  assertEquals(expectedRuntime, fn(false, 42));
  assertMaglevved(fn);
}
