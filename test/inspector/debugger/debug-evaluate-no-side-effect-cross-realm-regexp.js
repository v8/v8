// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that side-effect-free evaluate saves and restores RegExp static ' +
    'state across realms.');

InspectorTest.runAsyncTestSuite([
  async function testCrossRealmRegExp() {
    const ctx1Promise = Protocol.Runtime.onceExecutionContextCreated();
    await Protocol.Runtime.enable();
    const {params: {context: {id: ctx1}}} = await ctx1Promise;
    contextGroup.createContext('other');
    const {params: {context: {id: ctx2}}} =
        await Protocol.Runtime.onceExecutionContextCreated();

    await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: '/(main-init)/.exec("main-init");',
    });
    await Protocol.Runtime.evaluate({
      contextId: ctx2,
      expression:
          '/(other-init)/.exec("other-init"); inspector.addInspectedObject(' +
          session.id + ', {RegExp, String});',
    });
    await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression:
          'globalThis.otherRegExp = $0.RegExp; ' +
          'globalThis.otherString = $0.String;',
      includeCommandLineAPI: true,
    });

    async function logRegExp1(label, contextId) {
      const res = await Protocol.Runtime.evaluate({
        contextId,
        expression: 'RegExp.$1',
        returnByValue: true,
      });
      InspectorTest.log(label + ': ' + res.result.result.value);
    }

    const res = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression:
          'new otherRegExp("(first)").exec("first")[1] + "," + ' +
          'new otherRegExp("(second)").exec("second")[1]',
      throwOnSideEffect: true,
      returnByValue: true,
    });
    InspectorTest.log('cross-realm exec x2: ' + res.result.result.value);
    await logRegExp1('other RegExp.$1 after exec x2', ctx2);

    const strRes = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'otherString.prototype.match.call("xstr", "(xstr)")[1]',
      throwOnSideEffect: true,
      returnByValue: true,
    });
    InspectorTest.log('cross-realm String.match: ' + strRes.result.result.value);
    await logRegExp1('other RegExp.$1 after String.match', ctx2);

    const abortRes = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'new otherRegExp("(abort)").exec("abort"); globalThis.x = 1',
      throwOnSideEffect: true,
    });
    InspectorTest.log(
        'cross-realm exec then side effect: ' +
        (abortRes.result.exceptionDetails ? 'throws' : 'ok'));
    await logRegExp1('other RegExp.$1 after abort', ctx2);

    const same = await Protocol.Runtime.evaluate({
      contextId: ctx1,
      expression: 'RegExp.prototype.exec.call(new otherRegExp("(same)"), "same")[1]',
      throwOnSideEffect: true,
      returnByValue: true,
    });
    InspectorTest.log(
        'same-realm exec on other RegExp: ' + same.result.result.value);
    await logRegExp1('main RegExp.$1', ctx1);
    await logRegExp1('other RegExp.$1', ctx2);
  },
]);
