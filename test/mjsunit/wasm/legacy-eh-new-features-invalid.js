// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-staging

// Test that combining legacy exception handling with staged (or newly shipped)
// Wasm features fails, while already-shipped legacy-compatible features remain
// allowed.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestLegacyEHWithStagedFeatureInvalid() {
  let builder = new WasmModuleBuilder();
  builder.addFunction('f', kSig_v_v).addBody([
    kExprTry, kWasmVoid,
    kExprEnd,
    ...wasmI64Const(1), ...wasmI64Const(2),
    ...wasmI64Const(3), ...wasmI64Const(4),
    kNumericPrefix, kExprI64Add128,
    kExprDrop, kExprDrop,
  ]);
  let bytes = builder.toBuffer();
  assertFalse(WebAssembly.validate(bytes));
  assertThrows(
      () => new WebAssembly.Module(bytes), WebAssembly.CompileError,
      /legacy exception handling cannot be used with feature 'wide_arithmetic'/);
})();
