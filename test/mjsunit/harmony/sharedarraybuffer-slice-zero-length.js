// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const emptySab = new SharedArrayBuffer(0);
for (const sliced of [
       emptySab.slice(),
       emptySab.slice(0),
       emptySab.slice(0, 0),
       emptySab.slice(-100, 100),
     ]) {
  assertTrue(sliced instanceof SharedArrayBuffer);
  assertNotSame(emptySab, sliced);
  assertEquals(0, sliced.byteLength);
}

const nonEmptySab = new SharedArrayBuffer(16);
const emptySlice = nonEmptySab.slice(0, 0);
assertTrue(emptySlice instanceof SharedArrayBuffer);
assertNotSame(nonEmptySab, emptySlice);
assertEquals(0, emptySlice.byteLength);

// Returning `this` from @@species must still throw TypeError.
for (const sab of [emptySab, nonEmptySab]) {
  sab.constructor = {
    [Symbol.species]: function() { return sab; },
  };
  assertThrows(
      () => sab.slice(), TypeError,
      'SharedArrayBuffer subclass returned this from species constructor');
}

// Returning a distinct zero-length SharedArrayBuffer from @@species succeeds.
emptySab.constructor = {
  [Symbol.species]: function() { return new SharedArrayBuffer(0); },
};
const speciesSliced = emptySab.slice();
assertNotSame(emptySab, speciesSliced);
assertEquals(0, speciesSliced.byteLength);

// Distinct SharedArrayBuffer wrappers sharing the same BackingStore must throw.
if (typeof WebAssembly !== 'undefined') {
  const mem = new WebAssembly.Memory({initial: 1, maximum: 2, shared: true});
  const b1 = mem.buffer;
  mem.grow(1);
  const b2 = mem.buffer;
  assertNotSame(b1, b2);
  const origSpecies =
      Object.getOwnPropertyDescriptor(SharedArrayBuffer, Symbol.species);
  Object.defineProperty(SharedArrayBuffer, Symbol.species, {
    configurable: true,
    get() { return function() { return b2; }; },
  });
  try {
    assertThrows(
        () => b1.slice(), TypeError,
        'SharedArrayBuffer subclass returned this from species constructor');
  } finally {
    Object.defineProperty(SharedArrayBuffer, Symbol.species, origSpecies);
  }
}
