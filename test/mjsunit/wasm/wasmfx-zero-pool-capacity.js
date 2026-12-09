// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-growable-stacks --wasm-wasmfx
// Flags: --wasm-stack-pool-capacity-mb=0 --stack-size=400

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestGrowShrinkAndJspiReturnZeroPool() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  // 10 return values ensure stack return slots are exercised across
  // WasmReturnFromSegment on all architectures.
  const kRetTypes = [
    kWasmI32, kWasmI32, kWasmI32, kWasmI32, kWasmI32,
    kWasmI64, kWasmF32, kWasmF64, kWasmF64, kWasmExternRef,
  ];
  const sig_deep = builder.addType(makeSig([kWasmI32, kWasmExternRef], kRetTypes));
  const sig_ret_only = builder.addType(makeSig([], kRetTypes));
  const sig_import = builder.addType(makeSig([kWasmI32], [kWasmI32]));
  const async_import = builder.addImport('m', 'async_import', sig_import);

  // Allocate ~200 active i64 locals (~1.6 KB per frame) so depth 20 exceeds
  // the initial segment and forces growth into a grown segment.
  const kNumLocals = 200;
  const local_sum = 2 + kNumLocals;
  const deep = builder.addFunction('deep', sig_deep);
  deep.addLocals(kWasmI64, kNumLocals + 1);
  const body = [];
  for (let i = 0; i < kNumLocals; ++i) {
    body.push(
      kExprLocalGet, 0,
      kExprI64UConvertI32,
      ...wasmI64Const(i),
      kExprI64Add,
      kExprLocalSet, ...wasmUnsignedLeb(2 + i),
    );
  }
  body.push(
    kExprLocalGet, 0,
    kExprI32Eqz,
    kExprIf, sig_ret_only,
      // Base case: suspend on the grown segment via JSPI.
      kExprI32Const, 7,
      kExprCallFunction, async_import,
      ...wasmI32Const(11),
      ...wasmI32Const(22),
      ...wasmI32Const(33),
      ...wasmI32Const(44),
      ...wasmI64Const(55n),
      ...wasmF32Const(6.5),
      ...wasmF64Const(7.25),
      ...wasmF64Const(8.75),
      kExprLocalGet, 1,
    kExprElse,
      kExprLocalGet, 0,
      kExprI32Const, 1,
      kExprI32Sub,
      kExprLocalGet, 1,
      kExprCallFunction, deep.index,
    kExprEnd,
  );
  // Keep locals live across the recursive call so the frame stays large.
  body.push(kExprI64Const, 0, kExprLocalSet, ...wasmUnsignedLeb(local_sum));
  for (let i = 0; i < kNumLocals; ++i) {
    body.push(
      kExprLocalGet, ...wasmUnsignedLeb(local_sum),
      kExprLocalGet, ...wasmUnsignedLeb(2 + i),
      kExprI64Add,
      kExprLocalSet, ...wasmUnsignedLeb(local_sum),
    );
  }
  // Assert local_sum is non-zero via a branch to prevent DCE.
  body.push(
    kExprLocalGet, ...wasmUnsignedLeb(local_sum),
    kExprI64Eqz,
    kExprIf, kWasmVoid,
      kExprUnreachable,
    kExprEnd,
  );
  deep.addBody(body);

  // Grow, shrink/unmap, regrow, shrink/unmap, then return and unmap the
  // initial segment on JSPI retirement.
  builder.addFunction('run', sig_deep)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallFunction, deep.index,
      ...new Array(kRetTypes.length).fill(kExprDrop),
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallFunction, deep.index,
    ])
    .exportFunc();

  const suspending = new WebAssembly.Suspending(async (x) => x + 3);
  const instance = builder.instantiate({m: {async_import: suspending}});
  const promising_run = WebAssembly.promising(instance.exports.run);
  const tag_obj = {marker: 'jspi-zero-pool'};

  assertPromiseResult(promising_run(20, tag_obj).then((res) => {
    assertEquals([10, 11, 22, 33, 44, 55n, 6.5, 7.25, 8.75, tag_obj], res);
  }));
})();

(function TestWasmFXResumeMultiValueZeroPool() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  const kRetTypes = [
    kWasmI32, kWasmI64, kWasmF32, kWasmF64, kWasmExternRef, kWasmI32, kWasmI64,
  ];
  const sig_ret = builder.addType(makeSig([kWasmExternRef], kRetTypes));
  const cont_ret = builder.addCont(sig_ret);
  const sig_v_v = builder.addType(kSig_v_v);
  const cont_v_v = builder.addCont(sig_v_v);
  const suspend_tag = builder.addTag(kSig_i_i);

  const worker = builder.addFunction('worker', sig_ret)
    .addBody([
      ...wasmI32Const(100),
      kExprSuspend, suspend_tag,
      ...wasmI64Const(200n),
      ...wasmF32Const(3.5),
      ...wasmF64Const(4.25),
      kExprLocalGet, 0,
      ...wasmI32Const(500),
      ...wasmI64Const(600n),
    ])
    .exportFunc();

  const void_worker = builder.addFunction('void_worker', sig_v_v)
    .addBody([])
    .exportFunc();

  const sig_cont_after = builder.addType(makeSig([kWasmI32], kRetTypes));
  const cont_after = builder.addCont(sig_cont_after);
  const sig_suspend_block_typed =
      builder.addType(makeSig([], [kWasmI32, wasmRefType(cont_after)]));

  builder.addFunction('run_resume', sig_ret)
    .addBody([
      kExprBlock, sig_suspend_block_typed,
        kExprLocalGet, 0,
        kExprRefFunc, worker.index,
        kExprContNew, cont_ret,
        kExprResume, cont_ret, 1,
          kOnSuspend, suspend_tag, 0,
        kExprUnreachable,
      kExprEnd,
      // Stack has [suspended_i32, cont_after]. Add 1 and resume to completion;
      // WasmFXReturn immediately unmaps the child segment before we unpack.
      kExprLocalSet, 1,
      kExprI32Const, 1,
      kExprI32Add,
      kExprLocalGet, 1,
      kExprResume, cont_after, 0,
    ])
    .addLocals(wasmRefNullType(cont_after), 1)
    .exportFunc();

  // Exercise void continuation (return_size == 0) with immediate unmap.
  builder.addFunction('run_void', sig_v_v)
    .addBody([
      kExprRefFunc, void_worker.index,
      kExprContNew, cont_v_v,
      kExprResume, cont_v_v, 0,
    ])
    .exportFunc();

  const instance = builder.instantiate();
  const obj = {marker: 'resume-zero-pool'};
  assertEquals(
      [101, 200n, 3.5, 4.25, obj, 500, 600n],
      instance.exports.run_resume(obj));
  instance.exports.run_void();
})();

