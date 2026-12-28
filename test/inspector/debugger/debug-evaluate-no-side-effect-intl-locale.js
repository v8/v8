// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} =
    InspectorTest.start('Tests side-effect-free Intl.Locale methods.');

contextGroup.addScript(`
var loc = new Intl.Locale('en-US-u-fw-mon-ca-gregory-co-phonebk-hc-h12-nu-latn');
var locVar = new Intl.Locale('de-DE-1996');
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
  async function testIntlLocaleMethods() {
    await check('loc.firstDayOfWeek');
    await check('loc.getCalendars().length > 0');
    await check('loc.getCollations().length > 0');
    await check('loc.getHourCycles().length > 0');
    await check('loc.getNumberingSystems().length > 0');
    await check('loc.getTextInfo().direction');
    await check('loc.getTimeZones().length > 0');
    await check('typeof loc.getWeekInfo().firstDay === "number"');
    await check('locVar.variants');
  },
]);
