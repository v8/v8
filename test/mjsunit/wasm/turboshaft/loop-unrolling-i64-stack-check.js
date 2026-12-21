// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --no-liftoff

// On 32-bit platforms, Wasm runs LoopUnrollingPhase before Int64LoweringPhase.
// StaticCanonicalForLoopMatcher::CountIterationsImpl must not truncate 64-bit
// iteration counts >= 2^32 to size_t and elide the loop stack check.
// --no-liftoff is needed because Liftoff with dynamic tiering omits
// per-iteration loop stack checks and only checks interrupts when
// wasm_tiering_budget runs out.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function buildSpinModule(init, cmpOp, limit, step, loopOnTrue) {
  const builder = new WasmModuleBuilder();
  builder.addImportedMemory('env', 'mem', 1, 1, true);
  // local 0: i64 loop counter, local 1: i32 state / post-terminate count.
  const exitDepth = loopOnTrue ? 2 : 1;
  const loopDepth = loopOnTrue ? 1 : 0;
  const loopBody = [
    // On the first iteration, tell the main thread that we are in the loop.
    // Avoid memory.atomic.notify because it calls into runtime, which could
    // check interrupts and hide a missing loop stack check.
    kExprLocalGet, 1,
    kExprI32Eqz,
    kExprIf, kWasmVoid,
      kExprI32Const, 0,
      kExprI32Const, 1,
      kAtomicPrefix, kExprI32AtomicStore, 2, 0,
      kExprI32Const, 1,
      kExprLocalSet, 1,
    kExprEnd,
    // Once the main thread calls terminate() and sets mem[1] = 1, a loop whose
    // stack check is intact exits via termination; if it was elided, we hit
    // the cap below, record mem[2] = 1, and exit instead of hanging.
    kExprI32Const, 4,
    kAtomicPrefix, kExprI32AtomicLoad, 2, 0,
    kExprIf, kWasmVoid,
      kExprLocalGet, 1,
      kExprI32Const, 1,
      kExprI32Add,
      kExprLocalTee, 1,
      ...wasmI32Const(1000),
      kExprI32GeS,
      kExprIf, kWasmVoid,
        kExprI32Const, 8,
        kExprI32Const, 1,
        kAtomicPrefix, kExprI32AtomicStore, 2, 0,
        kExprBr, exitDepth + 2,
      kExprEnd,
    kExprEnd,
    kExprLocalGet, 0,
    ...wasmI64Const(step),
    kExprI64Add,
    kExprLocalSet, 0,
    kExprBr, loopDepth,
  ];
  const condAndBody = loopOnTrue ? [
    kExprLocalGet, 0,
    ...wasmI64Const(limit),
    cmpOp,
    kExprIf, kWasmVoid,
      ...loopBody,
    kExprEnd,
  ] : [
    kExprLocalGet, 0,
    ...wasmI64Const(limit),
    cmpOp,
    kExprBrIf, 1,
    ...loopBody,
  ];
  builder.addFunction('spin', kSig_v_v)
      .addLocals(kWasmI64, 1)
      .addLocals(kWasmI32, 1)
      .addBody([
        ...wasmI64Const(init),
        kExprLocalSet, 0,
        kExprBlock, kWasmVoid,
          kExprLoop, kWasmVoid,
            ...condAndBody,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();
  return builder.toModule();
}

function assertLoopInterruptible(init, cmpOp, limit, step, loopOnTrue) {
  const mem = new WebAssembly.Memory({initial: 1, maximum: 1, shared: true});
  const i32 = new Int32Array(mem.buffer);
  const mod = buildSpinModule(init, cmpOp, limit, step, loopOnTrue);
  const w = new Worker(`
    onmessage = function({data: [mod, mem]}) {
      new WebAssembly.Instance(mod, {env: {mem}}).exports.spin();
    };
  `, {type: 'string'});
  w.postMessage([mod, mem]);
  while (Atomics.load(i32, 0) === 0) {}
  w.terminate();
  Atomics.store(i32, 1, 1);
  w.terminateAndWait();
  assertEquals(0, Atomics.load(i32, 2));
}

// 2^32 truncates to 0 when narrowed to a 32-bit size_t.
const kLimit = 0x100000000n;
assertLoopInterruptible(0n, kExprI64LtS, kLimit, 1n, true);
assertLoopInterruptible(0n, kExprI64LeS, kLimit, 1n, true);
assertLoopInterruptible(kLimit, kExprI64GtS, 0n, -1n, true);
assertLoopInterruptible(kLimit, kExprI64GeS, 0n, -1n, true);
assertLoopInterruptible(0n, kExprI64LtU, kLimit, 1n, true);
assertLoopInterruptible(0n, kExprI64LeU, kLimit, 1n, true);
assertLoopInterruptible(0n, kExprI64Eq, kLimit, 1n, false);
