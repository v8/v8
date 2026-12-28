// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that side-effect termination restores cross-realm array_join_stack.');

InspectorTest.runAsyncTestSuite([
  async function testCrossRealmJoinStack() {
    const ctx1Promise = Protocol.Runtime.onceExecutionContextCreated();
    await Protocol.Runtime.enable();
    const {params: {context: {id: ctx1}}} = await ctx1Promise;
    contextGroup.createContext('other');
    const {params: {context: {id: ctx2}}} =
        await Protocol.Runtime.onceExecutionContextCreated();

    await Protocol.Runtime.evaluate({
      contextId: ctx2,
      expression:
          'inspector.addInspectedObject(' + session.id + ', {Array: Array});',
    });
    await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: `
        globalThis.otherArray = $0.Array;
        globalThis.mutate = false;
        globalThis.count = 0;
        globalThis.joinArr = [{
          toString: function() {
            if (mutate) count++;
            return 'hello';
          }
        }];
      `,
      includeCommandLineAPI: true,
    });

    const before = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'otherArray.prototype.join.call(joinArr)',
      returnByValue: true,
    });
    InspectorTest.log('before: ' + JSON.stringify(before.result.result.value));

    await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'mutate = true;',
    });
    const during = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'otherArray.prototype.join.call(joinArr)',
      throwOnSideEffect: true,
      returnByValue: true,
    });
    let duringStatus = 'ok';
    if (during.result.exceptionDetails) {
      duringStatus = 'THREW ' + during.result.result.className;
    }
    InspectorTest.log('during: ' + duringStatus);

    await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'mutate = false;',
    });
    const after = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'otherArray.prototype.join.call(joinArr)',
      returnByValue: true,
    });
    InspectorTest.log('after: ' + JSON.stringify(after.result.result.value));

    const cnt = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'count',
      returnByValue: true,
    });
    InspectorTest.log('count: ' + cnt.result.result.value);

    // Also verify a regular (non-builtin) cross-realm JS function whose
    // "" + arr2 hits the fast ToString path directly against ctx2's stack.
    await Protocol.Runtime.evaluate({
      contextId: ctx2,
      expression: `
        globalThis.mutate2 = false;
        globalThis.arr2 = [{
          toString: function() {
            if (mutate2) globalThis.count2 = 1;
            return 'world';
          }
        }];
        globalThis.concatArr2 = function() { return '' + arr2; };
        inspector.addInspectedObject(${session.id}, {concatArr2: concatArr2});
      `,
    });
    await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'globalThis.otherConcatArr2 = $0.concatArr2;',
      includeCommandLineAPI: true,
    });
    await Protocol.Runtime.evaluate({
      contextId: ctx2,
      expression: 'mutate2 = true;',
    });
    const during2 = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'otherConcatArr2()',
      throwOnSideEffect: true,
      returnByValue: true,
    });
    let during2Status = 'ok';
    if (during2.result.exceptionDetails) {
      during2Status = 'THREW ' + during2.result.result.className;
    }
    InspectorTest.log('during js concat: ' + during2Status);
    await Protocol.Runtime.evaluate({
      contextId: ctx2,
      expression: 'mutate2 = false;',
    });
    const after2 = await Protocol.Runtime.evaluate({
      contextId: ctx2,
      expression: 'arr2.join()',
      returnByValue: true,
    });
    InspectorTest.log(
        'after js concat: ' + JSON.stringify(after2.result.result.value));
  },

  async function testPausedInsideJoin() {
    await Protocol.Debugger.enable();
    await Protocol.Runtime.evaluate({
      expression: `
        globalThis.outerArr = [{
          toString: function() {
            debugger;
            return 'outer';
          }
        }];
        globalThis.innerCount = 0;
        globalThis.innerArr = [{
          toString: function() {
            innerCount++;
            return 'inner';
          }
        }];
      `,
    });
    const evalPromise = Protocol.Runtime.evaluate({
      expression: 'outerArr.join(",")',
      returnByValue: true,
    });
    const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
    const se = await Protocol.Debugger.evaluateOnCallFrame({
      callFrameId: callFrames[0].callFrameId,
      expression: 'innerArr.join(",")',
      throwOnSideEffect: true,
    });
    let seStatus = 'ok';
    if (se.result.exceptionDetails) {
      seStatus = 'THREW ' + se.result.result.className;
    }
    InspectorTest.log('paused inner join: ' + seStatus);
    await Protocol.Debugger.resume();
    const outerRes = await evalPromise;
    InspectorTest.log(
        'resumed outer join: ' + JSON.stringify(outerRes.result.result.value));
    await Protocol.Debugger.disable();
  },
]);
