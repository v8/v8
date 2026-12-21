// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --correctness-fuzzer-suppressions --allow-natives-syntax

// Verify that --correctness-fuzzer-suppressions canonicalizes NaN bit patterns
// crossing the JS-to-Wasm boundary so differential fuzzing does not observe
// varying JS NaN payloads or signs.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function f64FromBits(bits) {
  const buf = new ArrayBuffer(8);
  new BigUint64Array(buf)[0] = bits;
  return new Float64Array(buf)[0];
}

const customHoleNaN = f64FromBits(0xfff7fffffff7ffffn);
const customUndefinedNaN = f64FromBits(0xfff6fffffff6ffffn);
const customNegQuietNaN = f64FromBits(0xffffffffffffffffn);
const customPosPayloadNaN = f64FromBits(0x7ff8123456789abcn);

// Start with null and shift it out to keep the array in PACKED_ELEMENTS.
// Storing into a FixedDoubleArray (PACKED_DOUBLE_ELEMENTS) would silence or
// canonicalize the NaNs before Wasm ever sees them.
const numberNaNs = [
  null,
  NaN,
  -NaN,
  +undefined,
  -undefined,
  [-undefined][0],
  [-NaN][0],
  [+undefined][0],
  0 / 0,
  customHoleNaN,
  customUndefinedNaN,
  customNegQuietNaN,
  customPosPayloadNaN,
];
numberNaNs.shift();

const allNaNs = [
  ...numberNaNs,
  undefined,
  {valueOf() { return -undefined; }},
  {valueOf() { return customPosPayloadNaN; }},
];

let jsReturnValue = NaN;
let jsExceptionToThrow = null;

const tagF32 = new WebAssembly.Tag({parameters: ['f32']});
const tagF64 = new WebAssembly.Tag({parameters: ['f64']});
const globalF32 = new WebAssembly.Global({value: 'f32', mutable: true}, 0);
const globalF64 = new WebAssembly.Global({value: 'f64', mutable: true}, 0);

const builder = new WasmModuleBuilder();
const impF32 = builder.addImport('m', 'getF32', makeSig([], [kWasmF32]));
const impF64 = builder.addImport('m', 'getF64', makeSig([], [kWasmF64]));
const impThrow = builder.addImport('m', 'doThrow', kSig_v_v);
const impTagF32 = builder.addImportedTag('m', 'tagF32', kSig_v_f);
const impTagF64 = builder.addImportedTag('m', 'tagF64', kSig_v_d);
const impMutGlobalF32 =
    builder.addImportedGlobal('m', 'mutF32', kWasmF32, true);
const impMutGlobalF64 =
    builder.addImportedGlobal('m', 'mutF64', kWasmF64, true);
const impRawGlobalF32 =
    builder.addImportedGlobal('m', 'rawF32', kWasmF32, false);
const impRawGlobalF64 =
    builder.addImportedGlobal('m', 'rawF64', kWasmF64, false);

builder.addFunction('f32Bits', kSig_i_f)
    .addBody([kExprLocalGet, 0, kExprI32ReinterpretF32])
    .exportFunc();

builder.addFunction('f64Bits', makeSig([kWasmF64], [kWasmI64]))
    .addBody([kExprLocalGet, 0, kExprI64ReinterpretF64])
    .exportFunc();

builder.addFunction('demoteBits', makeSig([kWasmF64], [kWasmI32]))
    .addBody([kExprLocalGet, 0, kExprF32ConvertF64, kExprI32ReinterpretF32])
    .exportFunc();

builder.addFunction('callImpF32Bits', kSig_i_v)
    .addBody([kExprCallFunction, impF32, kExprI32ReinterpretF32])
    .exportFunc();

builder.addFunction('callImpF64Bits', makeSig([], [kWasmI64]))
    .addBody([kExprCallFunction, impF64, kExprI64ReinterpretF64])
    .exportFunc();

builder.addFunction('getMutF32Bits', kSig_i_v)
    .addBody([kExprGlobalGet, impMutGlobalF32, kExprI32ReinterpretF32])
    .exportFunc();

builder.addFunction('getMutF64Bits', makeSig([], [kWasmI64]))
    .addBody([kExprGlobalGet, impMutGlobalF64, kExprI64ReinterpretF64])
    .exportFunc();

builder.addFunction('getRawF32Bits', kSig_i_v)
    .addBody([kExprGlobalGet, impRawGlobalF32, kExprI32ReinterpretF32])
    .exportFunc();

builder.addFunction('getRawF64Bits', makeSig([], [kWasmI64]))
    .addBody([kExprGlobalGet, impRawGlobalF64, kExprI64ReinterpretF64])
    .exportFunc();

