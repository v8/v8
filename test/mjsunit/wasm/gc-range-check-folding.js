// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const kBoundaryIndices = [
  -0x80000000, -2, -1, 0, 1, 3, 4, 5, 6, 0x7fffffff,
];

function check(fn, argsList, expectedFn) {
  for (const args of argsList) {
    assertEquals(expectedFn(...args), fn(...args));
  }
}

(function TestArrayLengthRangeChecks() {
  const builder = new WasmModuleBuilder();
  const arr = builder.addArray(kWasmI32);

  builder.addFunction('make', makeSig([], [wasmRefType(arr)]))
      .addBody([
        ...wasmI32Const(10), ...wasmI32Const(20), ...wasmI32Const(30),
        ...wasmI32Const(40),
        kGCPrefix, kExprArrayNewFixed, arr, 4,
      ])
      .exportFunc();

  builder.addFunction('makeEmpty', makeSig([], [wasmRefType(arr)]))
      .addBody([kExprI32Const, 0, kGCPrefix, kExprArrayNewDefault, arr])
      .exportFunc();

  // (idx <s 0) | (len <=s idx) -> !(idx <u len); false branch accesses array.get.
  builder.addFunction('orLeGet', makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprLocalGet, 1, kExprI32Const, 0, kExprI32LtS,
        kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprLocalGet, 1, kExprI32LeS,
        kExprI32Ior,
        kExprIf, kWasmI32,
          ...wasmI32Const(-1),
        kExprElse,
          kExprLocalGet, 0, kExprLocalGet, 1, kGCPrefix, kExprArrayGet, arr,
        kExprEnd,
      ])
      .exportFunc();

  // Commuted with (idx <=s -1) | (len <s idx) -> !(idx <=u len).
  builder.addFunction('orLtCommuted', makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprLocalGet, 1, kExprI32LtS,
        kExprLocalGet, 1, ...wasmI32Const(-1), kExprI32LeS,
        kExprI32Ior,
      ])
      .exportFunc();

  // (0 <=s idx) & (idx <s len) -> idx <u len; true branch accesses array.get.
  builder.addFunction('andLtGet', makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprI32Const, 0, kExprLocalGet, 1, kExprI32LeS,
        kExprLocalGet, 1, kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprI32LtS,
        kExprI32And,
        kExprIf, kWasmI32,
          kExprLocalGet, 0, kExprLocalGet, 1, kGCPrefix, kExprArrayGet, arr,
        kExprElse,
          ...wasmI32Const(-1),
        kExprEnd,
      ])
      .exportFunc();

  // Commuted with (-1 <s idx) & (idx <=s len) -> idx <=u len.
  builder.addFunction('andLeCommuted', makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprLocalGet, 1, kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprI32LeS,
        ...wasmI32Const(-1), kExprLocalGet, 1, kExprI32LtS,
        kExprI32And,
      ])
      .exportFunc();

  // Negated form via i32.eqz feeding branch -> array.get.
  builder.addFunction('eqzOrLeGet', makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprLocalGet, 1, kExprI32Const, 0, kExprI32LtS,
        kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprLocalGet, 1, kExprI32LeS,
        kExprI32Ior,
        kExprI32Eqz,
        kExprIf, kWasmI32,
          kExprLocalGet, 0, kExprLocalGet, 1, kGCPrefix, kExprArrayGet, arr,
        kExprElse,
          ...wasmI32Const(-1),
        kExprEnd,
      ])
      .exportFunc();

  // (idx <s 0) | (len <s idx) -> !(idx <=u len); false branch only guarantees
  // idx <=u len, so array.get MUST still trap at idx == len.
  builder.addFunction('orLtTrapGet', makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprLocalGet, 1, kExprI32Const, 0, kExprI32LtS,
        kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprLocalGet, 1, kExprI32LtS,
        kExprI32Ior,
        kExprIf, kWasmI32,
          ...wasmI32Const(-1),
        kExprElse,
          kExprLocalGet, 0, kExprLocalGet, 1, kGCPrefix, kExprArrayGet, arr,
        kExprEnd,
      ])
      .exportFunc();

  // (0 <=s idx) & (idx <=s len) -> idx <=u len; true branch must still trap
  // at idx == len.
  builder.addFunction('andLeTrapGet', makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprI32Const, 0, kExprLocalGet, 1, kExprI32LeS,
        kExprLocalGet, 1, kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprI32LeS,
        kExprI32And,
        kExprIf, kWasmI32,
          kExprLocalGet, 0, kExprLocalGet, 1, kGCPrefix, kExprArrayGet, arr,
        kExprElse,
          ...wasmI32Const(-1),
        kExprEnd,
      ])
      .exportFunc();

  const exports = builder.instantiate().exports;
  const a = exports.make();
  const a0 = exports.makeEmpty();
  const values = [10, 20, 30, 40];
  const args = [
    ...kBoundaryIndices.map(i => [a, i]),
    ...kBoundaryIndices.map(i => [a0, i]),
  ];

  check(exports.orLeGet, args,
      (arrVal, i) => (arrVal === a && i >= 0 && i < 4) ? values[i] : -1);
  check(exports.orLtCommuted, args,
      (arrVal, i) => (i < 0 || (arrVal === a ? 4 : 0) < i) ? 1 : 0);
  check(exports.andLtGet, args,
      (arrVal, i) => (arrVal === a && i >= 0 && i < 4) ? values[i] : -1);
  check(exports.andLeCommuted, args,
      (arrVal, i) => (i >= 0 && i <= (arrVal === a ? 4 : 0)) ? 1 : 0);
  check(exports.eqzOrLeGet, args,
      (arrVal, i) => (arrVal === a && i >= 0 && i < 4) ? values[i] : -1);

  for (const fn of [exports.orLtTrapGet, exports.andLeTrapGet]) {
    for (const i of kBoundaryIndices) {
      if (i === 4) {
        assertTraps(kTrapArrayOutOfBounds, () => fn(a, i));
      } else {
        assertEquals((i >= 0 && i < 4) ? values[i] : -1, fn(a, i));
      }
      if (i === 0) {
        assertTraps(kTrapArrayOutOfBounds, () => fn(a0, i));
      } else {
        assertEquals(-1, fn(a0, i));
      }
    }
  }
})();

