// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests that legacy Intl [[Call]] cannot mutate pre-existing receivers.');

contextGroup.addScript(`
var nfTarget = Object.create(Intl.NumberFormat.prototype);
var dtfTarget = Object.create(Intl.DateTimeFormat.prototype);
var existingNf = new Intl.NumberFormat('en-US');
var existingDtf = new Intl.DateTimeFormat('en-US');
var colTarget = Object.create(Intl.Collator.prototype);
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
  async function testLegacyCallRejectedOnExisting() {
    await check('Intl.NumberFormat.call(nfTarget, "de-DE")');
    await check('Object.getOwnPropertySymbols(nfTarget).length');
    await check('Intl.DateTimeFormat.call(dtfTarget, "de-DE")');
    await check('Object.getOwnPropertySymbols(dtfTarget).length');
    await check('Intl.NumberFormat.call(existingNf, "fr-FR")');
    await check('Object.getOwnPropertySymbols(existingNf).length');
    await check('Intl.DateTimeFormat.call(existingDtf, "fr-FR")');
    await check('Object.getOwnPropertySymbols(existingDtf).length');
  },

  async function testLegacyCallRejectedOnTemporary() {
    await check(
        'Intl.NumberFormat.call(Object.create(Intl.NumberFormat.prototype), "de-DE").resolvedOptions().locale');
    await check(
        'Intl.DateTimeFormat.call(Object.create(Intl.DateTimeFormat.prototype), "de-DE").resolvedOptions().locale');
    await check('new Intl.NumberFormat("de-DE")');
    await check('new Intl.DateTimeFormat("de-DE")');
    await check(
        'Intl.Collator.call(colTarget, "de-DE").resolvedOptions().locale');
    await check('Object.getOwnPropertySymbols(colTarget).length');
  },
]);
