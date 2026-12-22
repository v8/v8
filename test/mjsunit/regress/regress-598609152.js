// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Case 1: Pre-existing element setter on Object.prototype, shared map
// (empty elements -> non-empty elements).
(function() {
  let called = 0;
  let lastVal = undefined;
  Object.defineProperty(Object.prototype, 0, {
    set(v) {
      called++;
      lastVal = v;
    },
    configurable: true,
  });
  try {
    let s1 = {};
    s1.a = 1;
    let r1 = Object.assign({}, s1);
    assertEquals(1, r1.a);
    assertEquals(0, called);

    let s2 = {};
    s2.a = 1;
    Object.defineProperty(
        s2, 0, {value: 42, writable: true, enumerable: true, configurable: true});
    let r2 = Object.assign({}, s2);
    assertEquals(1, called);
    assertEquals(42, lastVal);
    assertFalse(Object.hasOwn(r2, 0));
    assertEquals(1, r2.a);

    let r1_again = Object.assign({}, s1);
    assertEquals(1, r1_again.a);
    assertEquals(1, called);
  } finally {
    delete Object.prototype[0];
  }
})();

// Case 2: Pre-existing read-only element on Object.prototype, shared map
// (empty elements -> non-empty elements).
(function() {
  Object.defineProperty(Object.prototype, 1, {
    value: 99,
    writable: false,
    configurable: true,
  });
  try {
    let s1 = {};
    s1.b = 1;
    let r1 = Object.assign({}, s1);
    assertEquals(1, r1.b);

    let s2 = {};
    s2.b = 1;
    Object.defineProperty(
        s2, 1, {value: 42, writable: true, enumerable: true, configurable: true});
    assertThrows(() => Object.assign({}, s2), TypeError);
  } finally {
    delete Object.prototype[1];
  }
})();

// Case 3: Pre-existing getter-only element on Object.prototype, shared map
// (empty elements -> non-empty elements).
(function() {
  Object.defineProperty(Object.prototype, 2, {
    get() { return 7; },
    configurable: true,
  });
  try {
    let s1 = {};
    s1.c = 1;
    let r1 = Object.assign({}, s1);
    assertEquals(1, r1.c);

    let s2 = {};
    s2.c = 1;
    Object.defineProperty(
        s2, 2, {value: 42, writable: true, enumerable: true, configurable: true});
    assertThrows(() => Object.assign({}, s2), TypeError);
  } finally {
    delete Object.prototype[2];
  }
})();

// Case 4: Setter added after caching when Object.prototype already has
// requires_slow_elements set on its element dictionary.
(function() {
  Object.defineProperty(Object.prototype, 999, {
    value: 1,
    writable: false,
    configurable: true,
  });
  try {
    let s = {};
    s.d = 1;
    s[3] = 10;
    let r1 = Object.assign({}, s);
    assertEquals(10, r1[3]);
    assertEquals(1, r1.d);

    let called = 0;
    let lastVal = undefined;
    Object.defineProperty(Object.prototype, 3, {
      set(v) {
        called++;
        lastVal = v;
      },
      configurable: true,
    });
    let r2 = Object.assign({}, s);
    assertEquals(1, called);
    assertEquals(10, lastVal);
    assertFalse(Object.hasOwn(r2, 3));
    assertEquals(1, r2.d);
  } finally {
    delete Object.prototype[3];
    delete Object.prototype[999];
  }
})();

// Case 5: Read-only element added after caching when Object.prototype already
// has requires_slow_elements set on its element dictionary.
(function() {
  Object.defineProperty(Object.prototype, 998, {
    value: 1,
    writable: false,
    configurable: true,
  });
  try {
    let s = {};
    s.e = 1;
    s[4] = 10;
    let r1 = Object.assign({}, s);
    assertEquals(10, r1[4]);
    assertEquals(1, r1.e);

    Object.defineProperty(Object.prototype, 4, {
      value: 99,
      writable: false,
      configurable: true,
    });
    assertThrows(() => Object.assign({}, s), TypeError);
  } finally {
    delete Object.prototype[4];
    delete Object.prototype[998];
  }
})();

// Case 6: Empty object literal map {}, different element indices.
(function() {
  let called = 0;
  let lastVal = undefined;
  Object.defineProperty(Object.prototype, 5, {
    set(v) {
      called++;
      lastVal = v;
    },
    configurable: true,
  });
  try {
    let s1 = {};
    s1[6] = 10;
    let r1 = Object.assign({}, s1);
    assertEquals(10, r1[6]);
    assertEquals(0, called);

    let s2 = {};
    Object.defineProperty(
        s2, 5, {value: 20, writable: true, enumerable: true, configurable: true});
    let r2 = Object.assign({}, s2);
    assertEquals(1, called);
    assertEquals(20, lastVal);
    assertFalse(Object.hasOwn(r2, 5));
  } finally {
    delete Object.prototype[5];
  }
})();

