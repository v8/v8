// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Keep NoElementsProtector intact across this test file so both the
// intact-protector fast path and the IterateOwnDescriptors()/PropertyKey loop
// in CanCloneObjectForObjectAssign are exercised.
assertTrue(%NoElementsProtector());

// Case 1: Integer-index named descriptor "4294967295" (2^32 - 1, not an array
// index) reaches the IterateOwnDescriptors()/PropertyKey loop in
// CanCloneObjectForObjectAssign.
(function() {
  const s = {};
  Object.defineProperty(s, '4294967295', {
    value: 1,
    writable: true,
    enumerable: true,
    configurable: true,
  });
  // Warm up and hit the sidestep fast path while absent on Object.prototype.
  const r1 = Object.assign({}, s);
  const r2 = Object.assign({}, s);
  assertEquals(1, r1['4294967295']);
  assertEquals(1, r2['4294967295']);
  assertTrue(%NoElementsProtector());

  // Now install a read-only "4294967295" on Object.prototype and verify
  // Object.assign throws TypeError via LookupIterator.
  Object.defineProperty(Object.prototype, '4294967295', {
    value: 99,
    writable: false,
    configurable: true,
  });
  try {
    assertTrue(%NoElementsProtector());
    assertThrows(() => Object.assign({}, s), TypeError);
    assertThrows(() => Object.assign({}, s), TypeError);
  } finally {
    delete Object.prototype['4294967295'];
  }
  assertTrue(%NoElementsProtector());
})();

// Case 2: Empty frozen Object.prototype keeps NoElementsProtector intact,
// allowing Object.assign to cache the sidestep transition and hit
// FastCloneJSObject on a second call.
(function() {
  Object.freeze(Object.prototype);
  assertTrue(%NoElementsProtector());
  const s = {};
  s.a = 1;
  s[0] = 42;
  const r1 = Object.assign({}, s);
  const r2 = Object.assign({}, s);
  assertEquals(1, r1.a);
  assertEquals(42, r1[0]);
  assertTrue(Object.hasOwn(r1, 0));
  assertEquals(1, r2.a);
  assertEquals(42, r2[0]);
  assertTrue(Object.hasOwn(r2, 0));
  assertTrue(%NoElementsProtector());
})();
