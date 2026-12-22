// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --async-stack-traces --expose-gc

// Tests empty-queue direct-await optimizations (Tier 1 producer-side yield
// elision, Tier 2 flat for-await, and Tier 2b nested for-await chains) against
// ECMA-262 microtask ordering, re-entrancy, stack trace, GC, and protector
// rules. Each test runs sequentially so the microtask queue is genuinely empty
// when testing fast paths, and protector-invalidating tests run last.

let allDone = false;

// 1. Flat for-await with primitives & plain objects (Tier 2), plus JIT warmup.
async function testFlatForAwait() {
  async function* nums(n) {
    for (let i = 0; i < n; i++) yield i;
  }
  async function* objs(n) {
    for (let i = 0; i < n; i++) yield {i};
  }
  await 0;
  let sum = 0;
  for await (const x of nums(200)) sum += x;
  assertEquals(19900, sum);

  let objSum = 0;
  for await (const o of objs(100)) objSum += o.i;
  assertEquals(4950, objSum);

  // Exercise across Ignition -> Baseline -> Maglev -> TurboFan.
  async function hotLoop(n) {
    let s = 0;
    for await (const x of nums(n)) s += x;
    return s;
  }
  %PrepareFunctionForOptimization(nums);
  %PrepareFunctionForOptimization(hotLoop);
  assertEquals(45, await hotLoop(10));
  assertEquals(45, await hotLoop(10));
  %OptimizeFunctionOnNextCall(nums);
  %OptimizeFunctionOnNextCall(hotLoop);
  assertEquals(4950, await hotLoop(100));
}

// 2. Nested for-await chain (Tier 1 + Tier 2 + Tier 2b) + async stack traces.
async function testNestedForAwaitAndStackTrace() {
  async function* leaf(n) {
    for (let i = 0; i < n; i++) yield {v: i};
  }
  async function* mid(n) {
    for await (const x of leaf(n)) {
      if (x.v === 2) {
        const stack = new Error('trace').stack;
        assertTrue(stack.includes('at mid'));
        assertTrue(stack.includes('at async driver'));
      }
      yield x.v * 2;
    }
  }
  async function driver() {
    await 0;
    const out = [];
    for await (const y of mid(5)) {
      out.push(y);
    }
    return out;
  }
  assertEquals([0, 2, 4, 6, 8], await driver());
}

// 3. Non-empty microtask queue before for-await MUST preserve 2-tick ordering.
async function testNonEmptyQueueBeforeForAwait() {
  await 0;
  const log = [];
  async function* gen() {
    log.push('gen0');
    yield 1;
    log.push('gen1');
  }
  Promise.resolve().then(() => {
    log.push('T1');
    Promise.resolve().then(() => log.push('T2'));
  });
  for await (const x of gen()) {
    log.push('body:' + x);
  }
  // Tick 0: gen0 -> enqueues M1 behind T1; consumer awaits pending P.
  // Tick 1 (T1): logs T1, enqueues T2 behind M1.
  // Tick 2 (M1): resolves P, enqueues M2 behind T2.
  // Tick 3 (T2): logs T2.
  // Tick 4 (M2): logs body:1, runs gen1 -> done.
  assertEquals(['gen0', 'T1', 'T2', 'body:1', 'gen1'], log);
}

// 4. Generator body enqueuing a microtask before yield MUST preserve ordering.
async function testQueueBecomesNonEmptyDuringGenerator() {
  await 0;
  const log = [];
  async function* gen() {
    log.push('gen');
    Promise.resolve().then(() => {
      log.push('T1');
      Promise.resolve().then(() => log.push('T2'));
    });
    yield 'v';
  }
  for await (const x of gen()) {
    log.push('body:' + x);
  }
  assertEquals(['gen', 'T1', 'T2', 'body:v'], log);

  // Also resume via PromiseFulfillReactionJobTask (`await 0`) before queueing
  // a microtask so IsResumedByCurrentMicrotask is true and
  // BranchIfMicrotaskQueueEmpty catches the non-empty queue.
  const logAfterAwait = [];
  async function* genAfterAwait() {
    await 0;
    logAfterAwait.push('gen');
    Promise.resolve().then(() => {
      logAfterAwait.push('T1');
      Promise.resolve().then(() => logAfterAwait.push('T2'));
    });
    yield 'v';
  }
  for await (const x of genAfterAwait()) {
    logAfterAwait.push('body:' + x);
  }
  assertEquals(['gen', 'T1', 'T2', 'body:v'], logAfterAwait);
}

