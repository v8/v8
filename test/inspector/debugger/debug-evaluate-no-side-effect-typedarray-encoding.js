// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free TypedArray Symbol.toStringTag and base64/hex builtins.');

contextGroup.addScript(`
var sideEffect = 0;
var ab = new ArrayBuffer(8);
var rab = new ArrayBuffer(4, {maxByteLength: 16});
var rabU8 = new Uint8Array(rab);
var detachedAb = new ArrayBuffer(4);
var detachedU8 = new Uint8Array(detachedAb);
detachedAb.transfer();
var f16 = new Float16Array(2);
var u8 = new Uint8Array([0x48, 0x69, 0x21]);
var u8Pad = new Uint8Array([0xfb, 0xff]);
var emptyU8 = new Uint8Array(0);
var i32 = new Int32Array(2);
var twoByteB64 = ('SGkh\\u03b1').slice(0, 4);
var twoByteHex = ('4869\\u03b1').slice(0, 4);
var toStringTagGetter = Object.getOwnPropertyDescriptor(
    Object.getPrototypeOf(Uint8Array.prototype), Symbol.toStringTag).get;
var badAlphabet = {
  get alphabet() {
    sideEffect++;
    return 'base64';
  }
};
var badOmitPadding = {
  get omitPadding() {
    sideEffect++;
    return true;
  }
};
var badLastChunk = {
  get lastChunkHandling() {
    sideEffect++;
    return 'loose';
  }
};
var proxyOpts = new Proxy({}, {
  get: function(t, p) {
    sideEffect++;
    return undefined;
  }
});
var badThis = {
  get prototype() {
    sideEffect++;
    return Uint8Array.prototype;
  }
};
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
  async function testTypedArrayToStringTag() {
    await check('u8[Symbol.toStringTag]');
    await check('f16[Symbol.toStringTag]');
    await check('rabU8[Symbol.toStringTag]');
    await check('toStringTagGetter.call({})');
    await check('toStringTagGetter.call(null)');
  },

  async function testToBase64AndFromBase64() {
    await check('u8.toBase64()');
    await check('u8Pad.toBase64({omitPadding: true})');
    await check('u8Pad.toBase64({alphabet: "base64url"})');
    await check('u8Pad.toBase64({alphabet: "base64url", omitPadding: true})');
    await check('emptyU8.toBase64()');
    await check('u8.toBase64({alphabet: "invalid"})');
    await check('detachedU8.toBase64()');
    await check('Uint8Array.prototype.toBase64.call(i32)');
    await check('Uint8Array.fromBase64("SGkh").join(",")');
    await check('Uint8Array.fromBase64("-_8", {alphabet: "base64url"}).join(",")');
    await check('Uint8Array.fromBase64(twoByteB64).join(",")');
    await check('Uint8Array.fromBase64("!!!")');
    await check('Uint8Array.fromBase64(123)');
    await check('Uint8Array.fromBase64("SGkh", {lastChunkHandling: "strict"}).join(",")');
    await check('u8.toBase64(badAlphabet)');
    await check('u8.toBase64(badOmitPadding)');
    await check('u8.toBase64(proxyOpts)');
    await check('Uint8Array.fromBase64("SGkh", badAlphabet)');
    await check('Uint8Array.fromBase64("SGkh", badLastChunk)');
    await check('Uint8Array.fromBase64("SGkh", proxyOpts)');
    await check('Uint8Array.fromBase64.call(badThis, "SGkh").join(",")');
  },

  async function testToHexAndFromHex() {
    await check('u8.toHex()');
    await check('emptyU8.toHex()');
    await check('detachedU8.toHex()');
    await check('Uint8Array.prototype.toHex.call(i32)');
    await check('Uint8Array.fromHex("486921").join(",")');
    await check('Uint8Array.fromHex(twoByteHex).join(",")');
    await check('Uint8Array.fromHex("xyz")');
    await check('Uint8Array.fromHex("123")');
    await check('Uint8Array.fromHex(123)');
  },

  async function testMutatorsStillDisallowed() {
    await check('u8.setFromBase64("SGkh")');
    await check('u8.setFromHex("4869")');
    await check('new Uint8Array(ab).fill(1)');
    await check('new Uint8Array(ab).setFromHex("4869")');
    await check('sideEffect');
  },
]);
