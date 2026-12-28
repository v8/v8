// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free RegExp.prototype flag and source getters.');

contextGroup.addScript(`
var sideEffect = 0;
var re = /foo/dgimsuy;
var rev = /bar/v;
var flagsGetter = Object.getOwnPropertyDescriptor(RegExp.prototype, 'flags').get;
var sourceGetter =
    Object.getOwnPropertyDescriptor(RegExp.prototype, 'source').get;
var globalGetter =
    Object.getOwnPropertyDescriptor(RegExp.prototype, 'global').get;
var badFlagsObj = {
  get global() {
    sideEffect++;
    return true;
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
  async function testRegExpInstanceGetters() {
    await check('re.source');
    await check('RegExp.prototype.source');
    await check('re.flags');
    await check('re.dotAll');
    await check('re.global');
    await check('re.hasIndices');
    await check('re.ignoreCase');
    await check('re.multiline');
    await check('re.sticky');
    await check('re.unicode');
    await check('re.unicodeSets');
    await check('rev.unicodeSets');
    await check('flagsGetter.call({global: true, unicode: true})');
  },

  async function testInvalidAndSideEffectingReceivers() {
    await check('flagsGetter.call(1)');
    await check('flagsGetter.call(badFlagsObj)');
    await check('sourceGetter.call({})');
    await check('globalGetter.call({})');
    await check('re.test("foo")');
    await check('sideEffect');
  },
]);
