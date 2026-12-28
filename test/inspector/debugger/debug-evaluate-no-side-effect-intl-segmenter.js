// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} =
    InspectorTest.start('Tests side-effect-free Intl.Segmenter builtins.');

contextGroup.addScript(`
var sideEffect = 0;
var segWord = new Intl.Segmenter('en-US', {granularity: 'word'});
var segGrapheme = new Intl.Segmenter('en-US', {granularity: 'grapheme'});
var segSentence = new Intl.Segmenter('en-US', {granularity: 'sentence'});
var segments = segWord.segment('hello world');
var graphemeSegs = segGrapheme.segment('a\\u03b1');
var badOpts = {
  get granularity() {
    sideEffect++;
    return 'word';
  }
};
var badIdx = {
  valueOf: function() {
    sideEffect++;
    return 0;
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
  async function testSegmenter() {
    await check('Intl.Segmenter.supportedLocalesOf(["en-US"])');
    await checkOk('new Intl.Segmenter("en-US", {granularity: "word"})');
    await checkOk('new Intl.Segmenter("en-US", {granularity: "grapheme"})');
    await checkOk('new Intl.Segmenter("en-US", {granularity: "sentence"})');
    await check('new Intl.Segmenter("en-US", {granularity: "invalid"})');
    await check('segWord.resolvedOptions().granularity');
    await check('segGrapheme.resolvedOptions().granularity');
    await check('segSentence.resolvedOptions().granularity');
    await check('Intl.Segmenter.prototype.resolvedOptions.call({})');
    await checkOk('segWord.segment("abc")');
    await check('Intl.Segmenter.prototype.segment.call({}, "abc")');
    await check('segments.containing(0)');
    await check('segments.containing(5)');
    await check('segments.containing(-1)');
    await check('segments.containing(99)');
    await check('graphemeSegs.containing(1).segment');
    await check('segments.containing(badIdx)');
    await checkOk('segments[Symbol.iterator]()');
    await check('new Intl.Segmenter("en-US", badOpts)');
    await check('sideEffect');
  },
]);
