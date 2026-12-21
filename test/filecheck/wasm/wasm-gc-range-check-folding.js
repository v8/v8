// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --trace-turbo-graph --no-liftoff --no-wasm-lazy-compilation
// Flags: --no-wasm-assert-types

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const Arr = 0;

function compile(name, sig, body) {
  let builder = new WasmModuleBuilder();
  builder.addArray(kWasmI32);
  builder.addFunction(name, sig).addBody(body);
  builder.toModule();
}

// `(idx <s 0) | (arr.len <=s idx)` folds to `!(idx <u arr.len)`, which
// MachineOptimizationReducer flips on the branch and ValueNumberingReducer +
// BranchEliminationReducer use to eliminate the follow-up array.get TrapIf.
//
// CHECK-LABEL: Begin compiling method orLeGet using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftWasmOptimize
// CHECK-NOT: WordBinop({{.*}})[BitwiseOr
// CHECK: [[CMP:[0-9]+]]: Comparison({{.*}})[UnsignedLessThan, Word32]
// CHECK: Branch(#[[CMP]])[
// CHECK-NOT: TrapIf(
// CHECK: Return(
compile('orLeGet', makeSig([wasmRefType(Arr), kWasmI32], [kWasmI32]), [
  kExprLocalGet, 1, kExprI32Const, 0, kExprI32LtS,
  kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprLocalGet, 1, kExprI32LeS,
  kExprI32Ior,
  kExprIf, kWasmI32,
    ...wasmI32Const(-1),
  kExprElse,
    kExprLocalGet, 0, kExprLocalGet, 1, kGCPrefix, kExprArrayGet, Arr,
  kExprEnd,
]);

// `(0 <=s idx) & (idx <s arr.len)` folds directly to `idx <u arr.len` and
// eliminates the follow-up array.get TrapIf.
//
// CHECK-LABEL: Begin compiling method andLtGet using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftWasmOptimize
// CHECK-NOT: WordBinop({{.*}})[BitwiseAnd
// CHECK: [[CMP2:[0-9]+]]: Comparison({{.*}})[UnsignedLessThan, Word32]
// CHECK: Branch(#[[CMP2]])[
// CHECK-NOT: TrapIf(
// CHECK: Return(
compile('andLtGet', makeSig([wasmRefType(Arr), kWasmI32], [kWasmI32]), [
  kExprI32Const, 0, kExprLocalGet, 1, kExprI32LeS,
  kExprLocalGet, 1, kExprLocalGet, 0, kGCPrefix, kExprArrayLen, kExprI32LtS,
  kExprI32And,
  kExprIf, kWasmI32,
    kExprLocalGet, 0, kExprLocalGet, 1, kGCPrefix, kExprArrayGet, Arr,
  kExprElse,
    ...wasmI32Const(-1),
  kExprEnd,
]);

// Unknown-sign upper bound must NOT fold to an unsigned comparison (even when
// the function uses WasmGC ops so WasmGCOptimizePhase runs).
//
// CHECK-LABEL: Begin compiling method unknownSignOr using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftWasmOptimize
// CHECK-NOT: Comparison({{.*}})[UnsignedLessThan
// CHECK: WordBinop({{.*}})[BitwiseOr
// CHECK: Return(
compile('unknownSignOr', makeSig([wasmRefType(Arr), kWasmI32, kWasmI32], [kWasmI32]), [
  kExprLocalGet, 1, kExprI32Const, 0, kExprI32LtS,
  kExprLocalGet, 2, kExprLocalGet, 1, kExprI32LeS,
  kExprI32Ior,
  kExprLocalGet, 0, kGCPrefix, kExprArrayLen,
  kExprI32Add,
]);