builder.addFunction('catchF32Bits', kSig_i_v)
    .addBody([
      kExprBlock, kWasmF32,
      kExprTryTable, kWasmVoid, 1, kCatchNoRef, impTagF32, 0,
      kExprCallFunction, impThrow,
      kExprEnd,
      kExprUnreachable,
      kExprEnd,
      kExprI32ReinterpretF32,
    ])
    .exportFunc();

builder.addFunction('catchF64Bits', makeSig([], [kWasmI64]))
    .addBody([
      kExprBlock, kWasmF64,
      kExprTryTable, kWasmVoid, 1, kCatchNoRef, impTagF64, 0,
      kExprCallFunction, impThrow,
      kExprEnd,
      kExprUnreachable,
      kExprEnd,
      kExprI64ReinterpretF64,
    ])
    .exportFunc();

const imports = {
  m: {
    getF32: () => jsReturnValue,
    getF64: () => jsReturnValue,
    doThrow: () => { throw jsExceptionToThrow; },
    tagF32,
    tagF64,
    mutF32: globalF32,
    mutF64: globalF64,
    rawF32: -undefined,
    rawF64: customPosPayloadNaN,
  },
};

const module = builder.toModule();
const {
  f32Bits,
  f64Bits,
  demoteBits,
  callImpF32Bits,
  callImpF64Bits,
  getMutF32Bits,
  getMutF64Bits,
  getRawF32Bits,
  getRawF64Bits,
  catchF32Bits,
  catchF64Bits,
} = new WebAssembly.Instance(module, imports).exports;

const u32 = x => x >>> 0;
const u64 = x => BigInt.asUintN(64, x);

const kCanonF32 = 0x7fc00000;
const kCanonF64 = 0x7ff8000000000000n;

// 1. Generic JS-to-Wasm wrappers.
for (const v of allNaNs) {
  assertEquals(kCanonF32, u32(f32Bits(v)));
  assertEquals(kCanonF64, u64(f64Bits(v)));
  assertEquals(kCanonF32, u32(demoteBits(v)));
}

// 2. Compiled (tiered-up) and inlined JS-to-Wasm wrappers (HeapNumber path).
// Sibling tests run this file with --wasm-wrapper-tiering-budget=1 and
// --no-turbolev to cover tiered-up wrappers and legacy TurboFan inlining. The
// stress variant covers --no-wasm-generic-wrapper.
function callF32(x) { return f32Bits(x); }
function callF64(x) { return f64Bits(x); }
function callDemote(x) { return demoteBits(x); }
%PrepareFunctionForOptimization(callF32);
%PrepareFunctionForOptimization(callF64);
%PrepareFunctionForOptimization(callDemote);
for (let i = 0; i < 200; i++) {
  const v = numberNaNs[i % numberNaNs.length];
  assertEquals(kCanonF32, u32(callF32(v)));
  assertEquals(kCanonF64, u64(callF64(v)));
  assertEquals(kCanonF32, u32(callDemote(v)));
}
%OptimizeFunctionOnNextCall(callF32);
%OptimizeFunctionOnNextCall(callF64);
%OptimizeFunctionOnNextCall(callDemote);
for (const v of numberNaNs) {
  assertEquals(kCanonF32, u32(callF32(v)));
  assertEquals(kCanonF64, u64(callF64(v)));
  assertEquals(kCanonF32, u32(callDemote(v)));
}
// Also check non-HeapNumber fallback on tiered-up wrapper.
for (const v of allNaNs) {
  assertEquals(kCanonF32, u32(f32Bits(v)));
  assertEquals(kCanonF64, u64(f64Bits(v)));
}

// 3. Wasm-to-JS wrappers (tiered up under --wasm-wrapper-tiering-budget=1).
for (let i = 0; i < 200; i++) {
  jsReturnValue = allNaNs[i % allNaNs.length];
  assertEquals(kCanonF32, u32(callImpF32Bits()));
  assertEquals(kCanonF64, u64(callImpF64Bits()));
}

// 4. WebAssembly.Global (setter, constructor, and raw-number import).
assertEquals(kCanonF32, u32(getRawF32Bits()));
assertEquals(kCanonF64, u64(getRawF64Bits()));
for (const v of allNaNs) {
  globalF32.value = v;
  globalF64.value = v;
  assertEquals(kCanonF32, u32(getMutF32Bits()));
  assertEquals(kCanonF64, u64(getMutF64Bits()));
}
for (const v of numberNaNs) {
  const g32 = new WebAssembly.Global({value: 'f32', mutable: true}, v);
  const g64 = new WebAssembly.Global({value: 'f64', mutable: true}, v);
  const inst = new WebAssembly.Instance(module, {
    m: {...imports.m, mutF32: g32, mutF64: g64, rawF32: v, rawF64: v},
  });
  assertEquals(kCanonF32, u32(inst.exports.getMutF32Bits()));
  assertEquals(kCanonF64, u64(inst.exports.getMutF64Bits()));
  assertEquals(kCanonF32, u32(inst.exports.getRawF32Bits()));
  assertEquals(kCanonF64, u64(inst.exports.getRawF64Bits()));
}