// Case 7: Frozen source object (HOLEY_FROZEN_ELEMENTS) with elements and
// Object.prototype element setter.
(function() {
  let called = 0;
  let lastVal = undefined;
  Object.defineProperty(Object.prototype, 7, {
    set(v) {
      called++;
      lastVal = v;
    },
    configurable: true,
  });
  try {
    let s1 = {};
    s1.f = 1;
    Object.freeze(s1);
    let r1 = Object.assign({}, s1);
    assertEquals(1, r1.f);
    assertEquals(0, called);

    let s2 = {};
    s2.f = 1;
    Object.defineProperty(
        s2, 7, {value: 30, writable: true, enumerable: true, configurable: true});
    Object.freeze(s2);
    let r2 = Object.assign({}, s2);
    assertEquals(1, called);
    assertEquals(30, lastVal);
    assertFalse(Object.hasOwn(r2, 7));
    assertEquals(1, r2.f);
  } finally {
    delete Object.prototype[7];
  }
})();

// Case 8: Holey source object sanity check (hole at index 8 must not invoke
// Object.prototype[8] setter).
(function() {
  let called = 0;
  Object.defineProperty(Object.prototype, 8, {
    set(v) {
      called++;
    },
    configurable: true,
  });
  try {
    let s = {};
    s.g = 1;
    s[9] = 55;
    let r = Object.assign({}, s);
    assertEquals(0, called);
    assertFalse(Object.hasOwn(r, 8));
    assertEquals(55, r[9]);
    assertEquals(1, r.g);
  } finally {
    delete Object.prototype[8];
  }
})();

// Case 9: Fresh realm with non-empty frozen Object.prototype
// (HOLEY_FROZEN_ELEMENTS), shared map across empty -> non-empty elements.
(function() {
  const r = Realm.create();
  const fn = Realm.eval(r, `
    Object.prototype[0] = 1;
    Object.freeze(Object.prototype);
    const s1 = {};
    s1.a = 1;
    const r1 = Object.assign({}, s1);
    const s2 = {};
    s2.a = 1;
    Object.defineProperty(
        s2, 0, {value: 42, writable: true, enumerable: true, configurable: true});
    () => [r1.a, (() => {
      try {
        Object.assign({}, s2);
        return false;
      } catch (e) {
        return e instanceof TypeError;
      }
    })()];
  `);
  const [a, threw] = fn();
  assertEquals(1, a);
  assertTrue(threw);
})();

// Case 10: Fresh realm with fast writable Object.prototype[0], cached and hit,
// then frozen.
(function() {
  const r = Realm.create();
  const fn = Realm.eval(r, `
    Object.prototype[0] = 1;
    const s = {};
    s.a = 1;
    s[0] = 42;
    const r1 = Object.assign({}, s);
    const r2 = Object.assign({}, s);
    Object.freeze(Object.prototype);
    () => [r1[0], Object.hasOwn(r1, 0), r2[0], Object.hasOwn(r2, 0), (() => {
      try {
        Object.assign({}, s);
        return false;
      } catch (e) {
        return e instanceof TypeError;
      }
    })()];
  `);
  const [val1, hasOwn0_1, val2, hasOwn0_2, threw] = fn();
  assertEquals(42, val1);
  assertTrue(hasOwn0_1);
  assertEquals(42, val2);
  assertTrue(hasOwn0_2);
  assertTrue(threw);
})();

// Case 11: Fresh realm with sparse writable Object.prototype[100000]
// (requires_slow_elements == false), cached and hit, then setter defined
// on 0.
(function() {
  const r = Realm.create();
  const res = Realm.eval(r, `
    Object.prototype[100000] = 1;
    const s = {};
    s.a = 1;
    s[0] = 42;
    const r1 = Object.assign({}, s);
    const r2 = Object.assign({}, s);
    let called = 0;
    let lastVal = undefined;
    Object.defineProperty(Object.prototype, 0, {
      set(v) {
        called++;
        lastVal = v;
      },
      configurable: true,
    });
    const r3 = Object.assign({}, s);
    [r1[0], r2[0], called, lastVal, Object.hasOwn(r3, 0), r3.a];
  `);
  assertEquals(42, res[0]);
  assertEquals(42, res[1]);
  assertEquals(1, res[2]);
  assertEquals(42, res[3]);
  assertFalse(res[4]);
  assertEquals(1, res[5]);
})();
