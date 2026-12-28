// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free RegExp.$1 through RegExp.$9 getters.');

contextGroup.addScript(`
/(a)(b)(c)(d)(e)(f)(g)(h)(i)/.exec('>>abcdefghi<<');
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
  async function testRegExpCaptureGetters() {
    await check(
        '[RegExp.$1, RegExp.$2, RegExp.$3, RegExp.$4, RegExp.$5, RegExp.$6, RegExp.$7, RegExp.$8, RegExp.$9]');
    await Protocol.Runtime.evaluate({expression: '/(only)/.exec("only")'});
    await check('[RegExp.$1, RegExp.$2, RegExp.$9]');
    await check('RegExp.$1 = "z"');
  },
]);
