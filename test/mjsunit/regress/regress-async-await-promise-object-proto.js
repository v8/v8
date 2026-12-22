// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Verifies ECMA-262 PromiseResolve step 1 (IsPromise -> Get("constructor"))
// when a JSPromise's prototype is mutated to Object.prototype.

let completed = false;

(async () => {
  // Case 1: Promise with Object.prototype and own constructor = Promise must
  // still be unwrapped by `await`, `yield`, and `for await`.
  const p = Promise.resolve(42);
  Object.setPrototypeOf(p, Object.prototype);
  p.constructor = Promise;

  assertEquals(42, await p);

  async function* genYieldPromise() {
    yield p;
  }
  const r1 = await genYieldPromise().next();
  assertEquals(42, r1.value);
  assertFalse(r1.done);

  // Also test through fused for-await (empty microtask queue, top-level
  // resume).
  await 0;
  const results = [];
  for await (const x of genYieldPromise()) {
    results.push(x);
  }
  assertEquals([42], results);

  // Case 2: Promise with Object.prototype must still look up "constructor"
  // (observable via a getter on Object.prototype or own getter).
  let ctorGets = 0;
  const p2 = Promise.resolve(99);
  Object.setPrototypeOf(p2, Object.prototype);
  Object.defineProperty(p2, 'constructor', {
    get() {
      ctorGets++;
      return Promise;
    },
    configurable: true,
  });
  assertEquals(99, await p2);
  assertEquals(1, ctorGets);

  async function* genYieldPromise2() {
    yield p2;
  }
  await 0;
  for await (const x of genYieldPromise2()) {
    assertEquals(99, x);
  }
  assertEquals(2, ctorGets);

  completed = true;
})();

%PerformMicrotaskCheckpoint();
assertTrue(completed);
