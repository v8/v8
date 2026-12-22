// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-enforce-bounds-checks

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestEndOffsetZero() {
  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 2);
  builder.addFunction('load8', kSig_i_i)
      .addBody([kExprLocalGet, 0, kExprI32LoadMem8U, 0, 0])
      .exportFunc();
  const instance = builder.instantiate();
  assertEquals(0, instance.exports.load8(0));
  assertEquals(0, instance.exports.load8(kPageSize - 1));
  assertTraps(kTrapMemOutOfBounds, () => instance.exports.load8(kPageSize));
})();

(function TestEndOffsetEqualsMinMemorySize() {
  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 2);
  // end_offset == kPageSize == min_memory_size (mem_size - end_offset == 0).
  builder.addFunction('load32_exact', kSig_i_i)
      .addBody([kExprLocalGet, 0, kExprI32LoadMem, 0,
                ...wasmUnsignedLeb(kPageSize - 3)])
      .exportFunc();
  builder.addFunction('load8_exact', kSig_i_i)
      .addBody([kExprLocalGet, 0, kExprI32LoadMem8U, 0,
                ...wasmUnsignedLeb(kPageSize)])
      .exportFunc();
  builder.addFunction('grow', kSig_i_i)
      .addBody([kExprLocalGet, 0, kExprMemoryGrow, 0])
      .exportFunc();

  const instance = builder.instantiate();
  assertTraps(kTrapMemOutOfBounds, () => instance.exports.load32_exact(0));
  assertTraps(kTrapMemOutOfBounds, () => instance.exports.load8_exact(0));

  assertEquals(1, instance.exports.grow(1));
  assertEquals(0, instance.exports.load32_exact(0));
  assertEquals(0, instance.exports.load32_exact(kPageSize - 1));
  assertTraps(kTrapMemOutOfBounds,
              () => instance.exports.load32_exact(kPageSize));

  assertEquals(0, instance.exports.load8_exact(0));
  assertEquals(0, instance.exports.load8_exact(kPageSize - 1));
  assertTraps(kTrapMemOutOfBounds,
              () => instance.exports.load8_exact(kPageSize));
})();

(function TestImmediateEncodingBoundaries() {
  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 2);
  // Non-shifter 9..16-bit offset on ARM32 (end_offset = 0x103), > 12-bit on
  // ARM64 (end_offset = 4099), and large offset near min_memory_size.
  const offsets = [256, 4096, kPageSize - 4];
  for (const offset of offsets) {
    builder.addFunction(`load_${offset}`, kSig_i_i)
        .addBody([kExprLocalGet, 0, kExprI32LoadMem, 0,
                  ...wasmUnsignedLeb(offset)])
        .exportFunc();
  }
  // Dynamic check_end_offset path (end_offset > min_memory_size).
  builder.addFunction('load_above_min', kSig_i_i)
      .addBody([kExprLocalGet, 0, kExprI32LoadMem, 0,
                ...wasmUnsignedLeb(kPageSize + 4)])
      .exportFunc();
  builder.addFunction('grow', kSig_i_i)
      .addBody([kExprLocalGet, 0, kExprMemoryGrow, 0])
      .exportFunc();

  const instance = builder.instantiate();
  for (const offset of offsets) {
    const fn = instance.exports[`load_${offset}`];
    const max_valid = kPageSize - offset - 4;
    assertEquals(0, fn(0));
    assertEquals(0, fn(max_valid));
    assertTraps(kTrapMemOutOfBounds, () => fn(max_valid + 1));
  }

  assertTraps(kTrapMemOutOfBounds, () => instance.exports.load_above_min(0));
  assertEquals(1, instance.exports.grow(1));
  assertEquals(0, instance.exports.load_above_min(0));
  assertEquals(0, instance.exports.load_above_min(kPageSize - 8));
  assertTraps(kTrapMemOutOfBounds,
              () => instance.exports.load_above_min(kPageSize - 7));
})();
