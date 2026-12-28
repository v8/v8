// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} =
    InspectorTest.start('Tests side-effect-free Set.prototype methods.');

contextGroup.addScript(`
var sideEffect = 0;
var a = new Set([1, 2, 3]);
var b = new Set([2, 3, 4]);
var c = new Set([1, 2]);
var d = new Set([5, 6]);
var map = new Map([[2, 'x'], [4, 'y']]);
var pureSetLike = {
  size: 2,
  has: function(v) { return v === 2 || v === 4; },
  keys: function() { return [2, 4].values(); }
};
var badSetLikeSize = {
  get size() { sideEffect++; return 2; },
  has: function() { return false; },
  keys: function() { return [].values(); }
};
var badSetLikeSizeValueOf = {
  size: {valueOf: function() { sideEffect++; return 2; }},
  has: function() { return false; },
  keys: function() { return [].values(); }
};
var badSetLikeHas = {
  size: 10,
  has: function(v) { sideEffect++; return false; },
  keys: function() { return [].values(); }
};
var badSetLikeKeys = {
  size: 1,
  has: function(v) { return false; },
  keys: function() { sideEffect++; return [9].values(); }
};
var existingOtherIter = [2, 4].values();
var setLikeExistingIter = {
  size: 2,
  has: function() { return false; },
  keys: function() { return existingOtherIter; }
};
var setLikeBadReturn = {
  size: 2,
  has: function() { return false; },
  keys: function() {
    var i = 0;
    var vals = [2, 9];
    return {
      next: function() {
        if (i < vals.length) {
          var v = vals[i];
          i++;
          return {value: v, done: false};
        }
        return {done: true};
      },
      return: function() {
        sideEffect++;
        return {done: true};
      }
    };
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
  async function testFastPathSets() {
    await check('c.isSubsetOf(a)');
    await check('a.isSubsetOf(c)');
    await check('a.isSupersetOf(c)');
    await check('c.isSupersetOf(a)');
    await check('a.isDisjointFrom(d)');
    await check('a.isDisjointFrom(b)');
  },

  async function testFastPathMap() {
    await check('c.isSubsetOf(map)');
    await check('a.isSupersetOf(map)');
    await check('d.isDisjointFrom(map)');
  },

  async function testSlowPathSetLike() {
    await check('new Set([2]).isSubsetOf(pureSetLike)');
    await check('a.isSupersetOf(pureSetLike)');
    await check('a.isDisjointFrom(pureSetLike)');
    await check('a.isSupersetOf(badSetLikeSize)');
    await check('a.isSupersetOf(badSetLikeSizeValueOf)');
    await check('a.isSubsetOf(badSetLikeHas)');
    await check('a.isSupersetOf(badSetLikeKeys)');
    await check('a.isSupersetOf(setLikeExistingIter)');
    await check('a.isDisjointFrom(setLikeBadReturn)');
    await check('a.isSupersetOf(setLikeBadReturn)');
    await check('Set.prototype.isSubsetOf.call({}, a)');
  },

  async function testDisallowedSetMethods() {
    await check('a.union(b)');
    await check('a.intersection(b)');
    await check('a.difference(b)');
    await check('a.symmetricDifference(b)');
    await check('sideEffect');
  },
]);
