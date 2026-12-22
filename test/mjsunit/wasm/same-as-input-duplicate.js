// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// CheckedInt32Add(x, x): x feeds both X64Add32 inputs and the overflow
// FrameState (dead and live after add).
function addSelf(x) {
  x <<= 10;
  return x + x;
}
function addSelfLive(x) {
  x <<= 10;
  return [x + x, x];
}
for (const fn of [addSelf, addSelfLive]) %PrepareFunctionForOptimization(fn);
assertEquals(6144, addSelf(3));
assertEquals(6144, addSelf(3));
assertEquals([6144, 3072], addSelfLive(3));
assertEquals([6144, 3072], addSelfLive(3));
for (const fn of [addSelf, addSelfLive]) %OptimizeFunctionOnNextCall(fn);
assertEquals(6144, addSelf(3));
assertEquals([6144, 3072], addSelfLive(3));
// Trigger int32 overflow deopt so FrameState must keep unmodified x.
assertEquals(2 ** 31, addSelf(2 ** 20));
assertEquals([2 ** 31, 2 ** 30], addSelfLive(2 ** 20));

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
// Non-zero word at offset 8 so clobbering the folded index to 0 changes cmp.
builder.addActiveDataSegment(0, [kExprI32Const, 8], [10, 0, 0, 0]);

const mul = [kExprLocalGet, 0, kExprLocalGet, 0, kExprI32Mul];
builder.addFunction('mulDead', kSig_i_i).addBody(mul).exportFunc();
builder.addFunction('mulLive', kSig_i_i)
    .addBody([...mul, kExprLocalGet, 0, kExprI32Add])
    .exportFunc();

// kFlags_select (min): false_value b also appears in the compare.
builder.addFunction('min', kSig_i_ii)
    .addBody([
      kExprLocalGet, 0, kExprLocalGet, 1,
      kExprLocalGet, 0, kExprLocalGet, 1, kExprI32LtS, kExprSelect,
    ])
    .exportFunc();

// kFlags_select on kX64Test32: false_value b also feeds the condition.
builder.addFunction('selTest', kSig_i_ii)
    .addBody(
        [kExprLocalGet, 0, kExprLocalGet, 1, kExprLocalGet, 1, kExprSelect])
    .exportFunc();

// kFlags_select with folded memory load: false_value i is also the index.
const selMem = [
  kExprLocalGet, 0, ...wasmI32Const(0xfc), kExprI32And, kExprLocalSet, 0,
  kExprLocalGet, 1, kExprLocalGet, 0,
  kExprLocalGet, 0, kExprI32LoadMem, 2, 0, kExprLocalGet, 1, kExprI32LtS,
  kExprSelect,
];
builder.addFunction('selMemDead', kSig_i_ii).addBody(selMem).exportFunc();
builder.addFunction('selMemLive', kSig_i_ii)
    .addBody([...selMem, kExprLocalGet, 0, kExprI32Add])
    .exportFunc();

const exports = builder.instantiate().exports;
const {mulDead, mulLive, min, selTest, selMemDead, selMemLive} = exports;
function checkWasm() {
  assertEquals(9, mulDead(3));
  assertEquals(12, mulLive(3));
  assertEquals(-5, min(-5, 7));
  assertEquals(-5, min(7, -5));
  assertEquals(1, selTest(1, 2));
  assertEquals(0, selTest(1, 0));
  assertEquals(15, selMemDead(8, 15));
  assertEquals(8, selMemDead(8, 5));
  assertEquals(23, selMemLive(8, 15));
  assertEquals(16, selMemLive(8, 5));
}
checkWasm();
for (const fn of Object.values(exports)) %WasmTierUpFunction(fn);
checkWasm();
