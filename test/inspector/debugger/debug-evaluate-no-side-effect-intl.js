// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free Intl supportedValuesOf, range, and DurationFormat builtins.');

contextGroup.addScript(`
var sideEffect = 0;
var nf = new Intl.NumberFormat('en-US');
var pr = new Intl.PluralRules('en-US');
var df = new Intl.DurationFormat('en-US', {style: 'short'});
var dfDigital = new Intl.DurationFormat('en-US', {style: 'digital', fractionalDigits: 2});
var dfLong = new Intl.DurationFormat('en-US', {style: 'long'});
var dfNarrow = new Intl.DurationFormat('en-US', {style: 'narrow'});
var badOpts = {
  get style() {
    sideEffect++;
    return 'short';
  }
};
var badDuration = {
  get hours() {
    sideEffect++;
    return 1;
  }
};
var badNum = {
  valueOf: function() {
    sideEffect++;
    return 2;
  }
};
var badKey = {
  toString: function() {
    sideEffect++;
    return 'unit';
  }
};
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

async function checkOk(expression) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    throwOnSideEffect: true,
  });
  if (result.exceptionDetails) {
    InspectorTest.log(expression + ': THREW ' + result.result.className);
    return;
  }
  InspectorTest.log(expression + ': ok');
}

InspectorTest.runAsyncTestSuite([
  async function testIntlSupportedValuesOf() {
    await check('Intl.supportedValuesOf("unit").includes("meter")');
    await check('Intl.supportedValuesOf("calendar").includes("iso8601")');
    await check('Intl.supportedValuesOf("collation").length > 0');
    await check('Intl.supportedValuesOf("currency").includes("USD")');
    await check('Intl.supportedValuesOf("numberingSystem").includes("latn")');
    await check('Intl.supportedValuesOf("timeZone").length > 0');
    await check('Intl.supportedValuesOf("unknown")');
    await check('Intl.supportedValuesOf(badKey)');
    await check(
        '(1234n).toLocaleString({get 0() { sideEffect++; return "en"; }})');
  },

  async function testNumberFormatAndPluralRulesRange() {
    await check('nf.formatRange(1, 3)');
    await check('nf.formatRange(2, 2)');
    await check('nf.formatRange(1n, 3n)');
    await check('nf.formatRange(undefined, 3)');
    await check('nf.formatRange(NaN, 3)');
    await check('nf.formatRange(badNum, 3)');
    await check('Intl.NumberFormat.prototype.formatRange.call({}, 1, 3)');
    await check('nf.formatRangeToParts(1, 3).length > 0');
    await check('nf.formatRangeToParts(1, undefined)');
    await check('typeof pr.selectRange(1, 5) === "string"');
    await check('pr.selectRange(undefined, 5)');
    await check('pr.selectRange(NaN, 5)');
    await check('pr.selectRange(badNum, 5)');
    await check('Intl.PluralRules.prototype.selectRange.call({}, 1, 5)');
  },

  async function testDurationFormat() {
    await check('Intl.DurationFormat.supportedLocalesOf(["en-US"])');
    await checkOk('new Intl.DurationFormat("en-US")');
    await check('df.format({hours: 1, minutes: 30})');
    await check('df.format({hours: -1, minutes: -30})');
    await check(
        'dfDigital.format({hours: 1, minutes: 2, seconds: 3, milliseconds: 450})');
    await check('dfLong.format({days: 2, seconds: 0})');
    await check('dfNarrow.format({minutes: 5})');
    await check('df.format({hours: 1, minutes: -1})');
    await check('df.formatToParts({hours: 1, seconds: 2}).length > 0');
    await check(
        'dfDigital.formatToParts({hours: 1, minutes: 2, seconds: 3}).length > 0');
    await check('df.resolvedOptions().style');
    await check('dfDigital.resolvedOptions().fractionalDigits');
    await check('Intl.DurationFormat.prototype.format.call({}, {hours: 1})');
    await check('Intl.DurationFormat.prototype.resolvedOptions.call({})');
    await check('new Intl.DurationFormat("en-US", badOpts)');
    await check('df.format(badDuration)');
    await check('sideEffect');
  },
]);