// 5. WebAssembly.Exception.
for (const v of allNaNs) {
  // Skip undefined: ToF32/ToF64 leave the default 0 instead of converting to
  // NaN (pre-existing WebAssembly.Exception behavior).
  if (v === undefined) continue;
  jsExceptionToThrow = new WebAssembly.Exception(tagF32, [v]);
  assertEquals(kCanonF32, u32(catchF32Bits()));
  jsExceptionToThrow = new WebAssembly.Exception(tagF64, [v]);
  assertEquals(kCanonF64, u64(catchF64Bits()));
}

// 6. Non-NaN values (including -0 and infinities) keep exact bits.
const nonNaNs = [0, -0, 1.5, -42, Infinity, -Infinity];
for (const v of nonNaNs) {
  const dv = new DataView(new ArrayBuffer(8));
  dv.setFloat32(0, v, true);
  const expected32 = dv.getUint32(0, true);
  dv.setFloat64(0, v, true);
  const expected64 = dv.getBigUint64(0, true);
  assertEquals(expected32, u32(callF32(v)));
  assertEquals(expected64, u64(callF64(v)));
  jsReturnValue = v;
  assertEquals(expected32, u32(callImpF32Bits()));
  assertEquals(expected64, u64(callImpF64Bits()));
  globalF32.value = v;
  globalF64.value = v;
  assertEquals(expected32, u32(getMutF32Bits()));
  assertEquals(expected64, u64(getMutF64Bits()));
}

// 7. Float-returning well-known imports. Liftoff calls them through the
// Wasm-to-JS wrapper, while Turboshaft inlines them. Both must canonicalize.
(function testWellKnownImports() {
  const kSig_f_rii = makeSig([kWasmExternRef, kWasmI32, kWasmI32], [kWasmF32]);
  const kSig_d_rii = makeSig([kWasmExternRef, kWasmI32, kWasmI32], [kWasmF64]);
  const builder = new WasmModuleBuilder();
  const impSqrt = builder.addImport('m', 'sqrt', kSig_d_d);
  const impGetFloat32 = builder.addImport('m', 'getFloat32', kSig_f_rii);
  const impGetFloat64 = builder.addImport('m', 'getFloat64', kSig_d_rii);
  builder.addFunction('sqrtBits', makeSig([kWasmF64], [kWasmI64]))
      .addBody([
        kExprLocalGet, 0,
        kExprCallFunction, impSqrt,
        kExprI64ReinterpretF64,
      ])
      .exportFunc();
  builder.addFunction('getFloat32Bits', makeSig([kWasmExternRef], [kWasmI32]))
      .addBody([
        kExprLocalGet, 0,
        kExprI32Const, 0,
        kExprI32Const, 1,
        kExprCallFunction, impGetFloat32,
        kExprI32ReinterpretF32,
      ])
      .exportFunc();
  builder.addFunction('getFloat64Bits', makeSig([kWasmExternRef], [kWasmI64]))
      .addBody([
        kExprLocalGet, 0,
        kExprI32Const, 0,
        kExprI32Const, 1,
        kExprCallFunction, impGetFloat64,
        kExprI64ReinterpretF64,
      ])
      .exportFunc();
  const {sqrtBits, getFloat32Bits, getFloat64Bits} = builder.instantiate({
    m: {
      sqrt: Math.sqrt,
      getFloat32: Function.prototype.call.bind(DataView.prototype.getFloat32),
      getFloat64: Function.prototype.call.bind(DataView.prototype.getFloat64),
    },
  }).exports;

  const dv = new DataView(new ArrayBuffer(8));
  function check() {
    assertEquals(kCanonF64, u64(sqrtBits(-1)));
    assertEquals(0x4000000000000000n, u64(sqrtBits(4)));
    // Write arbitrary NaN payloads via integer setters.
    dv.setUint32(0, 0xffc12345, true);
    assertEquals(kCanonF32, u32(getFloat32Bits(dv)));
    dv.setBigUint64(0, 0xfff8123456789abcn, true);
    assertEquals(kCanonF64, u64(getFloat64Bits(dv)));
  }
  check();
  %WasmTierUpFunction(sqrtBits);
  %WasmTierUpFunction(getFloat32Bits);
  %WasmTierUpFunction(getFloat64Bits);
  check();
})();
