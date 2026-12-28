// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} =
    InspectorTest.start('Tests kRequiresRuntimeChecks iterator next builtins.');

contextGroup.addScript(`
var sideEffect = 0;
var arr = [1, 2, 3, 4];
var existingStrIter = 'abc'[Symbol.iterator]();
var existingArrIter = arr.values();
var existingHelper = arr.values().map(function(x) { return x * 2; });
var existingWrapped = Iterator.from({
  next: function() { return {value: 1, done: false}; }
});
var badNextIter = {
  next: function() {
    sideEffect++;
    return {value: 1, done: false};
  }
};
var badReturnIter = {
  next: function() { return {value: 1, done: false}; },
  return: function() {
    sideEffect++;
    return {done: true};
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
  async function testStringIterator() {
    await check('"abc"[Symbol.iterator]().next()');
    await check('[..."a😀b"]');
    await check('existingStrIter.next()');
  },

  async function testIteratorHelper() {
    await check(
        'arr.values().map(function(x) { return x * 2; }).filter(function(x) { return x > 2; }).toArray()');
    await check('arr.values().drop(1).take(2).toArray()');
    await check(
        'arr.values().flatMap(function(x) { return [x, -x]; }).take(4).toArray()');
    await check('existingHelper.next()');
    await check('existingHelper.return()');
    await check('existingArrIter.map(function(x) { return x; }).next()');
    await check(
        'Iterator.from(badNextIter).map(function(x) { return x; }).next()');
    await check('Iterator.from(badReturnIter).take(0).next()');
    await check(
        'arr.values().map(function(x) { sideEffect++; return x; }).toArray()');
  },

  async function testWrapForValidIterator() {
    await check(
        'Iterator.from({next: function() { return {value: 7, done: false}; }}).next()');
    await check('existingWrapped.next()');
    await check('existingWrapped.return()');
    await check('Iterator.from(badNextIter).next()');
    await check('Iterator.from(badReturnIter).return()');
    await check(
        'Iterator.from({next: function() { return {done: true}; }, return: function() { return {value: 9, done: true}; }}).return()');
    await check('sideEffect');
  },
]);
