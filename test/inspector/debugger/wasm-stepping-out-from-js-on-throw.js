// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

utils.load('test/inspector/wasm-inspector-test.js');

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests Debugger.stepOut from JS to a Wasm caller when exceptions are ' +
    'thrown.');

session.setupScriptMap();

const builder = new WasmModuleBuilder();
const impCallee = builder.addImport('env', 'callee', kSig_v_v);
builder.addFunction('wasmCaller', kSig_v_v)
    .addBody([
      kExprCallFunction,
      impCallee,
      kExprNop,
    ])
    .exportAs('wasmCaller');

builder.addFunction('wasmRethrowCaller', kSig_v_v)
    .addBody([
      kExprTry,
      kWasmVoid,
      kExprCallFunction,
      impCallee,
      kExprCatchAll,
      kExprRethrow,
      0,
      kExprEnd,
    ])
    .exportAs('wasmRethrowCaller');

const wasmBytes = JSON.stringify(builder.toArray());

const source = `
const wasmBytes = new Uint8Array(${wasmBytes});
let wasmModule;
function instantiate(callee, exportName = 'wasmCaller') {
  const exports = new WebAssembly.Instance(wasmModule, {env: {callee}}).exports;
  return exports[exportName];
}

function throwAndCatch() {
  try {
    throw new Error('local');
  } catch (e) {
  }
}

function jsCalleeLocalCatch() {
  try {
    debugger;
    throw new Error('direct-local');
  } catch (e) {
  }
}

function jsCalleeCallsThrowAndCatch() {
  debugger;
  throwAndCatch();
}

function jsCalleeFinallyReturn() {
  try {
    debugger;
    throw new Error('finally-return');
  } finally {
    return;
  }
}

function jsCalleeThroughFinally() {
  try {
    debugger;
    throw new Error('through-finally');
  } finally {
    globalThis.wasmFinallyRan = true;
  }
}

let callLocalCatch;
let callCalleeLocalCatch;
let callFinallyReturn;
let callThroughFinally;
let callWasmRethrow;

function setup() {
  wasmModule = new WebAssembly.Module(wasmBytes);
  callLocalCatch = instantiate(jsCalleeLocalCatch);
  callCalleeLocalCatch = instantiate(jsCalleeCallsThrowAndCatch);
  callFinallyReturn = instantiate(jsCalleeFinallyReturn);
  callThroughFinally = instantiate(jsCalleeThroughFinally);
  callWasmRethrow = instantiate(jsCalleeThroughFinally, 'wasmRethrowCaller');
}

function outerCatchAroundWasm() {
  try {
    callThroughFinally();
  } catch (e) {
    let caught = e.message;
    return caught;
  }
}

function outerCatchAroundWasmRethrow() {
  try {
    callWasmRethrow();
  } catch (e) {
    let caughtRethrow = e.message;
    return caughtRethrow;
  }
}
`;

contextGroup.addScript(source, 0, 0, 'test.js');

async function testStepOut(expression) {
  InspectorTest.log(`Running ${expression}:`);
  let paused = Protocol.Debugger.oncePaused();
  const evalPromise = Protocol.Runtime.evaluate({expression});
  const p1 = await paused;
  InspectorTest.log(`Paused in ${p1.params.callFrames[0].functionName}:`);
  await session.logSourceLocation(p1.params.callFrames[0].location);

  paused = Protocol.Debugger.oncePaused();
  Protocol.Debugger.stepOut();
  const result = await Promise.race([
    paused.then(msg => ({type: 'paused', msg})),
    evalPromise.then(() => ({type: 'finished'})),
  ]);
  if (result.type === 'paused') {
    const frame = result.msg.params.callFrames[0];
    InspectorTest.log(`Paused after stepOut in ${frame.functionName}:`);
    await session.logSourceLocation(frame.location);
    await Protocol.Debugger.resume();
    await evalPromise;
  } else {
    InspectorTest.log('Finished without pausing after stepOut.');
    await Protocol.Debugger.disable();
    await Protocol.Debugger.enable();
  }
}

(async () => {
  await Protocol.Debugger.enable();
  const setupPromise = Protocol.Runtime.evaluate({expression: 'setup()'});
  await Protocol.Debugger.onceScriptParsed(2);
  await setupPromise;

  await testStepOut('callLocalCatch()');
  await testStepOut('callCalleeLocalCatch()');
  await testStepOut('callFinallyReturn()');
  await testStepOut('outerCatchAroundWasm()');
  await testStepOut('outerCatchAroundWasmRethrow()');
  InspectorTest.completeTest();
})();
