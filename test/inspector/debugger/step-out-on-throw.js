// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests Debugger.stepOut when an exception is thrown before returning.');

const source = `
function thrower() {
  debugger;
  throw new Error('boom');
}

function stepOutToCallerCatch() {
  try {
    thrower();
  } catch (e) {
    let caught = e.message;
    return caught;
  }
}

function throwCaughtLocally() {
  try {
    debugger;
    throw new Error('local');
  } catch (e) {
    let localCatch = e.message;
  }
  let afterCatch = 1;
  return afterCatch;
}

function stepOutOverLocalCatch() {
  throwCaughtLocally();
  let afterCall = 2;
  return afterCall;
}

function throwThroughFinally() {
  try {
    debugger;
    throw new Error('finally');
  } finally {
    globalThis.finallyRan = true;
  }
}

function stepOutThroughFinallyToCallerCatch() {
  try {
    throwThroughFinally();
  } catch (e) {
    let caughtFromFinally = e.message;
    return caughtFromFinally;
  }
}

function throwAndCatch() {
  try {
    throw new Error('callee-local');
  } catch (e) {
  }
}

function calleeThrowThroughFinally() {
  try {
    throw new Error('callee-finally');
  } finally {
    globalThis.calleeFinallyRan = true;
  }
}

function callCalleeThrowThroughFinally() {
  debugger;
  calleeThrowThroughFinally();
}

function stepOutCalleeFinallyToCallerCatch() {
  try {
    callCalleeThrowThroughFinally();
  } catch (e) {
    let caughtFromCalleeFinally = e.message;
    return caughtFromCalleeFinally;
  }
}

async function asyncInnerLocalCatch() {
  await Promise.resolve();
  try {
    debugger;
    throw new Error('async-local');
  } catch (e) {
  }
  return 1;
}

async function stepOutAsyncLocalCatch() {
  await asyncInnerLocalCatch();
  let afterAsyncLocal = 1;
  return afterAsyncLocal;
}

async function asyncInnerCalleeLocalCatch() {
  await Promise.resolve();
  debugger;
  throwAndCatch();
  return 2;
}

async function stepOutAsyncCalleeLocalCatch() {
  await asyncInnerCalleeLocalCatch();
  let afterAsyncCallee = 2;
  return afterAsyncCallee;
}

async function asyncInnerFinallyReturn() {
  await Promise.resolve();
  try {
    debugger;
    throw new Error('async-finally-return');
  } finally {
    return 3;
  }
}

async function stepOutAsyncFinallyReturn() {
  await asyncInnerFinallyReturn();
  let afterAsyncFinallyReturn = 3;
  return afterAsyncFinallyReturn;
}

async function asyncSyncReject() {
  debugger;
  throw new Error('async-sync-reject');
}

async function stepOutAsyncSyncReject() {
  try {
    let p = asyncSyncReject();
    return await p;
  } catch (e) {
    return e.message;
  }
}

let shouldPauseInAsyncResumedReject = true;
async function asyncResumedReject(shouldThrow) {
  await Promise.resolve();
  if (shouldPauseInAsyncResumedReject) {
    shouldPauseInAsyncResumedReject = false;
    debugger;
  }
  if (shouldThrow) throw new Error('async-resumed-reject');
  return 4;
}

async function stepOutAsyncResumedRejectNoLeak() {
  try {
    await asyncResumedReject(true);
  } catch (e) {
  }
  await asyncResumedReject(false);
  return 5;
}

async function* asyncGenFinallyReturn() {
  await Promise.resolve();
  try {
    debugger;
    throw new Error('async-gen-finally-return');
  } finally {
    return 6;
  }
}

async function stepOutAsyncGeneratorFinallyReturn() {
  let gen = asyncGenFinallyReturn();
  await gen.next();
  let afterAsyncGenFinallyReturn = 6;
  return afterAsyncGenFinallyReturn;
}

let shouldPauseInAsyncGenReject = true;
async function* asyncGenResumedReject(shouldThrow) {
  await Promise.resolve();
  if (shouldPauseInAsyncGenReject) {
    shouldPauseInAsyncGenReject = false;
    debugger;
  }
  if (shouldThrow) throw new Error('async-gen-resumed-reject');
  return 7;
}

async function stepOutAsyncGeneratorResumedRejectNoLeak() {
  try {
    await asyncGenResumedReject(true).next();
  } catch (e) {
  }
  await asyncGenResumedReject(false).next();
  return 8;
}

function throwWithUsing(disposerThrows) {
  using r = {
    [Symbol.dispose]() {
      if (disposerThrows) throw new Error('using-disposer');
      globalThis.usingDisposed = true;
    },
  };
  debugger;
  throw new Error('using-body');
}

function stepOutUsingToCallerCatch() {
  try {
    throwWithUsing(false);
  } catch (e) {
    let caughtFromUsing = e.message;
    return caughtFromUsing;
  }
}

function stepOutUsingSuppressedErrorToCallerCatch() {
  try {
    throwWithUsing(true);
  } catch (e) {
    let caughtSuppressed = e.name;
    return caughtSuppressed;
  }
}

let shouldPauseInUncaughtSync = true;
function uncaughtSyncThrow(shouldThrow) {
  if (shouldPauseInUncaughtSync) {
    shouldPauseInUncaughtSync = false;
    debugger;
  }
  if (shouldThrow) throw new Error('uncaught-sync');
  return 9;
}
`;

