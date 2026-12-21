// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

function nop() {}
%NeverOptimizeFunction(nop);

// 1. Verify that AssumeType does not force its input Allocation to escape.
// Loading an outer context via PREVIOUS_INDEX emits AssumeType[Context]; the
// outer FunctionContext (and the Payload stored in it) must stay elided.
function testAssumeTypeDoesNotEscapeContext() {
  function Box(f) {
    this.f = f;
  }

  function Payload(v) {
    this.x = v;
  }

  function makeNested(val) {
    let outer = new Payload(val);
    if (val === -1) outer = new Payload(0);
    let fn;
    {
      let inner = 1;
      if (val === -2) inner = 2;
      fn = () => outer.x + inner;
    }
    %AssertEscapeAnalysisElided(outer);
    return fn;
  }

  Function.prototype.m_assume_type_ok = 1;
  try {
    function invoke(g) {
      g.m_assume_type_ok;
      return g();
    }

    const f1 = makeNested(1);
    const f2 = makeNested(2);
    for (const fn of [f1, invoke, makeNested, Box, Payload]) {
      %PrepareFunctionForOptimization(fn);
    }
    for (let i = 0; i < 5; i++) {
      invoke(f1);
      invoke(f2);
    }

    function foo(v) {
      const fn = makeNested(v);
      const box = new Box(fn);
      nop();
      return invoke(box.f);
    }

    %PrepareFunctionForOptimization(foo);
    assertEquals(11, foo(10));
    assertEquals(21, foo(20));
    %OptimizeFunctionOnNextCall(foo);
    assertEquals(31, foo(30));
    assertOptimized(foo);
  } finally {
    delete Function.prototype.m_assume_type_ok;
  }
}
testAssumeTypeDoesNotEscapeContext();

// 2. Verify that a dead polymorphic arm cannot overwrite Context::PREVIOUS_INDEX
// (offset 12) on an elided Context Allocation. Without ContextShape marking
// scope_info and previous as kConstAfterInit header fields, this crashes in
// EscapeAnalysisData::IsIncompatibleLoad on DCHECK(map->IsContextMap()) once
// AssumeType no longer escapes the overwritten non-Context Allocation.
function testContextPreviousNotOverwrittenInDeadArm() {
  function MapA() {
    // offset 12 = Context::OffsetOfElementAt(PREVIOUS_INDEX).
    this.p = {};
  }
  function MapB() {
    this.q = {};
    this.p = {};
  }
  function m2_a(bad, g) {
    this.p = bad;
    g.m_ctx_prev;
    return g();
  }
  function m2_b(bad, g) {
    return 0;
  }
  MapA.prototype.m2 = m2_a;
  MapB.prototype.m2 = m2_b;

  function Wrong(c) {
    this.a = 1;
    this.b = 1;
    // offset 20 = offsetof(JSFunction, context_).
    this.c = c;
    this.d = 1;
  }
  function Box(p, q) {
    this.p = p;
    this.q = q;
  }

  function m1_wrong(bad, g) {
    // Loads JSFunction::context_ as AnyHeapObject (no stable_field_map).
    const v = this.c;
    return v.m2(bad, g);
  }
  function m1_fn(bad, g) {
    return 42;
  }

  Wrong.prototype.m_ctx_prev = m1_wrong;
  Function.prototype.m_ctx_prev = m1_fn;

  try {
    function dispatch(o, bad, g) {
      return o.m_ctx_prev(bad, g);
    }

    function BadObj() {
      this.x = 1;
      // offset 16 = Context::OffsetOfElementAt(MIN_CONTEXT_SLOTS).
      this.y = 2;
    }

    function makeClosure(val) {
      let outerSlot = val;
      if (val === -1) outerSlot = 0;
      let fn;
      {
        let innerSlot = val + 1;
        if (val === -2) innerSlot = 0;
        fn = () => outerSlot + innerSlot;
      }
      return fn;
    }

    const a1 = new MapA();
    const b1 = new MapB();
    const w1 = new Wrong(a1);
    // Giving Wrong.c two distinct HeapObject maps keeps its type AnyHeapObject.
    const w2 = new Wrong(b1);

    const fn1 = makeClosure(1);
    const fn2 = makeClosure(2);
    const bx1 = new Box(w1, fn1);
    bx1.p = fn1;
    bx1.q = fn2;

    for (const f of [
      fn1, m1_wrong, m1_fn, m2_a, m2_b, dispatch, makeClosure, Box, MapA, MapB,
      Wrong, BadObj
    ]) {
      %PrepareFunctionForOptimization(f);
    }
    for (let i = 0; i < 5; i++) {
      dispatch(w1, {}, fn1);
      dispatch(w1, {}, fn2);
      dispatch(w2, {}, fn2);
      dispatch(fn1, {}, fn1);
    }

    function foo() {
      w1.c;
      const bad = new BadObj();
      const fn = makeClosure(10);
      const box = new Box(fn, fn);
      nop();
      return dispatch(box.p, bad, box.q);
    }

    %PrepareFunctionForOptimization(foo);
    assertEquals(42, foo());
    assertEquals(42, foo());
    %OptimizeFunctionOnNextCall(foo);
    assertEquals(42, foo());
    assertOptimized(foo);
  } finally {
    delete Function.prototype.m_ctx_prev;
  }
}
testContextPreviousNotOverwrittenInDeadArm();
