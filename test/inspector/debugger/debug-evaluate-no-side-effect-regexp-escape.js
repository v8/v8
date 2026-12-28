// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free RegExp static getters, escape, and toString.');

contextGroup.addScript(`
var sideEffect = 0;
var re = /foo/gi;
/(a)(b)/.exec('>>ab<<');
var badToStringObj = {
  get source() {
    sideEffect++;
    return 'x';
  },
  flags: ''
};
var badToStringFlags = {
  source: 'x',
  get flags() {
    sideEffect++;
    return '';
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

InspectorTest.runAsyncTestSuite([
  async function testRegExpEscape() {
    await check('RegExp.escape("")');
    await check('RegExp.escape("a.b*c?")');
    await check('RegExp.escape("0abc")');
    await check('RegExp.escape("\\\\n\\\\t\\\\u000b\\\\u000c\\\\r")');
    await check('RegExp.escape("\\n\\t \\u00a0")');
    await check('RegExp.escape("\\u03b1.\\u2028\\u2029")');
    await check('RegExp.escape("😀")');
    await check('RegExp.escape("\\ud83d")');
    await check('RegExp.escape("\\ude00")');
    await check('RegExp.escape(123)');
  },

  async function testRegExpToString() {
    await check('re.toString()');
    await check('RegExp.prototype.toString.call({source: "x", flags: "g"})');
    await check('RegExp.prototype.toString.call(1)');
    await check('RegExp.prototype.toString.call(badToStringObj)');
    await check('RegExp.prototype.toString.call(badToStringFlags)');
  },

  async function testRegExpStaticGetters() {
    await check('RegExp.input');
    await check('RegExp.lastMatch');
    await check('RegExp.lastParen');
    await check('RegExp.leftContext');
    await check('RegExp.rightContext');
    await Protocol.Runtime.evaluate({expression: '/no-cap/.exec("no-cap")'});
    await check('RegExp.lastParen');
    await check('RegExp.input = "z"');
    await check('sideEffect');
  },
]);
