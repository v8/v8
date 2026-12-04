// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

utils.load('test/inspector/wasm-inspector-test.js');

const {session, contextGroup, Protocol} =
    InspectorTest.start('Tests ExecuteWasmDebugBreaks invariants.');
session.setupScriptMap();

InspectorTest.runAsyncTestSuite([
  async function testDisableBreaksInEvaluate() {
    const builder = new WasmModuleBuilder();
    builder.addFunction('nop', kSig_i_v)
        .addBody([kExprI32Const, 42])
        .exportFunc();

    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();

    const pausedReasons = [];
    Protocol.Debugger.onPaused(async msg => {
      const url = session.getCallFrameUrl(msg.params.callFrames[0]);
      if (url.startsWith('wasm://')) {
        pausedReasons.push(msg.params.reason);
      }
      await Protocol.Debugger.resume();
    });

    await Protocol.Debugger.setInstrumentationBreakpoint(
        {instrumentation: 'beforeScriptExecution'});
    await WasmInspectorTest.instantiate(builder.toArray());

    InspectorTest.log('Evaluating Wasm with disableBreaks: true');
    await Protocol.Runtime.evaluate({
      expression: 'instance.exports.nop()',
      disableBreaks: true,
    });
    InspectorTest.log(
        'Paused reasons after disableBreaks: ' + JSON.stringify(pausedReasons));

    InspectorTest.log('Evaluating Wasm normally (break_on_entry preserved)');
    await Protocol.Runtime.evaluate({
      expression: 'instance.exports.nop()',
    });
    InspectorTest.log(
        'Paused reasons after normal eval: ' + JSON.stringify(pausedReasons));

    Protocol.Debugger.onPaused(null);
    await Protocol.Debugger.disable();
    await Protocol.Runtime.disable();
  },

  async function testPauseAfterInstrumentation() {
    const builder = new WasmModuleBuilder();
    builder.addFunction('main', kSig_i_v)
        .addBody([kExprI32Const, 42])
        .exportFunc();

    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();

    const pausedReasons = [];
    Protocol.Debugger.onPaused(async msg => {
      const url = session.getCallFrameUrl(msg.params.callFrames[0]);
      const reason = msg.params.reason;
      if (url.startsWith('wasm://')) {
        pausedReasons.push(reason);
        if (reason === 'instrumentation') {
          await Protocol.Debugger.pause();
        }
      }
      await Protocol.Debugger.resume();
    });

    await Protocol.Debugger.setInstrumentationBreakpoint(
        {instrumentation: 'beforeScriptExecution'});
    await WasmInspectorTest.instantiate(builder.toArray());

    await Protocol.Runtime.evaluate({expression: 'instance.exports.main()'});
    InspectorTest.log('Paused reasons: ' + JSON.stringify(pausedReasons));

    Protocol.Debugger.onPaused(null);
    await Protocol.Debugger.disable();
    await Protocol.Runtime.disable();
  },
]);
