// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan

function int32Values() {
  return [
    %TurboshaftInt32Constant(0),
    %TurboshaftInt32Constant(42),
    %TurboshaftInt32Constant(-7),
    %TurboshaftInt32Constant(0x7fffffff),
    %TurboshaftInt32Constant(-0x80000000),
  ];
}

%PrepareFunctionForOptimization(int32Values);
assertEquals([0, 42, -7, 0x7fffffff, -0x80000000], int32Values());
%OptimizeFunctionOnNextCall(int32Values);
assertEquals([0, 42, -7, 0x7fffffff, -0x80000000], int32Values());
assertOptimized(int32Values);

function float64Values() {
  return [
    %TurboshaftFloat64Constant(0),
    %TurboshaftFloat64Constant(-0),
    %TurboshaftFloat64Constant(1.5),
    %TurboshaftFloat64Constant(-2.25),
    %TurboshaftFloat64Constant(0x7fffffff),
    %TurboshaftFloat64Constant(-0x80000000),
    %TurboshaftFloat64Constant(1e20),
    %TurboshaftFloat64Constant(NaN),
    %TurboshaftFloat64Constant(Infinity),
    %TurboshaftFloat64Constant(-Infinity),
  ];
}

function checkFloat64Values(arr) {
  assertEquals(10, arr.length);
  assertTrue(Object.is(0, arr[0]));
  assertTrue(Object.is(-0, arr[1]));
  assertEquals(1.5, arr[2]);
  assertEquals(-2.25, arr[3]);
  assertEquals(0x7fffffff, arr[4]);
  assertEquals(-0x80000000, arr[5]);
  assertEquals(1e20, arr[6]);
  assertTrue(Number.isNaN(arr[7]));
  assertEquals(Infinity, arr[8]);
  assertEquals(-Infinity, arr[9]);
}

%PrepareFunctionForOptimization(float64Values);
checkFloat64Values(float64Values());
%OptimizeFunctionOnNextCall(float64Values);
checkFloat64Values(float64Values());
assertOptimized(float64Values);

function staticAsserts() {
  %TurbofanStaticAssert(%TurboshaftInt32Constant(42) === 42);
  %TurbofanStaticAssert(
      %TurboshaftInt32Constant(4) === %TurboshaftInt32Constant(4));
  %TurbofanStaticAssert(
      %TurboshaftInt32Constant(1) + %TurboshaftInt32Constant(2) === 3);
  %TurbofanStaticAssert(
      %TurboshaftInt32Constant(0x7fffffff) === 0x7fffffff);
  %TurbofanStaticAssert(
      %TurboshaftInt32Constant(-0x80000000) === -0x80000000);
  %TurbofanStaticAssert(%TurboshaftFloat64Constant(1.5) === 1.5);
  %TurbofanStaticAssert(
      %TurboshaftFloat64Constant(42) + %TurboshaftFloat64Constant(1.5) === 43.5);
  %TurbofanStaticAssert(
      %TurboshaftFloat64Constant(NaN) !== %TurboshaftFloat64Constant(NaN));
}

%PrepareFunctionForOptimization(staticAsserts);
staticAsserts();
%OptimizeFunctionOnNextCall(staticAsserts);
staticAsserts();
assertOptimized(staticAsserts);

function loopWithInt32Constants() {
  let sum = %TurboshaftInt32Constant(0);
  for (let i = %TurboshaftInt32Constant(0); i < %TurboshaftInt32Constant(4);
       i += %TurboshaftInt32Constant(1)) {
    sum += i;
  }
  return sum;
}

%PrepareFunctionForOptimization(loopWithInt32Constants);
assertEquals(6, loopWithInt32Constants());
%OptimizeFunctionOnNextCall(loopWithInt32Constants);
assertEquals(6, loopWithInt32Constants());
assertOptimized(loopWithInt32Constants);

function nonConstantFallback(i, f) {
  return [%TurboshaftInt32Constant(i), %TurboshaftFloat64Constant(f)];
}

%PrepareFunctionForOptimization(nonConstantFallback);
assertEquals([5, 1.5], nonConstantFallback(5, 1.5));
assertEquals([0x7fffffff, -0], nonConstantFallback(0x7fffffff, -0));
assertTrue(Object.is(-0, nonConstantFallback(5, -0)[1]));
%OptimizeFunctionOnNextCall(nonConstantFallback);
assertEquals([5, 1.5], nonConstantFallback(5, 1.5));
assertTrue(Object.is(-0, nonConstantFallback(5, -0)[1]));
assertTrue(Number.isNaN(nonConstantFallback(5, NaN)[1]));
assertOptimized(nonConstantFallback);

function aliveAcrossDeopt(deopt) {
  let a = %TurboshaftInt32Constant(0x7fffffff);
  let b = %TurboshaftFloat64Constant(1.5);
  if (deopt) {
    %DeoptimizeNow();
  }
  return [a, b];
}

%PrepareFunctionForOptimization(aliveAcrossDeopt);
assertEquals([0x7fffffff, 1.5], aliveAcrossDeopt(false));
%OptimizeFunctionOnNextCall(aliveAcrossDeopt);
assertEquals([0x7fffffff, 1.5], aliveAcrossDeopt(false));
assertOptimized(aliveAcrossDeopt);
assertEquals([0x7fffffff, 1.5], aliveAcrossDeopt(true));
assertUnoptimized(aliveAcrossDeopt);
