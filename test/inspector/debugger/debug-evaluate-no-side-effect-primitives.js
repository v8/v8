// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free primitive and utility builtins.');

contextGroup.addScript(`
var sideEffect = 0;
var sym = Symbol('desc');
var emptySym = Symbol();
var rawJson = JSON.rawJSON('42');
var sab = new SharedArrayBuffer(16);
var i32 = new Int32Array(sab);
i32[0] = 123;
var onHeapI32 = new Int32Array([7, 8]);
var badNumber = {
  valueOf: function() {
    sideEffect++;
    return 1;
  }
};
var badString = {
  toString: function() {
    sideEffect++;
    return 'x';
  }
};
var badRaw = {
  get raw() {
    sideEffect++;
    return ['a'];
  }
};
var badRawLen = {
  raw: {
    get length() {
      sideEffect++;
      return 1;
    }
  }
};
var badRawElem = {
  raw: {
    length: 1,
    get 0() {
      sideEffect++;
      return 'a';
    }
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

async function checkOk(expression) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    throwOnSideEffect: true,
  });
  if (result.exceptionDetails) {
    InspectorTest.log(expression + ': THREW ' + result.result.className);
    return;
  }
  InspectorTest.log(expression + ': ok');
}

InspectorTest.runAsyncTestSuite([
  async function testDateUTC() {
    await check('Date.UTC(2026, 0, 2, 3, 4, 5, 6)');
    await check('Date.UTC(2026)');
    await check('Date.UTC(99, 0, 1)');
    await check('Date.UTC()');
    await check('Date.UTC(NaN)');
    await check('Date.UTC(1e9, 0, 1)');
    await check('Date.UTC(badNumber)');
  },

  async function testBigIntToLocaleString() {
    await check('typeof (1234n).toLocaleString() === "string"');
    await check('BigInt.prototype.toLocaleString.call(123)');
  },

  async function testSymbolDescription() {
    await check('sym.description');
    await check('emptySym.description');
    await check(
        'Object.getOwnPropertyDescriptor(Symbol.prototype, "description").get.call(1)');
  },

  async function testString() {
    await check('String.raw({raw: ["a\\\\nb", ""]}, 1)');
    await check('String.raw({raw: ["a", "b"]}, 2)');
    await check('String.raw({raw: []})');
    await check('String.raw({raw: ["only"]})');
    await check('String.raw({raw: ["a", "b", "c"]}, 1)');
    await check('String.raw(null)');
    await check('String.raw(badRaw)');
    await check('String.raw(badRawLen)');
    await check('String.raw(badRawElem)');
    await check('String.raw({raw: ["a", "b"]}, badString)');
    await checkOk('"abc"[Symbol.iterator]()');
    await check('String.prototype[Symbol.iterator].call(null)');
  },

  async function testJsonRaw() {
    await check('JSON.isRawJSON(rawJson)');
    await check('JSON.isRawJSON(42)');
    await check('JSON.isRawJSON(null)');
    await check('JSON.isRawJSON({})');
    await check('JSON.isRawJSON(JSON.rawJSON("123"))');
    await check('JSON.rawJSON("123").rawJSON');
    await check('JSON.rawJSON(\'"\\\\u03b1"\').rawJSON');
    await check('JSON.rawJSON(\'"\\u03b1"\').rawJSON');
    await check('JSON.rawJSON("invalid")');
    await check('JSON.rawJSON("\\u03b1")');
    await check('JSON.rawJSON("{}")');
    await check('JSON.rawJSON("[]")');
    await check('JSON.rawJSON(undefined)');
    await check('JSON.rawJSON(badString)');
  },

  async function testAtomics() {
    await check('Atomics.isLockFree(4)');
    await check('Atomics.isLockFree(1)');
    await check('Atomics.isLockFree(2)');
    await check('Atomics.isLockFree(3)');
    await check('Atomics.isLockFree(badNumber)');
    await check('Atomics.load(i32, 0)');
    await check('Atomics.load(onHeapI32, 1)');
    await check('Atomics.load(i32, -1)');
    await check('Atomics.load({}, 0)');
    await check('Atomics.load(i32, badNumber)');
    await check('Atomics.store(i32, 0, 1)');
  },

  async function testNoSideEffects() {
    await check('sideEffect');
  },
]);
