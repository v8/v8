// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests kRequiresRuntimeChecks Intl.Segmenter iterator builtin.');

contextGroup.addScript(`
var seg = new Intl.Segmenter('en-US', {granularity: 'word'});
var segGrapheme = new Intl.Segmenter('en-US', {granularity: 'grapheme'});
var segments = seg.segment('hi there');
var graphemeSegs = segGrapheme.segment('a\\u03b1');
var existingSegIter = segments[Symbol.iterator]();
var segIterProto = Object.getPrototypeOf(existingSegIter);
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
  async function testSegmentIterator() {
    await check('segments[Symbol.iterator]().next().value.segment');
    await check(
        'segments[Symbol.iterator]().map(function(s) { return s.segment; }).toArray()');
    await check(
        'graphemeSegs[Symbol.iterator]().map(function(s) { return s.segment; }).toArray()');
    await check(
        '(function() { var it = seg.segment("x")[Symbol.iterator](); it.next(); return it.next(); })()');
    await check('segIterProto.next.call({})');
    await check('existingSegIter.next()');
  },
]);
