// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free ArrayBuffer and SharedArrayBuffer getters.');

contextGroup.addScript(`
var ab = new ArrayBuffer(8);
var rab = new ArrayBuffer(4, {maxByteLength: 16});
var detachedAb = new ArrayBuffer(8);
detachedAb.transfer();
var sab = new SharedArrayBuffer(8);
var gsab = new SharedArrayBuffer(4, {maxByteLength: 16});
var sabByteLen =
    Object.getOwnPropertyDescriptor(SharedArrayBuffer.prototype, 'byteLength').get;
var abDetached =
    Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'detached').get;
var abMax =
    Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'maxByteLength').get;
var abResizable =
    Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'resizable').get;
var sabGrowable =
    Object.getOwnPropertyDescriptor(SharedArrayBuffer.prototype, 'growable').get;
var sabMax =
    Object.getOwnPropertyDescriptor(SharedArrayBuffer.prototype, 'maxByteLength').get;
`);

async function check(expression) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    throwOnSideEffect: true,
    returnByValue: true,
  });
  if (result.exceptionDetails) {
    InspectorTest.log(expression + ': THREW ' + result.result.className);
    return;
  }
  InspectorTest.log(expression + ': ' + JSON.stringify(result.result.value));
}

InspectorTest.runAsyncTestSuite([
  async function testArrayBufferGetters() {
    await check('ab.detached');
    await check('detachedAb.detached');
    await check('ab.resizable');
    await check('ab.maxByteLength');
    await check('detachedAb.maxByteLength');
    await check('rab.resizable');
    await check('rab.maxByteLength');
    await check('abDetached.call({})');
    await check('abMax.call(sab)');
    await check('abResizable.call(null)');
  },

  async function testSharedArrayBufferGetters() {
    await check('sab.byteLength');
    await check('sab.growable');
    await check('sab.maxByteLength');
    await check('gsab.byteLength');
    await check('gsab.growable');
    await check('gsab.maxByteLength');
    await check('sabByteLen.call({})');
    await check('sabByteLen.call(ab)');
    await check('sabGrowable.call(ab)');
    await check('sabMax.call(null)');
  },
]);
