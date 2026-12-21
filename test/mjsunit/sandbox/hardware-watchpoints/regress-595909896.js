// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --memory-corruption-via-watchpoints --sandbox-testing

const x = 1n << 100n;
Sandbox.markForCorruptionOnAccess(x, 'raw_digits');
const values = new Set();
for (let i = 0; i < 10; i++) {
  values.add(x * x);
}
assertTrue(values.size > 1, 'The BigInt product should have been mutated');
