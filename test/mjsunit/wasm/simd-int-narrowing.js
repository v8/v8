// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');
d8.file.execute('test/mjsunit/value-helper.js');

// Test signed and unsigned SIMD narrowing.
const builder = new WasmModuleBuilder();

builder.addFunction('i8x16_narrow_s', kSig_ii_ii)
    .addLocals(kWasmS128, 1)
    .addBody([
      kExprLocalGet, 0,
      ...SimdInstr(kExprI16x8Splat),
      kExprLocalGet, 1,
      ...SimdInstr(kExprI16x8Splat),
      ...SimdInstr(kExprI8x16SConvertI16x8),
      kExprLocalTee, 2,
      ...SimdInstr(kExprI8x16ExtractLaneS), 0,
      kExprLocalGet, 2,
      ...SimdInstr(kExprI8x16ExtractLaneS), 8,
    ])
    .exportFunc();

builder.addFunction('i8x16_narrow_u', kSig_ii_ii)
    .addLocals(kWasmS128, 1)
    .addBody([
      kExprLocalGet, 0,
      ...SimdInstr(kExprI16x8Splat),
      kExprLocalGet, 1,
      ...SimdInstr(kExprI16x8Splat),
      ...SimdInstr(kExprI8x16UConvertI16x8),
      kExprLocalTee, 2,
      ...SimdInstr(kExprI8x16ExtractLaneU), 0,
      kExprLocalGet, 2,
      ...SimdInstr(kExprI8x16ExtractLaneU), 8,
    ])
    .exportFunc();

builder.addFunction('i16x8_narrow_s', kSig_ii_ii)
    .addLocals(kWasmS128, 1)
    .addBody([
      kExprLocalGet, 0,
      ...SimdInstr(kExprI32x4Splat),
      kExprLocalGet, 1,
      ...SimdInstr(kExprI32x4Splat),
      ...SimdInstr(kExprI16x8SConvertI32x4),
      kExprLocalTee, 2,
      ...SimdInstr(kExprI16x8ExtractLaneS), 0,
      kExprLocalGet, 2,
      ...SimdInstr(kExprI16x8ExtractLaneS), 4,
    ])
    .exportFunc();

builder.addFunction('i16x8_narrow_u', kSig_ii_ii)
    .addLocals(kWasmS128, 1)
    .addBody([
      kExprLocalGet, 0,
      ...SimdInstr(kExprI32x4Splat),
      kExprLocalGet, 1,
      ...SimdInstr(kExprI32x4Splat),
      ...SimdInstr(kExprI16x8UConvertI32x4),
      kExprLocalTee, 2,
      ...SimdInstr(kExprI16x8ExtractLaneU), 0,
      kExprLocalGet, 2,
      ...SimdInstr(kExprI16x8ExtractLaneU), 4,
    ])
    .exportFunc();

const wasm = builder.instantiate().exports;

function testVectorNarrow(values, min, max, func) {
  // Clamp signed source values to the destination range [min, max].
  for (const left of values) {
    for (const right of values) {
      assertEquals(
          [Math.max(min, Math.min(max, left)),
           Math.max(min, Math.min(max, right))],
          func(left, right), `left ${left}, right ${right}`);
    }
  }
}

// i16x8 -> i8x16.
testVectorNarrow(int16_array, -128, 127, wasm.i8x16_narrow_s);
testVectorNarrow(int16_array, 0, 255, wasm.i8x16_narrow_u);

// i32x4 -> i16x8.
testVectorNarrow(int32_array, -32768, 32767, wasm.i16x8_narrow_s);
testVectorNarrow(int32_array, 0, 65535, wasm.i16x8_narrow_u);

