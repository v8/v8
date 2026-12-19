// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --async-stack-traces

// Check that Promise combinator frames (e.g. Promise.all) do not initiate
// strict-frame poisoning, while still getting poisoned when a strict frame
// appears above them.

function captureFrames(err) {
  const prev = Error.prepareStackTrace;
  Error.prepareStackTrace = (e, frames) => frames;
  try {
    return err.stack;
  } finally {
    Error.prepareStackTrace = prev;
  }
}

async function sloppyLeaf(x) {
  x = await x;
  return captureFrames(new Error());
}

async function strictLeaf(x) {
  'use strict';
  x = await x;
  return captureFrames(new Error());
}

async function sloppyCaller(leaf) {
  return (await Promise.all([leaf(1)]))[0];
}

async function strictCaller(leaf) {
  'use strict';
  return (await Promise.all([leaf(1)]))[0];
}

async function runCases() {
  // 1. Sloppy leaf -> Promise.all -> sloppy caller: Promise.all does not
  // poison itself or frames below it.
  {
    const frames = await sloppyCaller(sloppyLeaf);
    assertSame(sloppyLeaf, frames[0].getFunction());
    assertSame(Promise.all, frames[1].getFunction());
    assertSame(Promise, frames[1].getThis());
    assertTrue(frames[1].isPromiseAll());
    assertSame(sloppyCaller, frames[2].getFunction());
  }

  // 2. Sloppy leaf -> Promise.all -> strict caller: Promise.all stays
  // unpoisoned; the strict caller below it is poisoned.
  {
    const frames = await strictCaller(sloppyLeaf);
    assertSame(sloppyLeaf, frames[0].getFunction());
    assertSame(Promise.all, frames[1].getFunction());
    assertSame(Promise, frames[1].getThis());
    assertTrue(frames[1].isPromiseAll());
    assertEquals(undefined, frames[2].getFunction());
    assertEquals(undefined, frames[2].getThis());
  }

  // 3. Strict leaf -> Promise.all -> sloppy caller: strict leaf poisons
  // Promise.all and the sloppy caller below it.
  {
    const frames = await sloppyCaller(strictLeaf);
    assertEquals(undefined, frames[0].getFunction());
    assertEquals(undefined, frames[0].getThis());
    assertEquals(undefined, frames[1].getFunction());
    assertEquals(undefined, frames[1].getThis());
    assertTrue(frames[1].isPromiseAll());
    assertEquals(undefined, frames[2].getFunction());
    assertEquals(undefined, frames[2].getThis());
  }
}

assertPromiseResult((async () => {
  await runCases();

  // Also verify with debugger instrumentation enabled, which puts hidden
  // internal AsyncFunctionAwaitResolveClosure frames on the stack and must not
  // poison Promise.all or sloppy callers below them.
  d8.debugger.enable();
  try {
    await runCases();
  } finally {
    d8.debugger.disable();
  }
})());
