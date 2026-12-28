// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free WebAssembly.Tag and WebAssembly.Exception.');

contextGroup.addScript(`
var sideEffect = 0;
var tag = new WebAssembly.Tag({parameters: ['i32']});
var badTagDesc = {
  get parameters() {
    sideEffect++;
    return ['i32'];
  }
};
var badVal = {
  valueOf: function() {
    sideEffect++;
    return 1;
  }
};
`);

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
  async function testWasmTagAndException() {
    await checkOk('new WebAssembly.Tag({parameters: ["i32", "i64"]})');
    await checkOk('new WebAssembly.Tag(badTagDesc)');
    await checkOk('new WebAssembly.Exception(tag, [42])');
    await checkOk('new WebAssembly.Exception(tag, [1], {traceStack: true})');
    await checkOk('new WebAssembly.Exception(tag, [badVal])');
    await checkOk('new WebAssembly.Suspending(function() {})');
    await check('sideEffect');
  },
]);