(function TestUnknownSignBoundsSoundness() {
  const builder = new WasmModuleBuilder();
  const arr = builder.addArray(kWasmI32);

  builder.addFunction('make', makeSig([], [wasmRefType(arr)]))
      .addBody([kExprI32Const, 0, kGCPrefix, kExprArrayNewDefault, arr])
      .exportFunc();

  // Include a WasmGC op (array.len) so WasmGCOptimizePhase runs on these
  // functions, verifying non-ArrayLengthOp upper bounds are never folded.
  builder.addFunction('unknownSignOr',
                      makeSig([wasmRefType(arr), kWasmI32, kWasmI32], [kWasmI32]))
      .addBody([
        kExprLocalGet, 1, kExprI32Const, 0, kExprI32LtS,
        kExprLocalGet, 2, kExprLocalGet, 1, kExprI32LeS,
        kExprI32Ior,
        kExprLocalGet, 0, kGCPrefix, kExprArrayLen,
        kExprI32Add,
      ])
      .exportFunc();

  builder.addFunction('unknownSignAnd',
                      makeSig([wasmRefType(arr), kWasmI32, kWasmI32], [kWasmI32]))
      .addBody([
        kExprI32Const, 0, kExprLocalGet, 1, kExprI32LeS,
        kExprLocalGet, 1, kExprLocalGet, 2, kExprI32LtS,
        kExprI32And,
        kExprLocalGet, 0, kGCPrefix, kExprArrayLen,
        kExprI32Add,
      ])
      .exportFunc();

  builder.addFunction('negConstLenOr',
                      makeSig([wasmRefType(arr), kWasmI32], [kWasmI32]))
      .addBody([
        kExprLocalGet, 1, kExprI32Const, 0, kExprI32LtS,
        ...wasmI32Const(-5), kExprLocalGet, 1, kExprI32LeS,
        kExprI32Ior,
        kExprLocalGet, 0, kGCPrefix, kExprArrayLen,
        kExprI32Add,
      ])
      .exportFunc();

  const exports = builder.instantiate().exports;
  const a0 = exports.make();
  const lens = [-0x80000000, -5, -1, 0, 4, 0x7fffffff];
  const pairs = [];
  for (const len of lens) {
    for (const idx of kBoundaryIndices) {
      pairs.push([a0, idx, len]);
    }
  }

  check(exports.unknownSignOr, pairs,
      (_a, idx, len) => (idx < 0 || len <= idx) ? 1 : 0);
  check(exports.unknownSignAnd, pairs,
      (_a, idx, len) => (0 <= idx && idx < len) ? 1 : 0);
  check(exports.negConstLenOr, kBoundaryIndices.map(i => [a0, i]),
      (_a, i) => (i < 0 || -5 <= i) ? 1 : 0);
})();
