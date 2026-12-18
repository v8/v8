// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --disallow-wasm-codegen --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addFunction('f', kSig_v_v).addBody([]);
const wire_bytes = builder.toBuffer();

// Validation still works, while all compilation entry points fail with
// CompileError.
const kDisallowedRe = /Wasm code generation disallowed/;
assertTrue(WebAssembly.validate(wire_bytes));
assertThrows(
    () => new WebAssembly.Module(), WebAssembly.CompileError, kDisallowedRe);
assertThrows(
    () => new WebAssembly.Module(wire_bytes), WebAssembly.CompileError,
    kDisallowedRe);
assertThrowsAsync(
    WebAssembly.compile(), WebAssembly.CompileError, kDisallowedRe);
assertThrowsAsync(
    WebAssembly.compile(wire_bytes), WebAssembly.CompileError, kDisallowedRe);
assertThrowsAsync(
    WebAssembly.instantiate(wire_bytes), WebAssembly.CompileError,
    kDisallowedRe);

// Cross-realm access (including across same-origin navigation) also disallows
// Wasm code generation.
const realm = Realm.createAllowCrossRealmAccess();
const foreignGlobal = Realm.global(realm);
assertThrows(
    () => new foreignGlobal.WebAssembly.Module(),
    foreignGlobal.WebAssembly.CompileError, kDisallowedRe);
assertThrows(
    () => new foreignGlobal.WebAssembly.Module(wire_bytes),
    foreignGlobal.WebAssembly.CompileError, kDisallowedRe);

const getGlobalWasm = foreignGlobal.Function('return globalThis.WebAssembly');
Realm.navigateSameOrigin(realm);
const navigatedWasm = getGlobalWasm();
assertThrows(
    () => new navigatedWasm.Module(), navigatedWasm.CompileError,
    kDisallowedRe);
assertThrows(
    () => new navigatedWasm.Module(wire_bytes), navigatedWasm.CompileError,
    kDisallowedRe);

// Fuzzing runtime helpers that compile Wasm modules also respect
// --disallow-wasm-codegen.
assertEquals('object', typeof %WasmStruct());
assertEquals('object', typeof %WasmArray());
