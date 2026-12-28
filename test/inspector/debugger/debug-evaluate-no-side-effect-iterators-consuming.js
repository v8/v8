// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free consuming Iterator.prototype helpers.');

contextGroup.addScript(`
var sideEffect = 0;
var arr = [1, 2, 3, 4];
var existingIter = arr.values();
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
function makeEarlyExitBadReturn() {
  var i = 0;
  return {
    next: function() {
      if (i < arr.length) {
        var v = arr[i];
        i++;
        return {value: v, done: false};
      }
      return {done: true};
    },
    return: function() {
      sideEffect++;
      return {done: true};
    }
  };
}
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
  async function testConsumingHelpersOnTemporary() {
    await check('arr.values().toArray()');
    await check('arr.values().every(function(x) { return x > 0; })');
    await check('arr.values().every(function(x) { return x < 3; })');
    await check('arr.values().find(function(x) { return x > 2; })');
    await check('arr.values().find(function(x) { return x > 9; })');
    await check('arr.values().forEach(function(x) {})');
    await check('arr.values().reduce(function(a, b) { return a + b; }, 0)');
    await check('arr.values().reduce(function(a, b) { return a + b; })');
    await check('arr.values().some(function(x) { return x === 3; })');
    await check('arr.values().some(function(x) { return x === 9; })');
  },

  async function testSideEffectsRejected() {
    await check('existingIter.toArray()');
    await check('existingIter.forEach(function(x) {})');
    await check('Iterator.prototype.toArray.call(badIter)');
    await check('arr.values().forEach(function(x) { sideEffect++; })');
    await check(
        'Iterator.prototype.some.call(makeEarlyExitBadReturn(), function(x) { return x === 1; })');
    await check(
        'Iterator.prototype.every.call(makeEarlyExitBadReturn(), function(x) { return x > 1; })');
    await check(
        'Iterator.prototype.find.call(makeEarlyExitBadReturn(), function(x) { return x === 2; })');
    await check('Iterator.prototype.forEach.call(badIter, 123)');
    await check('Iterator.prototype.reduce.call(badIter, 123)');
    await check('sideEffect');
  },
]);
