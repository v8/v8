// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Regression test for stale VirtualObject entries in TurboFan escape analysis
// when a TypeGuard stored in a virtual slot transiently acquires and drops a
// replacement before its upstream StoreField is popped from the revisit stack.

function barrier() {}
%NeverOptimizeFunction(barrier);

const items = [{}];
items.extra = true;
const holder = {x: 0, y: 0, items};
const carrier = {via: holder};

function trigger(should_return, skip, take_branch) {
  outer: while (true) {
    let keep_outer_loop = 0;
    while (true) {
      const token = barrier();
      const p = {first: null, data: 0, link: 0};
      p.link = p;
      if (!skip) {
        if (token | 0) continue outer;
        p.first = trigger.bind(null, p, 1);
        p.data = p;
        barrier();
        p.link.data = carrier;
        p.data.via.items[0] = null;
        p.first = null;
        p.data = 0;
      }
      const link = p.link;
      p.link = 0;
      if (take_branch) {
        p.first = carrier;
        p.data = 1;
        p.link = 1;
        p.t1a = 0;
      } else {
        p.t1b = 1;
      }
      {
        let slot1;
        let slot2;
        if (false) () => [slot1, slot2];
        slot1 = link;
        barrier();
        const box = {d: 0};
        box.d = slot1;
        const tg = box.d;
        const tmp = {a: 0};
        slot2 = tg;
        const is_null = tg === null;
        if (take_branch) {
          tmp.a = is_null;
          barrier();
        } else {
          tmp.a = is_null;
        }
        const loaded = slot2;
        barrier(loaded);
        if (should_return) return loaded;
      }
      while (skip) {}
    }
  }
}

%PrepareFunctionForOptimization(trigger);
assertEquals(1, trigger(true, false, true).link);
assertEquals(1, trigger(true, true, false).t1b);
%OptimizeFunctionOnNextCall(trigger);
assertEquals(1, trigger(true, true, false).t1b);

// Ensure a virtual receiver loaded through a replaced LoadField is still marked
// as escaping when observed by a lazy-deopt FrameState (for .getThis()).
(function testFrameStateEscapesReplacedReceiver() {
  function capture() {
    return new Error().stack;
  }
  %NeverOptimizeFunction(capture);

  function Receiver() {
    this.tag = 42;
  }
  Receiver.prototype.method = function() {
    return capture();
  };

  function test() {
    const receiver = new Receiver();
    {
      let slot;
      if (false) () => slot;
      slot = receiver;
      barrier();
      const loaded = slot;
      return loaded.method().tag;
    }
  }

  const saved_prepare = Error.prepareStackTrace;
  Error.prepareStackTrace = (err, stack) => stack[1].getThis();
  try {
    %PrepareFunctionForOptimization(Receiver);
    %PrepareFunctionForOptimization(Receiver.prototype.method);
    %PrepareFunctionForOptimization(test);
    assertEquals(42, test());
    assertEquals(42, test());
    %OptimizeFunctionOnNextCall(test);
    assertEquals(42, test());
  } finally {
    Error.prepareStackTrace = saved_prepare;
  }
})();
