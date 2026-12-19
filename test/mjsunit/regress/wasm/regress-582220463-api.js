// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --experimental-stack-trace-frames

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

function apiCallee() {
  let frames;
  print({
    toString() {
      frames = captureFrames();
      return '';
    }
  });
  return frames;
}

function sloppyCallee() {
  return captureFrames();
}

const builder = new WasmModuleBuilder();
const apiImport = builder.addImport('env', 'apiCallee', kSig_r_v);
const sloppyImport = builder.addImport('env', 'sloppyCallee', kSig_r_v);
builder.addFunction('wasmCallApi', kSig_r_v)
    .addBody([kExprCallFunction, apiImport])
    .exportFunc();
builder.addFunction('wasmCallSloppy', kSig_r_v)
    .addBody([kExprCallFunction, sloppyImport])
    .exportFunc();

const instance = builder.instantiate({env: {apiCallee, sloppyCallee}});

// Wasm and JS frames below a visible API frame (print) must be poisoned.
const apiPoisonedFrames = instance.exports.wasmCallApi();
assertEquals('captureFrames', apiPoisonedFrames[0].getFunctionName());
assertSame(captureFrames, apiPoisonedFrames[0].getFunction());
assertEquals('toString', apiPoisonedFrames[1].getFunctionName());
assertEquals('function', typeof apiPoisonedFrames[1].getFunction());
assertEquals('print', apiPoisonedFrames[2].getFunctionName());
assertEquals(undefined, apiPoisonedFrames[2].getFunction());
assertEquals(undefined, apiPoisonedFrames[2].getThis());
assertEquals('apiCallee', apiPoisonedFrames[3].getFunctionName());
assertEquals(undefined, apiPoisonedFrames[3].getFunction());
assertEquals(undefined, apiPoisonedFrames[3].getThis());
assertEquals('wasmCallApi', apiPoisonedFrames[4].getFunctionName());
assertEquals(undefined, apiPoisonedFrames[4].getThis());
assertEquals(undefined, apiPoisonedFrames[4].getFunction());

// Control: Wasm frame with only sloppy JS frames above it remains accessible.
const unpoisonedFrames = instance.exports.wasmCallSloppy();
assertEquals('wasmCallSloppy', unpoisonedFrames[2].getFunctionName());
assertSame(instance, unpoisonedFrames[2].getThis());
assertEquals('number', typeof unpoisonedFrames[2].getFunction());