// 5. Synchronous caller on stack MUST run before first for-await body.
async function testSyncCallerOnStack() {
  await 0;
  const log = [];
  async function* gen() {
    log.push('gen');
    yield 1;
  }
  async function runner() {
    for await (const x of gen()) {
      log.push('body:' + x);
    }
  }
  const p = runner();
  log.push('sync-after');
  await p;
  assertEquals(['gen', 'sync-after', 'body:1'], log);
}

// 6. Escaping .next() promise & g.next(); g.next(); ordering.
async function testEscapingNextPromise() {
  await 0;
  const log = [];
  async function* gen() {
    log.push('0');
    yield 'a';
    log.push('1');
    yield 'b';
  }
  const g = gen();
  const p1 = g.next();
  p1.then(r => log.push('p1:' + r.value));
  Promise.resolve().then(() => log.push('other'));
  const p2 = g.next();
  p2.then(r => log.push('p2:' + r.value));
  log.push('after');
  await Promise.all([p1, p2]);
  assertEquals(['0', 'after', '1', 'other', 'p1:a', 'p2:b'], log);
}

// 7. Re-entrant g.next() called from inside generator body during for-await.
async function testReentrantSelfNext() {
  await 0;
  const log = [];
  let g;
  async function* gen() {
    log.push('start');
    g.next().then(r => log.push('reentrant:' + r.value));
    yield 1;
    log.push('second');
    yield 2;
    log.push('end');
  }
  g = gen();
  for await (const x of g) {
    log.push('forawait:' + x);
  }
  assertEquals(['start', 'second', 'forawait:1', 'end', 'reentrant:2'], log);
}

// 8. Re-entrant outerGen.next() called from inner generator in nested chain.
async function testReentrantOuterNext() {
  await 0;
  const log = [];
  let outer;
  async function* inner() {
    outer.next().then(r => log.push('reentrant:' + r.value));
    yield 'a';
    yield 'b';
  }
  async function* outerGen() {
    for await (const x of inner()) {
      yield x;
    }
  }
  outer = outerGen();
  for await (const x of outer) {
    log.push('driver:' + x);
  }
  assertEquals(['driver:a', 'reentrant:b'], log);
}

// 9. Bailouts: thenable yield, throwing .then getter, internal await, yield*.
async function testBailoutPaths() {
  await 0;
  let thenCalls = 0;
  async function* gen() {
    yield 1;
    yield Promise.resolve(2);
    yield {
      then(res) {
        thenCalls++;
        res(3);
      },
    };
    const a = await Promise.resolve(4);
    yield a;
    yield* (async function*() {
      yield 5;
      yield 6;
    })();
    yield 7;
  }
  const out = [];
  for await (const x of gen()) out.push(x);
  assertEquals([1, 2, 3, 4, 5, 6, 7], out);
  assertEquals(1, thenCalls);

  // Queued requests across yield*: ResumeGenerator's trailing
  // AsyncGeneratorResumeNext synchronously resumes |g| for the second request
  // (where direct_resolve may also fire if the microtask queue is empty).
  {
    async function* inner() {
      yield 'a';
    }
    async function* outer() {
      yield* inner();
      yield 'b';
    }
    const g = outer();
    const p1 = g.next();
    const p2 = g.next();
    const p3 = g.next();
    assertEquals([
      {value: 'a', done: false},
      {value: 'b', done: false},
      {value: undefined, done: true},
    ], await Promise.all([p1, p2, p3]));
  }
  {
    const customAsyncIter = {
      [Symbol.asyncIterator]() {
        return {
          next() {
            return Promise.resolve({value: 'a', done: false});
          },
        };
      },
    };
    async function* outerThrow() {
      try {
        yield* customAsyncIter;
      } catch (e) {
        yield 'caught:' + e.name;
      }
    }
    const g = outerThrow();
    const p1 = g.next();
    // No .then() attached to p1 so microtask queue stays empty when yield*
    // resolves p1 and AsyncGeneratorResumeNext synchronously runs throw().
    const p2 = g.throw('boom');
    assertEquals({value: 'caught:TypeError', done: false}, await p2);
    assertEquals({value: 'a', done: false}, await p1);
  }

  // Throwing .then getter must reject the for-await iteration.
  async function* badThen() {
    yield {
      get then() {
        throw new Error('boom-then');
      },
    };
  }
  let caught = null;
  try {
    for await (const x of badThen()) {
    }
  } catch (e) {
    caught = e.message;
  }
  assertEquals('boom-then', caught);
}

