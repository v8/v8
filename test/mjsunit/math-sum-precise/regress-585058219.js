// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Test concurrent access to SharedArrayBuffer TypedArrays in IterableForEach
// (via Math.sumPrecise) to catch TSan data races.

function onmessage({data: [sab, gsab, ctrl]}) {
  const i32 = new Int32Array(sab);
  const g32 = new Int32Array(gsab);
  const control = new Int32Array(ctrl);
  Atomics.store(control, 0, 1);
  let val = 1;
  while (Atomics.load(control, 1) === 0) {
    i32.fill(val);
    g32.fill(val);
    val = (val + 1) | 0;
  }
}

const sab = new SharedArrayBuffer(4096);
const gsab = new SharedArrayBuffer(4096, {maxByteLength: 8192});
const ctrl = new Int32Array(new SharedArrayBuffer(8));

const views = [
  new Int32Array(sab),
  new Int32Array(sab, 4),
  new Uint8Array(sab),
  new Float16Array(sab),
  new Float16Array(sab, 2),
  new Float64Array(sab),
  new Int32Array(gsab),
];

const worker = new Worker(`onmessage = ${onmessage}`, {type: 'string'});
worker.postMessage([sab, gsab, ctrl.buffer]);

// Wait until the worker starts writing concurrently to the shared buffers.
while (Atomics.load(ctrl, 0) === 0) {}

for (let i = 0; i < 50; ++i) {
  for (const view of views) {
    Math.sumPrecise(view);
  }
}

Atomics.store(ctrl, 1, 1);
worker.terminate();
