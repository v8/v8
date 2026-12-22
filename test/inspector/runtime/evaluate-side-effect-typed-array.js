// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that side-effect-free evaluate blocks writes through temporary ' +
    'TypedArrays aliasing pre-existing buffers.');

contextGroup.addScript(`
  const victimBuf = new ArrayBuffer(16);
  const victimTA = new Uint8Array(victimBuf);
  const onHeapTA = new Uint8Array(4);
  const wasmMem = new WebAssembly.Memory({initial: 1});
  const wasmMemUntouched = new WebAssembly.Memory({initial: 1});
  wasmMem.buffer;
`);

async function check(expression, verifyExpr) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    throwOnSideEffect: true,
  });
  let status = result.exceptionDetails ? 'throws' : 'ok';
  if (verifyExpr) {
    const verify = await Protocol.Runtime.evaluate({
      expression: verifyExpr,
      returnByValue: true,
    });
    status += ` (${verify.result.result.value})`;
  }
  InspectorTest.log(`${expression}: ${status}`);
}

InspectorTest.runAsyncTestSuite([
  async function testTypedArrayAliasing() {
    await Protocol.Runtime.enable();
    await check('new Uint8Array(victimBuf)[0] = 42', 'victimTA[0]');
    await check('victimTA.subarray(1)[0] = 99', 'victimTA[1]');
    await check('onHeapTA.subarray(0)[0] = 88', 'onHeapTA[0]');
    await check(
        'new Uint8Array(wasmMem.buffer)[0] = 55',
        'new Uint8Array(wasmMem.buffer)[0]');
    await check(
        'new Uint8Array(wasmMemUntouched.buffer)[0] = 66',
        'new Uint8Array(wasmMemUntouched.buffer)[0]');
    await check('new Uint8Array(victimBuf)[0]');
    await check('new Uint8Array(4)[0] = 7');
    await check('new Uint8Array(4).subarray(0)[0] = 7');
    await check('new Uint8Array(1024)[0] = 7');
    await check('new Uint8Array(new ArrayBuffer(16))[0] = 7');
    await check('new Uint8Array(new ArrayBuffer(16)).subarray(0)[0] = 7');
    await Protocol.Runtime.disable();
  },
]);
