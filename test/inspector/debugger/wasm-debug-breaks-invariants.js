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

  async function testPauseOnNextCallSkipsBlackboxedWasm() {
    const builder = new WasmModuleBuilder();
    const imp = builder.addImport('env', 'jsTarget', kSig_v_v);
    builder.addFunction('callJs', kSig_v_v)
        .addBody([kExprCallFunction, imp])
        .exportFunc();

    contextGroup.addScript(
        'function jsTarget() { return 1; }\n//# sourceURL=target.js');

    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();
    await Protocol.Debugger.setBlackboxPatterns({patterns: ['wasm://']});

    await WasmInspectorTest.instantiate(
        builder.toArray(), 'bbInstance', '{env: {jsTarget}}');

    const evalPromise = Protocol.Runtime.evaluate({
      expression:
          'inspector.callWithScheduledBreak(bbInstance.exports.callJs, "break", "")',
    });
    const paused = await Protocol.Debugger.oncePaused();
    InspectorTest.log(
        'Paused in function: ' + paused.params.callFrames[0].functionName);
    await Protocol.Debugger.resume();
    await evalPromise;

    await Protocol.Debugger.disable();
    await Protocol.Runtime.disable();
  },
]);
