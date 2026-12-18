// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const {Protocol, contextGroup} = InspectorTest.start(
    'Tests that JsonStringifier does not pause on debugger interrupts mid-serialization.');

contextGroup.addScript(`
var obj = {a: 1.5, b: 2.5};
obj.a = 3.5;
var objHolder = {
  toJSON() {
    %ScheduleBreak();
    return obj;
  }
};

var big = new Array(20000).fill(0.5);
var arrayHolder = {
  toJSON() {
    %ScheduleBreak();
    return big;
  }
};

function afterStringify() {}

function testObject() {
  const json = JSON.stringify(objHolder, null, 0);
  afterStringify();
  return json;
}

function testArray() {
  const json = JSON.stringify(arrayHolder, null, 1);
  afterStringify();
  const parsed = JSON.parse(json);
  return parsed.length + ':' + parsed[0] + ':' + parsed[19999];
}
`);

let onPauseAction = '';
Protocol.Debugger.onPaused(async message => {
  const topFrame = message.params.callFrames[0];
  InspectorTest.log('Paused in: ' + topFrame.functionName);
  await Protocol.Debugger.evaluateOnCallFrame({
    callFrameId: topFrame.callFrameId,
    expression: onPauseAction,
  });
  await Protocol.Debugger.resume();
});

(async function test() {
  await Protocol.Debugger.enable();

  onPauseAction = 'obj.a = 99.5; obj.b = {};';
  const objRes = await Protocol.Runtime.evaluate({
    expression: 'testObject()',
    returnByValue: true,
  });
  InspectorTest.log('testObject: ' + objRes.result.result.value);

  onPauseAction = 'big[0] = {}; big.length = 0;';
  const arrayRes = await Protocol.Runtime.evaluate({
    expression: 'testArray()',
    returnByValue: true,
  });
  InspectorTest.log('testArray: ' + arrayRes.result.result.value);

  InspectorTest.completeTest();
})();
