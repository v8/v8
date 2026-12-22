// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

assertTrue(Atomics.isLockFree(1.1));
assertTrue(Atomics.isLockFree(1.9));
assertTrue(Atomics.isLockFree(2.1));
assertTrue(Atomics.isLockFree(2.9));
assertTrue(Atomics.isLockFree(4.5));
assertTrue(Atomics.isLockFree(4.9));
assertTrue(Atomics.isLockFree("2.1"));
assertTrue(Atomics.isLockFree("4.5"));
assertTrue(Atomics.isLockFree({valueOf: () => 2.1}));
assertTrue(Atomics.isLockFree({toString: () => "4.5"}));

assertEquals(Atomics.isLockFree(8), Atomics.isLockFree(8.1));
assertEquals(Atomics.isLockFree(8), Atomics.isLockFree(8.9));

assertFalse(Atomics.isLockFree(0.5));
assertFalse(Atomics.isLockFree(0.9));
assertFalse(Atomics.isLockFree(-0));
assertFalse(Atomics.isLockFree(-0.5));
assertFalse(Atomics.isLockFree(-1.5));
assertFalse(Atomics.isLockFree(-2.1));
assertFalse(Atomics.isLockFree(-4.5));
assertFalse(Atomics.isLockFree(3.9));
assertFalse(Atomics.isLockFree(7.9));
assertFalse(Atomics.isLockFree(NaN));
assertFalse(Atomics.isLockFree(Infinity));
assertFalse(Atomics.isLockFree(-Infinity));
assertFalse(Atomics.isLockFree(2 ** 32 + 1));
assertFalse(Atomics.isLockFree(2 ** 32 + 4));

assertThrows(() => Atomics.isLockFree(4n), TypeError);
assertThrows(() => Atomics.isLockFree(Symbol()), TypeError);
