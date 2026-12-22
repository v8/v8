// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that lazily bound Intl functions on permanent instances cannot be ' +
    'mutated during side-effect-free evaluate.');

contextGroup.addScript(`
  const dtf = new Intl.DateTimeFormat('en');
  const nf = new Intl.NumberFormat('en');
  const col = new Intl.Collator('en');
`);

async function check(expression, verifyExpr) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    throwOnSideEffect: true,
  });
  let status = result.exceptionDetails ? 'throws' : 'ok';
  if (verifyExpr) {
    const verify = await Protocol.Runtime.evaluate({
      expression: verifyExpr,
      returnByValue: true,
    });
    status += ` (${verify.result.result.value})`;
  }
  InspectorTest.log(`${expression}: ${status}`);
}

InspectorTest.runAsyncTestSuite([
  async function testIntlBoundFunctions() {
    await Protocol.Runtime.enable();
    await check('dtf.format.x = 1', 'dtf.format.x');
    await check('nf.format.x = 1', 'nf.format.x');
    await check('col.compare.x = 1', 'col.compare.x');
    await check('typeof dtf.format');
    await check("new Intl.DateTimeFormat('en').format.x = 1");
    await check("new Intl.NumberFormat('en').format.x = 1");
    await check("new Intl.Collator('en').compare.x = 1");
    await Protocol.Runtime.disable();
  },
]);
