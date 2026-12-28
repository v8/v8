// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests that IterableForEach fast paths do not advance pre-existing iterators.');

contextGroup.addScript(`
var arrIter = [1, 2, 3].values();
var arrIterThrow = [1, 'bad', 3].values();
var setIter = new Set([10, 20, 30]).values();
var setKeysIter = new Set([4, 5, 6]).keys();
var setIterThrow = new Set([10, 'bad', 30]).values();
var wrappedArrIter = [7, 8].values();
var wrapper = {};
wrapper[Symbol.iterator] = function() { return wrappedArrIter; };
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

async function checkPlain(expression) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    returnByValue: true,
  });
  InspectorTest.log(expression + ': ' + JSON.stringify(result.result.value));
}

InspectorTest.runAsyncTestSuite([
  async function testWithoutDebuggerEnable() {
    await check('Math.sumPrecise([1, 2, 3])');
    await check('Math.sumPrecise(arrIter)');
    await check('Math.sumPrecise(arrIterThrow)');
    await check('Math.sumPrecise(setIter)');
    await check('Math.sumPrecise(setKeysIter)');
    await check('Math.sumPrecise(setIterThrow)');
    await check('Math.sumPrecise(wrapper)');
    await checkPlain('arrIter.next().value');
    await checkPlain('arrIterThrow.next().value');
    await checkPlain('setIter.next().value');
    await checkPlain('setKeysIter.next().value');
    await checkPlain('setIterThrow.next().value');
    await checkPlain('wrappedArrIter.next().value');
  },
]);
