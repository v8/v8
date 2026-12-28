// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free Iterator.from and lazy Iterator.prototype helpers.');

contextGroup.addScript(`
var sideEffect = 0;
var arr = [1, 2, 3, 4];
var badIter = {
  next: function() {
    sideEffect++;
    return {done: true};
  },
  return: function() {
    sideEffect++;
    return {done: true};
  }
};
var badLimit = {
  valueOf: function() {
    throw new TypeError('bad');
  }
};
var sideEffectLimit = {
  valueOf: function() {
    sideEffect++;
    return 1;
  }
};
var badProtoProxy = new Proxy({}, {
  getPrototypeOf: function() {
    sideEffect++;
    return null;
  }
});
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
  async function testIteratorFromAndLazyHelpers() {
    await checkOk('Iterator.from(arr)');
    await checkOk('Iterator.from({next: function() { return {done: true}; }})');
    await checkOk('arr.values().map(function(x) { return x * 2; })');
    await checkOk('arr.values().filter(function(x) { return x > 1; })');
    await checkOk('arr.values().take(2)');
    await checkOk('arr.values().drop(1)');
    await checkOk('arr.values().flatMap(function(x) { return [x]; })');
  },

  async function testSideEffectsRejected() {
    await check('Iterator.from(badProtoProxy)');
    await check('Iterator.from(null)');
    await check('Iterator.prototype.drop.call(badIter, badLimit)');
    await check('Iterator.prototype.take.call(badIter, sideEffectLimit)');
    await check('Iterator.prototype.drop.call(badIter, sideEffectLimit)');
    await check('Iterator.prototype.map.call(badIter, 123)');
    await check('Iterator.prototype.filter.call(badIter, 123)');
    await check('Iterator.prototype.flatMap.call(badIter, 123)');
    await check('sideEffect');
  },
]);
