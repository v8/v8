// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free coverage for remaining allowlisted builtins.');

contextGroup.addScript(`
var sideEffect = 0;
var obj = {a: 1};
var u8 = new Uint8Array(4);
function sloppyFn(x) { return x; }
function strictFn() { 'use strict'; return 1; }
var proxyFn = new Proxy(function(x) { return x; }, {
  getOwnPropertyDescriptor: function(t, k) {
    sideEffect++;
    return Object.getOwnPropertyDescriptor(t, k);
  }
});
var existingIter1 = [1, 2].values();
var existingIter2 = [1, 2].values();
var permDS = new DisposableStack();
var badDisposable = {};
badDisposable[Symbol.dispose] = function() { sideEffect++; };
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
  async function testObjectTypedArrayFunction() {
    await check('Object.hasOwn(obj, "a")');
    await check('Object.hasOwn(obj, "toString")');
    await check('Object.prototype.valueOf.call(obj) === obj');
    await check('u8.length');
    await check('typeof sloppyFn.toString() === "string"');
    await check('Function.prototype.bind.call(proxyFn, null)');
    await check('sloppyFn.arguments');
    await check('sloppyFn.caller');
    await check('(sloppyFn.arguments = 1, sloppyFn.arguments)');
    await check('(sloppyFn.caller = 1, sloppyFn.caller)');
    await check('strictFn.arguments');
  },

  async function testGroupByAndDisposableStack() {
    await check('Object.groupBy(existingIter1, function(x) { return x; })');
    await check('Map.groupBy(existingIter2, function(x) { return x; })');
    await check(
        '(function() { var s = new DisposableStack(); s.use(badDisposable); s.dispose(); })()');
    await check(
        '(function() { var s = new DisposableStack(); s.defer(function() { sideEffect++; }); s.dispose(); })()');
    await check('permDS.dispose()');
    await check('sideEffect');
  },
]);
