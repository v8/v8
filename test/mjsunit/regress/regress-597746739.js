// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const inner = {
  [Symbol.asyncIterator]() { return this; },
  next() { return {}; },
  throw() { return {}; },
};
async function* g() { yield* inner; }
const gen = g();
gen.next();
%PerformMicrotaskCheckpoint();

const broken = Promise.resolve();
Object.defineProperty(broken, 'constructor', {
  get() { throw new Error(); }
});

const iterable = {
  [Symbol.iterator]() { return this; },
  next() { return {}; },
  return() {
    gen.return(broken);
    return {};
  },
};
// gen.return() doesn't throw. It hands the getter's error to the generator.
// IteratorClose rethrows the mapfn's error either way.
assertThrows(() => Array.from(iterable, () => { throw new TypeError(); }),
             TypeError);
