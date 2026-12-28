// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} = InspectorTest.start(
    'Tests side-effect-free Object, Function, Reflect, and Iterator metadata builtins.');

contextGroup.addScript(`
var sideEffect = 0;
var proto = {p: 1};
function myGetter() { return 42; }
function mySetter(v) { sideEffect = v; }
function protoGetter() { return 99; }
var baseWithGetter = {};
Object.defineProperty(baseWithGetter, 'g', {get: protoGetter});
var obj = Object.create(proto);
Object.defineProperty(obj, 'x', {get: myGetter, set: mySetter});
var badObj = {
  get x() {
    sideEffect++;
    return 1;
  }
};
var badKey = {
  toString: function() {
    sideEffect++;
    return 'x';
  }
};
var pureProxyProto = new Proxy(baseWithGetter, {
  getOwnPropertyDescriptor: function(t, k) {
    return Object.getOwnPropertyDescriptor(t, k);
  },
  getPrototypeOf: function(t) {
    return Object.getPrototypeOf(t);
  }
});
var nullProtoProxy = new Proxy({}, {
  getOwnPropertyDescriptor: function(t, k) { return undefined; },
  getPrototypeOf: function(t) { return null; }
});
var sideEffectProxyProto = new Proxy({}, {
  getOwnPropertyDescriptor: function(t, k) {
    sideEffect++;
    return undefined;
  }
});
var childOfPureProxy = Object.create(pureProxyProto);
var childOfNullProxy = Object.create(nullProtoProxy);
var childOfBadProxy = Object.create(sideEffectProxyProto);
var pureProxyTarget = new Proxy({a: 10}, {
  get: function(t, k, r) { return t[k]; }
});
var badProxyTarget = new Proxy({a: 10}, {
  get: function(t, k, r) {
    sideEffect++;
    return 1;
  }
});
var receiverTarget = {
  get val() { return this.n; }
};
var receiverObj = {n: 77};
function Ctor() {}
var inst = new Ctor();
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
  async function testObjectBuiltins() {
    await check('Object.fromEntries([["a", 1], ["b", 2]])');
    await check('obj.__proto__ === proto');
    await check(
        'Object.prototype.__lookupGetter__.call(obj, "x") === myGetter');
    await check(
        'Object.prototype.__lookupSetter__.call(obj, "x") === mySetter');
    await check('obj.__lookupGetter__("p")');
    await check('obj.__lookupGetter__("missing")');
    await check('obj.__lookupSetter__("missing")');
    await check('childOfPureProxy.__lookupGetter__("g") === protoGetter');
    await check('childOfPureProxy.__lookupSetter__("g")');
    await check('childOfNullProxy.__lookupGetter__("missing")');
    await check('childOfBadProxy.__lookupGetter__("x")');
    await check('Object.prototype.__lookupGetter__.call(null, "x")');
    await check('Object.prototype.__lookupSetter__.call(undefined, "x")');
    await check('obj.__lookupGetter__(badKey)');
    await check('obj.__lookupSetter__(badKey)');
    await check('Object.prototype.__proto__ === null');
    await check(
        'Object.getOwnPropertyDescriptor(Object.prototype, "__proto__").get.call(null)');
    await check('obj.__proto__ = {}');
  },

  async function testReflectAndFunction() {
    await check('Reflect.get(obj, "p")');
    await check('Reflect.get(receiverTarget, "val", receiverObj)');
    await check('Reflect.get(pureProxyTarget, "a")');
    await check('Reflect.get(badProxyTarget, "a")');
    await check('Reflect.get(childOfPureProxy, "g")');
    await check('Reflect.get(badObj, "x")');
    await check('Reflect.get(1, "p")');
    await check('Reflect.get(obj, badKey)');
    await check('Function.prototype[Symbol.hasInstance].call(Ctor, inst)');
    await check('Function.prototype[Symbol.hasInstance].call(Ctor, {})');
    await check('Function.prototype()');
  },

  async function testIteratorMetadata() {
    await check('Iterator.prototype.constructor === Iterator');
    await check('Iterator.prototype[Symbol.toStringTag]');
    await check('sideEffect');
  },
]);
