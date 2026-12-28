// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free CallSite predicate builtins.');

contextGroup.addScript(`
function captureStack() {
  var prev = Error.prepareStackTrace;
  Error.prepareStackTrace = function(err, stack) { return stack; };
  var frames = new Error().stack;
  Error.prepareStackTrace = prev;
  return frames;
}
var topLevelSite = captureStack()[1];
function MyCtor() { this.site = captureStack()[1]; }
var ctorSite = new MyCtor().site;
var evalSite = eval('captureStack()[1]');
function ReceiverType() {}
ReceiverType.prototype.myMethod = function() { return captureStack()[1]; };
var methodSite = new ReceiverType().myMethod();
var csProto = Object.getPrototypeOf(topLevelSite);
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
  async function setup() {
    await Protocol.Runtime.evaluate(
        {expression: 'initAsyncSites()', awaitPromise: true});
  },

  async function testCallSitePredicates() {
    await check('asyncSite.isAsync()');
    await check('topLevelSite.isAsync()');
    await check('ctorSite.isConstructor()');
    await check('topLevelSite.isConstructor()');
    await check('evalSite.isEval()');
    await check('topLevelSite.isEval()');
    await check('topLevelSite.isNative()');
    await check(
        '(function() { if (promiseAllSite) return promiseAllSite.isPromiseAll(); return false; })()');
    await check('topLevelSite.isPromiseAll()');
    await check('topLevelSite.isToplevel()');
    await check('methodSite.isToplevel()');
  },

  async function testNonCallSiteReceivers() {
    await check('csProto.isAsync.call({})');
    await check('csProto.isConstructor.call({})');
    await check('csProto.isEval.call({})');
    await check('csProto.isNative.call({})');
    await check('csProto.isPromiseAll.call({})');
    await check('csProto.isToplevel.call(null)');
  },
]);
