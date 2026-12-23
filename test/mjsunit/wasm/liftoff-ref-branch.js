// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();

function addBranches(name, params, condition) {
  const sig = makeSig(params, [kWasmI32]);
  builder.addFunction(name + 'If', sig).exportFunc().addBody([
    ...condition, kExprIf, kWasmI32,
      kExprI32Const, 1,
    kExprElse,
      kExprI32Const, 0,
    kExprEnd,
  ]);
  builder.addFunction(name + 'Return', sig).exportFunc().addBody([
    kExprI32Const, 1, ...condition, kExprBrIf, 0,
    kExprDrop, kExprI32Const, 0,
  ]);
  builder.addFunction(name + 'BrIf', sig).exportFunc().addBody([
    kExprBlock, kWasmVoid,
      ...condition, kExprBrIf, 0,
      kExprI32Const, 0, kExprReturn,
    kExprEnd,
    kExprI32Const, 1,
  ]);
}

const isNull = [kExprLocalGet, 0, kExprRefIsNull];
addBranches('external', [kWasmExternRef], isNull);
addBranches('any', [kWasmAnyRef], isNull);
addBranches('func', [kWasmFuncRef], isNull);
// The decoder lowers this prefixed test to the negation of ref.is_null.
addBranches('nonNull', [kWasmAnyRef], [
  kExprLocalGet, 0, kGCPrefix, kExprRefTest, kAnyRefCode,
]);
// A loaded Smi and a freshly constructed i31 may differ in their upper bits.
const box = builder.addStruct([makeField(kWasmI31Ref, false)]);
addBranches('equal', [kWasmI31Ref, kWasmI32], [
  kExprLocalGet, 0, kGCPrefix, kExprStructNew, box,
  kGCPrefix, kExprStructGet, box, 0,
  kExprLocalGet, 1, kGCPrefix, kExprRefI31, kExprRefEq,
]);
addBranches('refEq', [kWasmEqRef, kWasmEqRef], [
  kExprLocalGet, 0, kExprLocalGet, 1, kExprRefEq,
]);
builder.addFunction('makeBox', makeSig([], [kWasmEqRef]))
    .exportFunc()
    .addBody([kExprRefNull, kI31RefCode, kGCPrefix, kExprStructNew, box]);

// Exercise PrepareForBranch duplicate-register splitting alongside pinned
// branch condition operands in registers.
const aliasedBlock = builder.addType(
    makeSig([], [kWasmEqRef, kWasmEqRef, kWasmEqRef, kWasmI32]));
builder.addFunction(
    'aliased',
    makeSig([kWasmEqRef, kWasmEqRef],
            [kWasmEqRef, kWasmEqRef, kWasmEqRef, kWasmI32]))
    .exportFunc()
    .addBody([
      kExprBlock, aliasedBlock,
        kExprLocalGet, 0, kExprLocalGet, 0, kExprLocalGet, 1,
        kExprI32Const, 1, kExprLocalGet, 1, kExprRefIsNull, kExprBrIf, 0,
        kExprDrop, kExprI32Const, 2,
        kExprLocalGet, 0, kExprBrOnNull, 0, kExprLocalSet, 0,
        kExprDrop, kExprI32Const, 3,
        kExprLocalGet, 0, kExprLocalGet, 1, kExprRefEq, kExprBrIf, 0,
        kExprDrop, kExprI32Const, 4,
      kExprEnd,
    ]);

// Exercise full register-file spilling with many branch values and folded
// condition operands.
const refs = Array(24).fill(kWasmEqRef);
const results = [...refs, kWasmI32];
const block = builder.addType(makeSig([], results));
builder.addFunction('pressure', makeSig(refs, results)).exportFunc().addBody([
  kExprBlock, block,
    ...refs.flatMap((_, i) => [kExprLocalGet, i]),
    kExprI32Const, 1, kExprLocalGet, 23, kExprRefIsNull, kExprBrIf, 0,
    kExprDrop, kExprI32Const, 2,
    kExprLocalGet, 22, kExprBrOnNull, 0, kExprLocalSet, 22,
    kExprDrop, kExprI32Const, 3,
    kExprLocalGet, 22, kExprLocalGet, 23, kExprRefEq, kExprBrIf, 0,
    kExprDrop, kExprI32Const, 4,
  kExprEnd,
]);

