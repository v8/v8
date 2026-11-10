// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev
// Flags: --mock-arraybuffer-allocator

// Using --mock-arraybuffer-allocator makes the big array buffer allocations
// always succeed. This test doesn't access the memory, so it's fine.

function lengthMinusOne(array) {
  return array.length - 1;
}

if (%Is64Bit()) {
  const small = new Uint8Array(8);
  const maxInt32 = new Uint8Array(2147483647);  // 2^31 - 1
  const large = new Uint8Array(2147483648);  // 2^31

  %PrepareFunctionForOptimization(lengthMinusOne);
  assertEquals(7, lengthMinusOne(small));
  %OptimizeMaglevOnNextCall(lengthMinusOne);
  assertEquals(7, lengthMinusOne(small));
  assertMaglevved(lengthMinusOne);

  // The largest length that still converts to an Int32.
  assertEquals(2147483646, lengthMinusOne(maxInt32));
  assertMaglevved(lengthMinusOne);

  // One more does not, so the conversion deoptimizes.
  assertEquals(2147483647, lengthMinusOne(large));
  assertUnoptimized(lengthMinusOne);
}
