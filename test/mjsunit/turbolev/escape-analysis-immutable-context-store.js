// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

// Verify that a dead polymorphic arm writing to an offset that collides with
// an elided JSFunction's context_ slot cannot overwrite it in escape analysis.

function nop() {}
%NeverOptimizeFunction(nop);

function opaque(v) {
  return v;
}
%NeverOptimizeFunction(opaque);

function makeClosure(val) {
  let slot = val;
  if (val === -1) slot = 0;
  return () => slot;
}

function Wrong(c) {
  this.a = 1;
  this.b = 1;
  // Same offset as JSFunction::context_.
  this.c = c;
  this.d = 1;
}

function Box(p, q) {
  this.p = p;
  this.q = q;
}

function m1_wrong(c, g) {
  this.c = c;
  g.m_imm_ctx;
  return g();
}

function m1_fn(c, g) {
  return 42;
}

Wrong.prototype.m_imm_ctx = m1_wrong;
Function.prototype.m_imm_ctx = m1_fn;

try {
  function dispatch(o, c, g) {
    return o.m_imm_ctx(c, g);
  }

  const fn1 = makeClosure(1);
  const fn2 = makeClosure(2);
  const w1 = new Wrong({});
  const bx1 = new Box(w1, fn1);
  bx1.p = fn1;
  bx1.q = fn2;

  for (const f of [fn1, m1_wrong, m1_fn, dispatch, makeClosure, Box]) {
    %PrepareFunctionForOptimization(f);
  }
  for (let i = 0; i < 5; i++) {
    dispatch(w1, {}, fn1);
    dispatch(w1, {}, fn2);
    dispatch(fn1, {}, fn1);
  }

  function foo(v) {
    w1.c;
    const c = opaque(v);
    const fn = makeClosure(10);
    const box = new Box(fn, fn);
    nop();
    return dispatch(box.p, c, box.q);
  }

  %PrepareFunctionForOptimization(foo);
  assertEquals(42, foo({}));
  assertEquals(42, foo({}));
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(42, foo({}));
  assertOptimized(foo);

  // Dead polymorphic arm stores a candidate allocation into an immutable
  // context slot of a JSFunction that later escapes. Escape analysis must
  // still record the allocation dependency so the stored object is not
  // elided while the store remains in the graph.
  function Empty() {}
  %PrepareFunctionForOptimization(Empty);
  function testEscapingFunctionKeepsStoredValue() {
    w1.c;
    const empty = new Empty();
    const fn = makeClosure(10);
    const box = new Box(fn, fn);
    nop();
    const res = dispatch(box.p, empty, box.q);
    globalThis.escaped_fn = fn;
    return res;
  }

  %PrepareFunctionForOptimization(testEscapingFunctionKeepsStoredValue);
  assertEquals(42, testEscapingFunctionKeepsStoredValue());
  assertEquals(42, testEscapingFunctionKeepsStoredValue());
  %OptimizeFunctionOnNextCall(testEscapingFunctionKeepsStoredValue);
  assertEquals(42, testEscapingFunctionKeepsStoredValue());
  assertOptimized(testEscapingFunctionKeepsStoredValue);
  delete globalThis.escaped_fn;
} finally {
  delete Function.prototype.m_imm_ctx;
}