// Exercise spilling a constant branch value at a >4 KiB frame offset while
// branch condition / br_on_null operands are pinned (ARM32 AddrMode2 path).
const largeFrameBlock = builder.addType(makeSig([], [...refs, kWasmI32]));
builder.addFunction('largeFrame', makeSig(refs, [kWasmEqRef, kWasmI32]))
    .addLocals(kWasmI32, 1100)
    .exportFunc()
    .addBody([
      kExprBlock, largeFrameBlock,
        ...refs.flatMap((_, i) => [kExprLocalGet, i]),
        ...wasmI32Const(0x1234567),
        kExprLocalGet, 22, kExprBrOnNull, 0, kExprLocalSet, 22,
        kExprDrop, ...wasmI32Const(0x2345678),
        kExprLocalGet, 22, kExprLocalGet, 23, kExprRefEq, kExprBrIf, 0,
        kExprDrop, ...wasmI32Const(99),
      kExprEnd,
      kExprLocalSet, 24,
      ...refs.map(() => kExprDrop),
      kExprLocalGet, 22,
      kExprLocalGet, 24,
    ]);

const wasm = builder.instantiate().exports;
const b1 = wasm.makeBox();
const b2 = wasm.makeBox();
for (const suffix of ['If', 'Return', 'BrIf']) {
  for (const name of ['external', 'any', 'func']) {
    assertEquals(1, wasm[name + suffix](null));
    assertEquals(0, wasm[name + suffix](wasm.anyIf));
  }
  assertEquals(0, wasm['external' + suffix](undefined));
  for (const i of [0, -1]) {
    assertEquals(0, wasm['any' + suffix](i));
    assertEquals(0, wasm['external' + suffix](i));
  }
  assertEquals(0, wasm['nonNull' + suffix](null));
  assertEquals(1, wasm['nonNull' + suffix](0));
  assertEquals(0, wasm['equal' + suffix](null, 0));
  for (const i of [0, -1, -(2 ** 30), 2 ** 30 - 1]) {
    assertEquals(1, wasm['equal' + suffix](i, i));
    assertEquals(0, wasm['equal' + suffix](i, i + 1));
  }
  assertEquals(1, wasm['refEq' + suffix](null, null));
  assertEquals(0, wasm['refEq' + suffix](null, b1));
  assertEquals(0, wasm['refEq' + suffix](b1, null));
  assertEquals(1, wasm['refEq' + suffix](b1, b1));
  assertEquals(0, wasm['refEq' + suffix](b1, b2));
}
assertEquals([b1, b1, null, 1], wasm.aliased(b1, null));
assertEquals([null, null, b1, 2], wasm.aliased(null, b1));
assertEquals([b1, b1, b1, 3], wasm.aliased(b1, b1));
assertEquals([b1, b1, b2, 4], wasm.aliased(b1, b2));
for (const [v22, v23, expected] of [
  [22, null, 1],
  [null, 23, 2],
  [22, 22, 3],
  [22, 23, 4],
]) {
  const args = refs.map((_, i) => (i === 22 ? v22 : i === 23 ? v23 : i));
  assertEquals([...args, expected], wasm.pressure(...args));
}
for (const [v22, v23, expected] of [
  [null, b1, 0x1234567],
  [b1, b1, 0x2345678],
  [b1, b2, 99],
]) {
  const args = refs.map((_, i) => (i === 22 ? v22 : i === 23 ? v23 : i));
  assertEquals([v22, expected], wasm.largeFrame(...args));
}
