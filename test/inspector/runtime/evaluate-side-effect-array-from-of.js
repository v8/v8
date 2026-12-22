// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that side-effect-free evaluate disallows ' +
    'Array.from, Array.of, and TypedArray.of.');

contextGroup.addScript(`
  const fromTarget = {};
  const ofTarget = {};
  function returnFromTarget() { return fromTarget; }
  function returnOfTarget() { return ofTarget; }

  const onHeapTA = new Uint8Array(4);
  const offHeapTA = new Uint8Array(new ArrayBuffer(128));
  const sharedTA = new Uint8Array(new SharedArrayBuffer(4));
  const wasmTA = new Uint8Array(new WebAssembly.Memory({initial: 1}).buffer);

  function makeFnCtor(target) {
    return function() { return target; };
  }
  function makeSubCtor(target) {
    return class extends Uint8Array {
      constructor() { return target; }
    };
  }
  function makeProxyCtor(target) {
    return new Proxy(Uint8Array, {
      construct: function() { return target; },
    });
  }

  const fnOnHeap = makeFnCtor(onHeapTA);
  const fnOffHeap = makeFnCtor(offHeapTA);
  const fnShared = makeFnCtor(sharedTA);
  const fnWasm = makeFnCtor(wasmTA);
  const subOnHeap = makeSubCtor(onHeapTA);
  const subOffHeap = makeSubCtor(offHeapTA);
  const subShared = makeSubCtor(sharedTA);
  const subWasm = makeSubCtor(wasmTA);
  const proxyOnHeap = makeProxyCtor(onHeapTA);
  const proxyOffHeap = makeProxyCtor(offHeapTA);
  const proxyShared = makeProxyCtor(sharedTA);
  const proxyWasm = makeProxyCtor(wasmTA);
  const boundUint8 = Uint8Array.bind(null);
`);

async function checkTypedArray(expression, verifyExpr) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    throwOnSideEffect: true,
  });
  let status = 'ok';
  if (result.exceptionDetails) {
    status = 'throws';
    if (result.exceptionDetails.exception &&
        result.exceptionDetails.exception.className) {
      status = result.exceptionDetails.exception.className;
    }
  }
  if (verifyExpr) {
    const verify = await Protocol.Runtime.evaluate({
      expression: verifyExpr,
      returnByValue: true,
    });
    status += ` (${verify.result.result.value})`;
  }
  InspectorTest.log(`${expression}: ${status}`);
}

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
  async function testArrayFromAndOf() {
    await Protocol.Runtime.enable();
    await check(
        'Array.from.call(returnFromTarget, [\'pwn\'])', 'fromTarget[0]');
    await check(
        'Array.from.call(returnFromTarget, {length: 1, 0: \'pwn\'})',
        'fromTarget[0]');
    await check('Array.of.call(returnOfTarget, \'pwn\')', 'ofTarget[0]');
    await check('Array.from([1, 2, 3])');
    await check('Array.from.call({}, [1, 2, 3])');
    await check('Array.of(1, 2, 3)');
    await Protocol.Runtime.disable();
  },

  async function testTypedArrayOf() {
    await Protocol.Runtime.enable();
    await checkTypedArray('Uint8Array.of.call(fnOnHeap, 7)', 'onHeapTA[0]');
    await checkTypedArray('Uint8Array.of.call(fnOffHeap, 7)', 'offHeapTA[0]');
    await checkTypedArray('Uint8Array.of.call(fnShared, 7)', 'sharedTA[0]');
    await checkTypedArray('Uint8Array.of.call(fnWasm, 7)', 'wasmTA[0]');
    await checkTypedArray('Uint8Array.of.call(subOnHeap, 8)', 'onHeapTA[0]');
    await checkTypedArray('Uint8Array.of.call(subOffHeap, 8)', 'offHeapTA[0]');
    await checkTypedArray('Uint8Array.of.call(subShared, 8)', 'sharedTA[0]');
    await checkTypedArray('Uint8Array.of.call(subWasm, 8)', 'wasmTA[0]');
    await checkTypedArray('Uint8Array.of.call(proxyOnHeap, 9)', 'onHeapTA[0]');
    await checkTypedArray(
        'Uint8Array.of.call(proxyOffHeap, 9)', 'offHeapTA[0]');
    await checkTypedArray('Uint8Array.of.call(proxyShared, 9)', 'sharedTA[0]');
    await checkTypedArray('Uint8Array.of.call(proxyWasm, 9)', 'wasmTA[0]');
    await checkTypedArray('Uint8Array.of.call(boundUint8, 1)');
    await checkTypedArray('Uint8Array.of.call({}, 1)');
    await checkTypedArray('Uint8Array.of.call(null, 1)');
    await checkTypedArray('Uint8Array.of(1, 2, 3)');
    await checkTypedArray('Int32Array.of(1, 2, 3)');
    await checkTypedArray('Float64Array.of(1.5, 2.5)');
    await Protocol.Runtime.disable();
  },
]);
