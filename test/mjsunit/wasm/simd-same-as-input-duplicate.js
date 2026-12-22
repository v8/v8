// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --no-enable-avx

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();

// Non-AVX I32x4ExtMul: must compute pmulhw before pmullw clobbers dst == src2.
builder.addFunction('extMulSelf', kSig_i_i)
    .addLocals(kWasmS128, 1)
    .addBody([
      kExprLocalGet, 0, ...SimdInstr(kExprI16x8Splat), kExprLocalTee, 1,
      kExprLocalGet, 1, ...SimdInstr(kExprI32x4ExtMulLowI16x8S),
      ...SimdInstr(kExprI32x4ExtractLane), 0,
    ])
    .exportFunc();

// Non-AVX Pshufb: dst == src == mask skips movaps and runs pshufb r, r.
builder.addFunction('relaxedSwizzleSelf', kSig_i_i)
    .addLocals(kWasmS128, 1)
    .addBody([
      kExprLocalGet, 0, ...SimdInstr(kExprI8x16Splat), kExprLocalTee, 1,
      kExprLocalGet, 1, kSimdPrefix, ...kExprI8x16RelaxedSwizzle,
      ...SimdInstr(kExprI8x16ExtractLaneU), 0,
    ])
    .exportFunc();

// S8x16TransposeLow/High with InputCount() == 2 and dst == in[0] == in[1]:
// the identity shuffle is lowered via SetRename(y, x) after the outer shuffle
// selects the 2-input form, so input 1 must be read before shifting dst.
// Extract the top lane so WasmShuffleReducer keeps the full 16-byte shuffle.
const kIdentityShuffle = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15];
const kTransposeLow = [
  0, 16, 2, 18, 4, 20, 6, 22, 8, 24, 10, 26, 12, 28, 14, 30,
];
const kTransposeHigh = [
  1, 17, 3, 19, 5, 21, 7, 23, 9, 25, 11, 27, 13, 29, 15, 31,
];
for (const [name, mask] of [
  ['transposeLowSelf', kTransposeLow],
  ['transposeHighSelf', kTransposeHigh],
]) {
  builder.addFunction(name, kSig_i_i)
      .addLocals(kWasmS128, 2)
      .addBody([
        kExprLocalGet, 0, ...SimdInstr(kExprI16x8Splat), kExprLocalTee, 1,
        kExprLocalGet, 1, ...SimdInstr(kExprI8x16Shuffle), ...kIdentityShuffle,
        kExprLocalSet, 2,
        kExprLocalGet, 1, kExprLocalGet, 2,
        ...SimdInstr(kExprI8x16Shuffle), ...mask,
        ...SimdInstr(kExprI16x8ExtractLaneU), 7,
      ])
      .exportFunc();
}

const exports = builder.instantiate().exports;
const {extMulSelf, relaxedSwizzleSelf, transposeLowSelf, transposeHighSelf} =
    exports;
function check() {
  assertEquals(0x1000000, extMulSelf(0x1000));
  assertEquals(3, relaxedSwizzleSelf(3));
  assertEquals(0x0101, transposeLowSelf(0x0201));
  assertEquals(0x0202, transposeHighSelf(0x0201));
}
check();
for (const fn of Object.values(exports)) %WasmTierUpFunction(fn);
check();
