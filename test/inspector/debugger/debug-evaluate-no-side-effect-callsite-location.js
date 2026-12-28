// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free CallSite location and script getters.');

contextGroup.addScript(`
function captureStack() {
  var prev = Error.prepareStackTrace;
  Error.prepareStackTrace = function(err, stack) { return stack; };
  var frames = new Error().stack;
  Error.prepareStackTrace = prev;
  return frames;
}
function normalFn() { return captureStack()[1]; }
var normalSite = normalFn();
var evalSite = eval('(function evalFn() { return captureStack()[1]; })()');
var csProto = Object.getPrototypeOf(normalSite);
`, 0, 0, 'callsite-test.js');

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
  async function testCallSiteLocation() {
    await check('typeof normalSite.getColumnNumber() === "number"');
    await check('typeof normalSite.getEnclosingColumnNumber() === "number"');
    await check('typeof normalSite.getEnclosingLineNumber() === "number"');
    await check('normalSite.getFileName()');
    await check('typeof normalSite.getLineNumber() === "number"');
    await check('typeof normalSite.getPosition() === "number"');
    await check('typeof normalSite.getScriptHash() === "string"');
    await check('normalSite.getScriptNameOrSourceURL()');
    await checkOk('evalSite.getFileName()');
    await check('typeof evalSite.getLineNumber() === "number"');
    await check('typeof evalSite.getColumnNumber() === "number"');
  },

  async function testNonCallSiteReceivers() {
    await check('csProto.getColumnNumber.call({})');
    await check('csProto.getEnclosingColumnNumber.call({})');
    await check('csProto.getEnclosingLineNumber.call({})');
    await check('csProto.getFileName.call({})');
    await check('csProto.getLineNumber.call({})');
    await check('csProto.getPosition.call({})');
    await check('csProto.getScriptHash.call({})');
    await check('csProto.getScriptNameOrSourceURL.call(null)');
  },
]);
