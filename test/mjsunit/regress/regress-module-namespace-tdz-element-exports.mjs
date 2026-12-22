// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import * as self from "./regress-module-namespace-tdz-element-exports.mjs";

const child = Object.create(self);
const childWithOwn0 = Object.create(self);
Object.defineProperty(
    childWithOwn0, 0, {value: "own", enumerable: true, configurable: true});

// Phase A: Both named ("y") and array-index ("0") exports are in TDZ.

// [[HasProperty]] and [[OwnPropertyKeys]] do not read bindings or throw.
assertTrue("0" in self);
assertTrue(0 in self);
assertTrue("y" in self);
assertFalse("1" in self);
assertFalse(1 in self);
assertTrue(Reflect.has(self, "0"));
assertTrue(Reflect.has(self, 0));
assertTrue(Reflect.has(self, "y"));
assertFalse(Reflect.has(self, "1"));
assertFalse(Reflect.has(self, 1));
assertArrayEquals(
    ["0", "4294967295", "initialized", "y"], Object.getOwnPropertyNames(self));
assertArrayEquals(
    ["0", "4294967295", "initialized", "y", Symbol.toStringTag],
    Reflect.ownKeys(self));

// Non-exported names/indices, symbols, and initialized exports do not throw.
assertFalse(Object.prototype.hasOwnProperty.call(self, "missing"));
assertFalse(Object.hasOwn(self, "missing"));
assertFalse(Object.prototype.hasOwnProperty.call(self, "1"));
assertFalse(Object.hasOwn(self, 1));
assertTrue(Object.prototype.hasOwnProperty.call(self, Symbol.toStringTag));
assertTrue(Object.hasOwn(self, Symbol.toStringTag));
assertTrue(Object.prototype.hasOwnProperty.call(self, "initialized"));
assertTrue(Object.hasOwn(self, "initialized"));

// hasOwnProperty / Object.hasOwn call [[GetOwnProperty]], which must throw
// ReferenceError for both named and array-index uninitialized exports.
assertThrows(
    () => Object.prototype.hasOwnProperty.call(self, "y"), ReferenceError,
    "Cannot access 'y' before initialization");
assertThrows(
    () => Object.hasOwn(self, "y"), ReferenceError,
    "Cannot access 'y' before initialization");
assertThrows(
    () => Object.prototype.hasOwnProperty.call(self, "0"), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.prototype.hasOwnProperty.call(self, 0), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.hasOwn(self, "0"), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.hasOwn(self, 0), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.hasOwn(self, 4294967295), ReferenceError,
    "Cannot access '4294967295' before initialization");
assertThrows(
    () => Object.prototype.hasOwnProperty.call(self, 4294967295),
    ReferenceError, "Cannot access '4294967295' before initialization");

// Consistent TDZ error message across all [[GetOwnProperty]]-based operations.
assertThrows(
    () => Object.getOwnPropertyDescriptor(self, "y"), ReferenceError,
    "Cannot access 'y' before initialization");
assertThrows(
    () => Object.prototype.propertyIsEnumerable.call(self, "y"), ReferenceError,
    "Cannot access 'y' before initialization");
assertThrows(
    () => Object.prototype.__lookupGetter__.call(self, "y"), ReferenceError,
    "Cannot access 'y' before initialization");
assertThrows(
    () => Object.prototype.__lookupSetter__.call(self, "y"), ReferenceError,
    "Cannot access 'y' before initialization");
assertThrows(
    () => Object.getOwnPropertyDescriptor(self, "0"), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.prototype.propertyIsEnumerable.call(self, 0), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.prototype.__lookupGetter__.call(self, 0), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.prototype.__lookupSetter__.call(self, 0), ReferenceError,
    "Cannot access '0' before initialization");

export function initialized() {}
export let y = 42;

// Phase B: Non-index named exports (`initialized`, `y`) are initialized; both
// array-index "0" and named-storage "4294967295" are still in TDZ, and "0" is
// checked first.
assertThrows(
    () => Object.keys(self), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.values(self), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(
    () => Object.entries(self), ReferenceError,
    "Cannot access '0' before initialization");
assertThrows(() => {
  for (const k in self) {}
}, ReferenceError, "Cannot access '0' before initialization");
assertThrows(() => {
  for (const k in child) {}
}, ReferenceError, "Cannot access '0' before initialization");
assertThrows(() => {
  for (const k in childWithOwn0) {}
}, ReferenceError, "Cannot access '0' before initialization");

let z = 99;
export { z as "0" };

// Phase B2: Index "0" is initialized, ONLY "4294967295" (element iterator with
// named storage) is still in TDZ.
assertThrows(
    () => Object.keys(self), ReferenceError,
    "Cannot access '4294967295' before initialization");

let w = 123;
export { w as "4294967295" };

// Phase C: All exports are initialized.
assertTrue(Object.prototype.hasOwnProperty.call(self, "0"));
assertTrue(Object.prototype.hasOwnProperty.call(self, 0));
assertTrue(Object.hasOwn(self, "0"));
assertTrue(Object.hasOwn(self, 0));
assertTrue(Object.prototype.hasOwnProperty.call(self, 4294967295));
assertTrue(Object.hasOwn(self, 4294967295));
assertTrue(Object.hasOwn(self, "y"));

assertArrayEquals(["0", "4294967295", "initialized", "y"], Object.keys(self));
assertArrayEquals([99, 123, initialized, 42], Object.values(self));
assertArrayEquals(
    [["0", 99], ["4294967295", 123], ["initialized", initialized], ["y", 42]],
    Object.entries(self));

const keysSelf = [];
for (const k in self) keysSelf.push(k);
assertArrayEquals(["0", "4294967295", "initialized", "y"], keysSelf);

const keysChild = [];
for (const k in child) keysChild.push(k);
assertArrayEquals(["0", "4294967295", "initialized", "y"], keysChild);

// Ensure element "0" on childWithOwn0 deduplicates cleanly against "0" on self.
const keysChildWithOwn0 = [];
for (const k in childWithOwn0) keysChildWithOwn0.push(k);
assertArrayEquals(["0", "4294967295", "initialized", "y"], keysChildWithOwn0);
