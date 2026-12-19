// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function captureFrames() {
  const prev = Error.prepareStackTrace;
  Error.prepareStackTrace = (e, frames) => frames;
  try {
    return new Error().stack;
  } finally {
    Error.prepareStackTrace = prev;
  }
}

function strictCallee() {
  'use strict';
  return captureFrames();
}

function sloppyCallee() {
  return captureFrames();
}

const builder = new WasmModuleBuilder();
const strictImport = builder.addImport('env', 'strictCallee', kSig_r_v);
const sloppyImport = builder.addImport('env', 'sloppyCallee', kSig_r_v);
const kSig_i_rii = makeSig([kWasmExternRef, kWasmI32, kWasmI32], [kWasmI32]);
const getInt32Import = builder.addImport('env', 'getInt32', kSig_i_rii);
builder.addFunction('wasmCallStrict', kSig_r_v)
    .addBody([kExprCallFunction, strictImport])
    .exportFunc();
builder.addFunction('wasmCallSloppy', kSig_r_v)
    .addBody([kExprCallFunction, sloppyImport])
    .exportFunc();
builder.addFunction('wasmCallBuiltin', kSig_i_rii)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprLocalGet, 2,
      kExprCallFunction, getInt32Import,
    ])
    .exportFunc();

const instance = builder.instantiate({
  env: {
    strictCallee,
    sloppyCallee,
    getInt32: Function.prototype.call.bind(DataView.prototype.getInt32),
  },
});

// Wasm frame below a strict JS frame must be poisoned.
const poisonedFrames = instance.exports.wasmCallStrict();
assertEquals('captureFrames', poisonedFrames[0].getFunctionName());
assertSame(captureFrames, poisonedFrames[0].getFunction());
assertSame(globalThis, poisonedFrames[0].getThis());

assertEquals('strictCallee', poisonedFrames[1].getFunctionName());
assertEquals(undefined, poisonedFrames[1].getFunction());
assertEquals(undefined, poisonedFrames[1].getThis());

assertEquals('wasmCallStrict', poisonedFrames[2].getFunctionName());
assertEquals(undefined, poisonedFrames[2].getThis());
assertEquals(undefined, poisonedFrames[2].getFunction());

// Control: Wasm frame with only sloppy JS frames above it remains accessible.
const unpoisonedFrames = instance.exports.wasmCallSloppy();
assertEquals('wasmCallSloppy', unpoisonedFrames[2].getFunctionName());
assertSame(instance, unpoisonedFrames[2].getThis());
assertEquals('number', typeof unpoisonedFrames[2].getFunction());

// Wasm-inlined native JS builtins (AppendBuiltinFrame) must poison the builtin
// frame, Wasm frames below it, and sloppy JS callers below the Wasm frame,
// matching uninlined builtin calls.
%WasmTierUpFunction(instance.exports.wasmCallBuiltin);
function callBuiltinViaWasm() {
  instance.exports.wasmCallBuiltin(null, 0, 0);
  assertUnreachable();
}
let builtinPoisonedFrames;
{
  const prev = Error.prepareStackTrace;
  Error.prepareStackTrace = (e, frames) => frames;
  try {
    callBuiltinViaWasm();
  } catch (e) {
    builtinPoisonedFrames = e.stack;
  } finally {
    Error.prepareStackTrace = prev;
  }
}
assertEquals(
    'DataView.prototype.getInt32',
    builtinPoisonedFrames[0].getFunctionName());
assertEquals(undefined, builtinPoisonedFrames[0].getFunction());
assertEquals(undefined, builtinPoisonedFrames[0].getThis());
assertEquals('wasmCallBuiltin', builtinPoisonedFrames[1].getFunctionName());
assertEquals(undefined, builtinPoisonedFrames[1].getFunction());
assertEquals(undefined, builtinPoisonedFrames[1].getThis());
assertEquals('callBuiltinViaWasm', builtinPoisonedFrames[2].getFunctionName());
assertEquals(undefined, builtinPoisonedFrames[2].getFunction());
assertEquals(undefined, builtinPoisonedFrames[2].getThis());