// Test all register-aliasing configurations between dst, lhs, and rhs
// (in particular dst == lhs == rhs in ARM32 Liftoff S128NarrowOp).
(function TestNarrowingRegisterAliasing() {
  const kLoad0 = [kExprI32Const, 0, ...SimdInstr(kExprS128LoadMem), 0, 0];
  const kLoad16 = [kExprI32Const, 16, ...SimdInstr(kExprS128LoadMem), 0, 0];
  const kStore = [...SimdInstr(kExprS128StoreMem), 0, 0];
  const kZero128 = [...SimdInstr(kExprS128Const), ...new Array(16).fill(0)];

  const ops = [
    {
      name: 'i8x16_s',
      opcode: kExprI8x16SConvertI16x8,
      srcBits: 16,
      min: -128,
      max: 127,
      lhs: [1, 2, -1, -200, 127, 128, 300, -32768],
      rhs: [10, -10, 0, 255, 256, -128, -129, 32767],
    },
    {
      name: 'i8x16_u',
      opcode: kExprI8x16UConvertI16x8,
      srcBits: 16,
      min: 0,
      max: 255,
      lhs: [1, 2, -1, -200, 127, 128, 300, -32768],
      rhs: [10, -10, 0, 255, 256, -128, -129, 32767],
    },
    {
      name: 'i16x8_s',
      opcode: kExprI16x8SConvertI32x4,
      srcBits: 32,
      min: -32768,
      max: 32767,
      lhs: [1, 2, -40000, 70000],
      rhs: [10, -1, 32767, 65536],
    },
    {
      name: 'i16x8_u',
      opcode: kExprI16x8UConvertI32x4,
      srcBits: 32,
      min: 0,
      max: 65535,
      lhs: [1, 2, -40000, 70000],
      rhs: [10, -1, 32767, 65536],
    },
  ];

  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 1);
  builder.exportMemoryAs('mem');

  for (const op of ops) {
    const narrow = SimdInstr(op.opcode);

    // dst == lhs == rhs: both stack slots share one register and local 0 drops
    // its reference before narrowing, so Liftoff reuses that register as dst.
    builder.addFunction(op.name + '_dst_eq_lhs_eq_rhs', kSig_v_v)
        .addLocals(kWasmS128, 1)
        .addBody([
          ...wasmI32Const(32),
          ...kLoad0,
          kExprLocalTee, 0,
          kExprLocalGet, 0,
          ...kZero128,
          kExprLocalSet, 0,
          ...narrow,
          ...kStore,
        ])
        .exportFunc();

    // lhs == rhs != dst: local 0 stays live across narrowing, so dst is fresh
    // and local 0 must remain unmodified.
    builder.addFunction(op.name + '_lhs_eq_rhs_ne_dst', kSig_v_v)
        .addLocals(kWasmS128, 1)
        .addBody([
          ...wasmI32Const(32),
          ...kLoad0,
          kExprLocalTee, 0,
          kExprLocalGet, 0,
          ...narrow,
          ...kStore,
          ...wasmI32Const(48),
          kExprLocalGet, 0,
          ...kStore,
        ])
        .exportFunc();

    // dst == lhs != rhs: lhs is dead while rhs stays live in local 0.
    builder.addFunction(op.name + '_dst_eq_lhs_ne_rhs', kSig_v_v)
        .addLocals(kWasmS128, 1)
        .addBody([
          ...wasmI32Const(32),
          ...kLoad0,
          ...kLoad16,
          kExprLocalTee, 0,
          ...narrow,
          ...kStore,
          ...wasmI32Const(48),
          kExprLocalGet, 0,
          ...kStore,
        ])
        .exportFunc();

    // dst == rhs != lhs: lhs stays live in local 0 while rhs is dead.
    builder.addFunction(op.name + '_dst_eq_rhs_ne_lhs', kSig_v_v)
        .addLocals(kWasmS128, 1)
        .addBody([
          ...wasmI32Const(32),
          ...kLoad0,
          kExprLocalTee, 0,
          ...kLoad16,
          ...narrow,
          ...kStore,
          ...wasmI32Const(48),
          kExprLocalGet, 0,
          ...kStore,
        ])
        .exportFunc();

    // dst, lhs, rhs all distinct: both operands stay live in locals.
    builder.addFunction(op.name + '_all_distinct', kSig_v_v)
        .addLocals(kWasmS128, 2)
        .addBody([
          ...wasmI32Const(32),
          ...kLoad0,
          kExprLocalTee, 0,
          ...kLoad16,
          kExprLocalTee, 1,
          ...narrow,
          ...kStore,
          ...wasmI32Const(48),
          kExprLocalGet, 0,
          ...kStore,
          ...wasmI32Const(64),
          kExprLocalGet, 1,
          ...kStore,
        ])
        .exportFunc();
  }

  const instance = builder.instantiate();
  const mem = new Uint8Array(instance.exports.mem.buffer);
  const view = new DataView(instance.exports.mem.buffer);

  function writeLanes(byteOffset, srcBits, values) {
    for (let i = 0; i < values.length; i++) {
      if (srcBits === 16) {
        view.setInt16(byteOffset + i * 2, values[i], true);
      } else {
        view.setInt32(byteOffset + i * 4, values[i], true);
      }
    }
  }

  function expectedBytes(srcBits, min, max, lhs, rhs) {
    const out = new Uint8Array(16);
    const outView = new DataView(out.buffer);
    const combined = [...lhs, ...rhs];
    for (let i = 0; i < combined.length; i++) {
      const clamped = Math.max(min, Math.min(max, combined[i]));
      if (srcBits === 16) {
        outView.setUint8(i, clamped & 0xff);
      } else {
        outView.setUint16(i * 2, clamped & 0xffff, true);
      }
    }
    return Array.from(out);
  }

  function readBytes(byteOffset) {
    return Array.from(mem.subarray(byteOffset, byteOffset + 16));
  }

  for (const op of ops) {
    writeLanes(0, op.srcBits, op.lhs);
    writeLanes(16, op.srcBits, op.rhs);
    const lhsBytes = readBytes(0);
    const rhsBytes = readBytes(16);
    const expectedSame = expectedBytes(op.srcBits, op.min, op.max, op.lhs, op.lhs);
    const expectedDiff = expectedBytes(op.srcBits, op.min, op.max, op.lhs, op.rhs);

    mem.fill(0, 32, 80);
    instance.exports[op.name + '_dst_eq_lhs_eq_rhs']();
    assertEquals(expectedSame, readBytes(32), op.name + '_dst_eq_lhs_eq_rhs');

    mem.fill(0, 32, 80);
    instance.exports[op.name + '_lhs_eq_rhs_ne_dst']();
    assertEquals(expectedSame, readBytes(32), op.name + '_lhs_eq_rhs_ne_dst');
    assertEquals(lhsBytes, readBytes(48), op.name + '_lhs_eq_rhs_ne_dst live');

    mem.fill(0, 32, 80);
    instance.exports[op.name + '_dst_eq_lhs_ne_rhs']();
    assertEquals(expectedDiff, readBytes(32), op.name + '_dst_eq_lhs_ne_rhs');
    assertEquals(rhsBytes, readBytes(48), op.name + '_dst_eq_lhs_ne_rhs live');

    mem.fill(0, 32, 80);
    instance.exports[op.name + '_dst_eq_rhs_ne_lhs']();
    assertEquals(expectedDiff, readBytes(32), op.name + '_dst_eq_rhs_ne_lhs');
    assertEquals(lhsBytes, readBytes(48), op.name + '_dst_eq_rhs_ne_lhs live');

    mem.fill(0, 32, 80);
    instance.exports[op.name + '_all_distinct']();
    assertEquals(expectedDiff, readBytes(32), op.name + '_all_distinct');
    assertEquals(lhsBytes, readBytes(48), op.name + '_all_distinct lhs live');
    assertEquals(rhsBytes, readBytes(64), op.name + '_all_distinct rhs live');
  }
})();