// 10. Synchronous throw inside generator and break + finally.
async function testThrowAndBreakFinally() {
  await 0;
  let finallyRan = false;
  async function* genBreak() {
    try {
      yield 1;
      yield 2;
      yield 3;
    } finally {
      finallyRan = true;
    }
  }
  const out = [];
  for await (const x of genBreak()) {
    out.push(x);
    if (x === 2) break;
  }
  assertEquals([1, 2], out);
  assertTrue(finallyRan);

  async function* genThrow() {
    yield 1;
    throw new Error('sync-throw');
  }
  let msg = null;
  const vals = [];
  try {
    for await (const x of genThrow()) vals.push(x);
  } catch (e) {
    msg = e.message;
  }
  assertEquals([1], vals);
  assertEquals('sync-throw', msg);
}

// 11. Already-closed async generator & explicit return with thenable.
async function testClosedAndExplicitReturn() {
  await 0;
  async function* gen() {
    yield 1;
  }
  const g = gen();
  assertEquals({value: 1, done: false}, await g.next());
  assertEquals({value: undefined, done: true}, await g.next());
  let ran = false;
  for await (const x of g) ran = true;
  assertFalse(ran);

  let retAwaited = false;
  async function* genExplicitReturn() {
    yield 1;
    return {
      then(res) {
        retAwaited = true;
        res(99);
      },
    };
  }
  const out = [];
  for await (const x of genExplicitReturn()) out.push(x);
  assertEquals([1], out);
  assertTrue(retAwaited);
}

// 12. Monkey-patched .next on generator instance.
async function testMonkeyPatchedNext() {
  await 0;
  async function* gen() {
    yield 1;
    yield 2;
  }
  const g = gen();
  const origNext = g.next.bind(g);
  let calls = 0;
  g.next = function() {
    calls++;
    return origNext();
  };
  const out = [];
  for await (const x of g) out.push(x);
  assertEquals([1, 2], out);
  assertEquals(3, calls);
}

// 13. Cross-realm async generator.
async function testCrossRealm() {
  await 0;
  const realm = Realm.create();
  const gen =
      Realm.eval(realm, `(async function*() { yield 10; yield 20; })()`);
  const out = [];
  for await (const x of gen) out.push(x);
  assertEquals([10, 20], out);

  // Also with two `await 0`s before each `yield` so the outer realm's adoption
  // job for the foreign next() promise drains first and direct_resolve runs in
  // the foreign realm's native context.
  const genAfterAwait = Realm.eval(
      realm,
      `(async function*() {
         await 0; await 0; yield 10;
         await 0; await 0; yield 20;
       })()`);
  const outAfterAwait = [];
  for await (const x of genAfterAwait) outAfterAwait.push(x);
  assertEquals([10, 20], outAfterAwait);
}

// 14. GC inside generator body (clears CurrentMicrotaskQueue cache).
async function testGCInsideGenerator() {
  await 0;
  async function* genGC() {
    gc();
    yield 1;
    gc();
    yield {a: 2};
    gc();
  }
  const out = [];
  for await (const x of genGC()) out.push(x);
  assertEquals([1, {a: 2}], out);

  // Also after `await 0` so GC runs while IsResumedByCurrentMicrotask is true
  // right before BranchIfMicrotaskQueueEmpty.
  async function* genGCAfterAwait() {
    await 0;
    gc();
    yield 1;
    await 0;
    gc();
    yield {a: 2};
    gc();
  }
  const outAfterAwait = [];
  for await (const x of genGCAfterAwait()) outAfterAwait.push(x);
  assertEquals([1, {a: 2}], outAfterAwait);
}

// 15. Object.prototype.done / value accessors must NOT be observed.
async function testObjectProtoDoneValue() {
  await 0;
  let accessed = false;
  Object.defineProperty(Object.prototype, 'done', {
    get() {
      accessed = true;
      return true;
    },
    configurable: true,
  });
  Object.defineProperty(Object.prototype, 'value', {
    get() {
      accessed = true;
      return -1;
    },
    configurable: true,
  });
  try {
    async function* gen() {
      yield 1;
      yield 2;
    }
    const out = [];
    for await (const x of gen()) out.push(x);
    assertEquals([1, 2], out);
    assertFalse(accessed);
  } finally {
    delete Object.prototype.done;
    delete Object.prototype.value;
  }
}