(function TestWasmFXSwitchMultiValueZeroPool() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  const kRetTypes = [kWasmI32, kWasmI64, kWasmF64, kWasmExternRef];
  const sig_first = builder.addType(makeSig([kWasmExternRef], kRetTypes));
  const cont_first = builder.addCont(sig_first);
  const sig_resume_first = builder.addType(makeSig([], kRetTypes));
  const cont_resume_first = builder.addCont(sig_resume_first);
  const sig_target = builder.addType(makeSig(
      [kWasmI32, kWasmExternRef, wasmRefNullType(cont_resume_first)],
      kRetTypes));
  const cont_target = builder.addCont(sig_target);
  const switch_tag = builder.addTag(makeSig([], kRetTypes));

  const target = builder.addFunction('target', sig_target)
    .addBody([
      // Return multi-values directly to the enclosing resume prompt;
      // WasmFXReturn immediately unmaps target's segment before caller unpacks.
      kExprLocalGet, 0,
      ...wasmI32Const(5),
      kExprI32Add,
      ...wasmI64Const(999n),
      ...wasmF64Const(12.5),
      kExprLocalGet, 1,
    ])
    .exportFunc();

  const first = builder.addFunction('first', sig_first)
    .addBody([
      ...wasmI32Const(37),
      kExprLocalGet, 0,
      kExprRefFunc, target.index,
      kExprContNew, cont_target,
      kExprSwitch, cont_target, switch_tag,
      kExprUnreachable,
    ])
    .exportFunc();

  builder.addFunction('run_switch', sig_first)
    .addBody([
      kExprLocalGet, 0,
      kExprRefFunc, first.index,
      kExprContNew, cont_first,
      kExprResume, cont_first, 1,
        kOnSwitch, switch_tag,
    ])
    .exportFunc();

  const instance = builder.instantiate();
  const obj = {marker: 'switch-zero-pool'};
  assertEquals([42, 999n, 12.5, obj], instance.exports.run_switch(obj));
})();

(function TestWasmFXResumeThrowMultiValueZeroPool() {
  print(arguments.callee.name);
  const builder = new WasmModuleBuilder();
  const kRetTypes = [kWasmI32, kWasmI64, kWasmF64, kWasmExternRef];
  const sig_ret = builder.addType(makeSig([kWasmExternRef], kRetTypes));
  const cont_ret = builder.addCont(sig_ret);
  const sig_after = builder.addType(makeSig([], kRetTypes));
  const cont_after = builder.addCont(sig_after);
  const suspend_tag = builder.addTag(kSig_v_v);
  const exn_tag = builder.addTag(kSig_v_i);

  const worker = builder.addFunction('worker', sig_ret)
    .addBody([
      kExprBlock, kWasmI32,
        kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, exn_tag, 0,
          kExprSuspend, suspend_tag,
        kExprEnd,
        kExprUnreachable,
      kExprEnd,
      // Caught exception payload (i32) is on stack; return multi-values so
      // WasmFXReturn unmaps worker's segment before resume_throw unpacks them.
      ...wasmI64Const(777n),
      ...wasmF64Const(8.5),
      kExprLocalGet, 0,
    ])
    .exportFunc();

  builder.addFunction('run_resume_throw', sig_ret)
    .addLocals(wasmRefNullType(cont_after), 1)
    .addBody([
      kExprBlock, kWasmRef, cont_after,
        kExprLocalGet, 0,
        kExprRefFunc, worker.index,
        kExprContNew, cont_ret,
        kExprResume, cont_ret, 1,
          kOnSuspend, suspend_tag, 0,
        kExprUnreachable,
      kExprEnd,
      kExprLocalSet, 1,
      ...wasmI32Const(88),
      kExprLocalGet, 1,
      kExprResumeThrow, cont_after, exn_tag, 0,
    ])
    .exportFunc();

  // Also test resume_throw on an unstarted stack (immediate retirement/unmap).
  builder.addFunction('run_resume_throw_unstarted', kSig_i_v)
    .addBody([
      kExprBlock, kWasmI32,
        kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, exn_tag, 0,
          ...wasmI32Const(99),
          kExprRefFunc, worker.index,
          kExprContNew, cont_ret,
          kExprResumeThrow, cont_ret, exn_tag, 0,
          ...new Array(kRetTypes.length).fill(kExprDrop),
        kExprEnd,
        kExprUnreachable,
      kExprEnd,
    ])
    .exportFunc();

  const instance = builder.instantiate();
  const obj = {marker: 'resume-throw-zero-pool'};
  assertEquals([88, 777n, 8.5, obj], instance.exports.run_resume_throw(obj));
  assertEquals(99, instance.exports.run_resume_throw_unstarted());
})();