session.setupScriptMap();
contextGroup.addScript(source, 0, 0, 'test.js');

async function testStepOutFromDebugger(expression, awaitPromise = false) {
  InspectorTest.log(`Running ${expression}:`);
  let paused = Protocol.Debugger.oncePaused();
  const evalPromise = Protocol.Runtime.evaluate({expression, awaitPromise});
  const p1 = await paused;
  InspectorTest.log(`Paused in ${p1.params.callFrames[0].functionName}:`);
  await session.logSourceLocation(p1.params.callFrames[0].location);

  paused = Protocol.Debugger.oncePaused();
  Protocol.Debugger.stepOut();
  const result = await Promise.race([
    paused.then(msg => ({type: 'paused', msg})),
    evalPromise.then(() => ({type: 'finished'})),
  ]);
  if (result.type === 'paused') {
    InspectorTest.log(`Paused after stepOut in ${
        result.msg.params.callFrames[0].functionName}:`);
    await session.logSourceLocation(result.msg.params.callFrames[0].location);
    await Protocol.Debugger.resume();
    await evalPromise;
  } else {
    InspectorTest.log('Finished without pausing after stepOut.');
    await Protocol.Debugger.disable();
    await Protocol.Debugger.enable();
  }
}

(async () => {
  await Protocol.Debugger.enable();
  await testStepOutFromDebugger('stepOutToCallerCatch()');
  await testStepOutFromDebugger('stepOutOverLocalCatch()');
  await testStepOutFromDebugger('stepOutThroughFinallyToCallerCatch()');
  await testStepOutFromDebugger('stepOutCalleeFinallyToCallerCatch()');
  await testStepOutFromDebugger('stepOutAsyncLocalCatch()', true);
  await testStepOutFromDebugger('stepOutAsyncCalleeLocalCatch()', true);
  await testStepOutFromDebugger('stepOutAsyncFinallyReturn()', true);
  await testStepOutFromDebugger('stepOutAsyncSyncReject()', true);
  await testStepOutFromDebugger('stepOutAsyncResumedRejectNoLeak()', true);
  await testStepOutFromDebugger('stepOutAsyncGeneratorFinallyReturn()', true);
  await testStepOutFromDebugger(
      'stepOutAsyncGeneratorResumedRejectNoLeak()', true);
  await testStepOutFromDebugger('stepOutUsingToCallerCatch()');
  await testStepOutFromDebugger('stepOutUsingSuppressedErrorToCallerCatch()');

  InspectorTest.log('Running uncaughtSyncThrow(true) then false:');
  let paused = Protocol.Debugger.oncePaused();
  const uncaughtEval =
      Protocol.Runtime.evaluate({expression: 'uncaughtSyncThrow(true)'});
  const p1 = await paused;
  InspectorTest.log(`Paused in ${p1.params.callFrames[0].functionName}:`);
  await session.logSourceLocation(p1.params.callFrames[0].location);
  paused = Protocol.Debugger.oncePaused();
  Protocol.Debugger.stepOut();
  const uncaughtResult = await Promise.race([
    paused.then(() => 'paused'),
    uncaughtEval.then(() => 'finished'),
  ]);
  InspectorTest.log(`After uncaught stepOut: ${uncaughtResult}`);
  // Verify fast_forward_to_return_ and return one-shots did not leak to a
  // subsequent non-throwing call (without resetting the debugger).
  const followUpEval =
      Protocol.Runtime.evaluate({expression: 'uncaughtSyncThrow(false)'});
  const followUpResult = await Promise.race([
    paused.then(() => 'paused'),
    followUpEval.then(() => 'finished'),
  ]);
  InspectorTest.log(`Follow-up non-throwing call: ${followUpResult}`);
  if (followUpResult === 'paused') {
    await Protocol.Debugger.resume();
    await followUpEval;
  }

  InspectorTest.completeTest();
})();