// 16. Nested microtask checkpoint & catch-block for-await (PromiseRejectReaction).
async function testNestedCheckpointAndCatchForAwait() {
  async function* gen(n) {
    for (let i = 0; i < n; i++) yield i;
  }
  // Resume via PromiseRejectReactionJobTask, then run for-await.
  let sum = 0;
  try {
    await Promise.reject('err');
  } catch (e) {
    assertEquals('err', e);
    for await (const x of gen(5)) sum += x;
  }
  assertEquals(10, sum);

  // Resume an async generator itself via PromiseRejectReactionJobTask before
  // yielding, exercising IsResumedByCurrentMicrotask + direct_resolve on the
  // reject reaction path.
  async function* genAfterReject() {
    try {
      await Promise.reject('gen-err');
    } catch (e) {
      assertEquals('gen-err', e);
    }
    yield 1;
    try {
      await Promise.reject('gen-err-2');
    } catch (e) {
      assertEquals('gen-err-2', e);
    }
    yield {v: 2};
  }
  const rejectOut = [];
  for await (const x of genAfterReject()) rejectOut.push(x);
  assertEquals([1, {v: 2}], rejectOut);

  // Calling %PerformMicrotaskCheckpoint() inside a running microtask is a
  // no-op on the same MicrotaskQueue; the queued microtask must still run in
  // order before yield 2 completes.
  const log = [];
  async function* genWithCheckpoint() {
    yield 1;
    Promise.resolve().then(() => log.push('mt'));
    %PerformMicrotaskCheckpoint();
    log.push('after-checkpoint');
    yield 2;
  }
  for await (const x of genWithCheckpoint()) log.push('body:' + x);
  assertEquals(['body:1', 'after-checkpoint', 'mt', 'body:2'], log);

  const logAfterAwait = [];
  async function* genWithCheckpointAfterAwait() {
    await 0;
    yield 1;
    await 0;
    Promise.resolve().then(() => logAfterAwait.push('mt'));
    %PerformMicrotaskCheckpoint();
    logAfterAwait.push('after-checkpoint');
    yield 2;
  }
  for await (const x of genWithCheckpointAfterAwait()) {
    logAfterAwait.push('body:' + x);
  }
  assertEquals(['body:1', 'after-checkpoint', 'mt', 'body:2'], logAfterAwait);
}

// 17. Mutating Object.prototype.then & Promise.prototype.constructor mid-loop
// (runs last because it invalidates isolate protectors).
async function testProtectorInvalidations() {
  await 0;
  let thenGetsAfterAwait = 0;
  async function* genMutateThenAfterAwait() {
    await 0;
    yield 1;
    await 0;
    Object.defineProperty(Object.prototype, 'then', {
      get() {
        thenGetsAfterAwait++;
        return undefined;
      },
      configurable: true,
    });
    yield 2;
  }
  const out0 = [];
  try {
    for await (const x of genMutateThenAfterAwait()) out0.push(x);
  } finally {
    delete Object.prototype.then;
  }
  assertEquals([1, 2], out0);
  // yield 2 -> AsyncGeneratorResolve checks iterResult.then (1) + done:true (1)
  assertEquals(2, thenGetsAfterAwait);

  let thenGets = 0;
  async function* genMutateThen() {
    yield 1;
    Object.defineProperty(Object.prototype, 'then', {
      get() {
        thenGets++;
        return undefined;
      },
      configurable: true,
    });
    yield 2;
  }
  const out1 = [];
  try {
    for await (const x of genMutateThen()) out1.push(x);
  } finally {
    delete Object.prototype.then;
  }
  assertEquals([1, 2], out1);
  // yield 2 -> AsyncGeneratorResolve checks iterResult.then (1) + done:true (1)
  assertEquals(2, thenGets);

  let ctorGets = 0;
  const origDesc = Object.getOwnPropertyDescriptor(
      Promise.prototype,
      'constructor',
  );
  async function* genMutateCtor() {
    yield 1;
    Object.defineProperty(Promise.prototype, 'constructor', {
      get() {
        ctorGets++;
        return Promise;
      },
      configurable: true,
    });
    yield 2;
  }
  const out2 = [];
  try {
    for await (const x of genMutateCtor()) out2.push(x);
  } finally {
    Object.defineProperty(Promise.prototype, 'constructor', origDesc);
  }
  assertEquals([1, 2], out2);
  assertEquals(2, ctorGets);
}

(async () => {
  await testFlatForAwait();
  await testNestedForAwaitAndStackTrace();
  await testNonEmptyQueueBeforeForAwait();
  await testQueueBecomesNonEmptyDuringGenerator();
  await testSyncCallerOnStack();
  await testEscapingNextPromise();
  await testReentrantSelfNext();
  await testReentrantOuterNext();
  await testBailoutPaths();
  await testThrowAndBreakFinally();
  await testClosedAndExplicitReturn();
  await testMonkeyPatchedNext();
  await testCrossRealm();
  await testGCInsideGenerator();
  await testObjectProtoDoneValue();
  await testNestedCheckpointAndCatchForAwait();
  await testProtectorInvalidations();
  allDone = true;
})();

%PerformMicrotaskCheckpoint();
assertTrue(allDone);
