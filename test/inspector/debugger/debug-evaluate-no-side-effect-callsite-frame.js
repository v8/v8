// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free CallSite frame inspection and toString builtins.');

contextGroup.addScript(`
function captureStack() {
  var prev = Error.prepareStackTrace;
  Error.prepareStackTrace = function(err, stack) { return stack; };
  var frames = new Error().stack;
  Error.prepareStackTrace = prev;
  return frames;
}
function normalFn() { return captureStack()[1]; }
function strictFn() { 'use strict'; return captureStack()[1]; }
function ReceiverType() {}
ReceiverType.prototype.myMethod = function() { return captureStack()[1]; };
function MyCtor() { this.site = captureStack()[1]; }
var normalSite = normalFn();
var strictSite = strictFn();
var methodSite = new ReceiverType().myMethod();
var ctorSite = new MyCtor().site;
var evalSite = eval('(function evalFn() { return captureStack()[1]; })()');
var csProto = Object.getPrototypeOf(normalSite);
var asyncSite;
var promiseAllSite;
async function initAsyncSites() {
  async function inner() {
    await Promise.resolve();
    return captureStack();
  }
  async function outer() {
    return await Promise.all([Promise.resolve(1), inner()]);
  }
  var res = await outer();
  var frames = res[1];
  for (var i = 0; i < frames.length; i++) {
    if (frames[i].isPromiseAll()) {
      promiseAllSite = frames[i];
    } else if (frames[i].isAsync() && !asyncSite) {
      asyncSite = frames[i];
    }
  }
}
`, 0, 0, 'callsite-frame-test.js');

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
  async function setup() {
    await Protocol.Runtime.evaluate(
        {expression: 'initAsyncSites()', awaitPromise: true});
  },

  async function testCallSiteFrame() {
    await check('normalSite.getEvalOrigin()');
    await check('typeof evalSite.getEvalOrigin() === "string"');
    await check('evalSite.getEvalOrigin().indexOf("eval at") === 0');
    await check('normalSite.getFunction() === normalFn');
    await check('strictSite.getFunction()');
    await check('normalSite.getFunctionName()');
    await check('methodSite.getMethodName()');
    await check('normalSite.getMethodName()');
    await check('normalSite.getPromiseIndex()');
    await check(
        '(function() { if (promiseAllSite) return promiseAllSite.getPromiseIndex(); return null; })()');
    await check('normalSite.getThis() === globalThis');
    await check('strictSite.getThis()');
    await check('methodSite.getTypeName()');
    await check('ctorSite.getTypeName()');
    await check('typeof normalSite.toString() === "string"');
    await check('evalSite.toString().indexOf("evalFn") >= 0');
    await check('asyncSite.toString().indexOf("async outer") >= 0');
    await check('ctorSite.toString().indexOf("new MyCtor") >= 0');
    await check('methodSite.toString().indexOf("ReceiverType.myMethod") >= 0');
  },

  async function testNonCallSiteReceivers() {
    await check('csProto.getEvalOrigin.call({})');
    await check('csProto.getFunction.call({})');
    await check('csProto.getFunctionName.call({})');
    await check('csProto.getMethodName.call({})');
    await check('csProto.getPromiseIndex.call({})');
    await check('csProto.getThis.call({})');
    await check('csProto.getTypeName.call({})');
    await check('csProto.toString.call(null)');
  },
]);
