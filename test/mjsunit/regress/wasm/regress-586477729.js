// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// ValueDeserializer::ReadWasmMemory must not drop a resizable SharedArrayBuffer
// when the shared memory grows concurrently during deserialization.

const kNumWorkers = 4;
const kMessagesPerRound = 100;
const kMaxRounds = 24;
const kMaxPages = 200;
const kMaxByteLength = kMaxPages * 65536;

function workerCode(expectedMaxByteLength) {
  let sync = null;
  let ok = true;
  onmessage = function({data}) {
    if (data instanceof WebAssembly.Memory) {
      Atomics.add(sync, 3, 1);
      if (!data.buffer.growable ||
          data.buffer.maxByteLength !== expectedMaxByteLength) {
        ok = false;
      }
    } else if (Array.isArray(data)) {
      Atomics.add(sync, 3, 1);
      const [buf, mem] = data;
      if (!mem.buffer.growable ||
          mem.buffer.maxByteLength !== expectedMaxByteLength ||
          mem.buffer !== buf) {
        ok = false;
      }
    } else if (data.cmd === 'wait') {
      sync = data.sync;
      Atomics.add(sync, 0, 1);
      while (Atomics.load(sync, 1) === 0) {}
    } else if (data.cmd === 'done') {
      Atomics.add(sync, 2, 1);
      postMessage(ok);
      ok = true;
    }
  };
}

const workers = [];
for (let w = 0; w < kNumWorkers; w++) {
  workers.push(
      new Worker(workerCode, {type: 'function', arguments: [kMaxByteLength]}));
}

let allOk = true;
for (let round = 0; round < kMaxRounds && allOk; round++) {
  const mem = new WebAssembly.Memory({
    initial: 0,
    maximum: kMaxPages,
    shared: true,
  });
  const buf = mem.toResizableBuffer();

  const sync = new Int32Array(new SharedArrayBuffer(16));
  for (const w of workers) {
    w.postMessage({cmd: 'wait', sync});
  }
  while (Atomics.load(sync, 0) < kNumWorkers) {}

  // Alternate between serializing the memory first and serializing the
  // resizable buffer first (backreference path in ReadWasmMemory).
  const payload = (round % 2 === 0) ? mem : [buf, mem];
  for (let i = 0; i < kMessagesPerRound; i++) {
    for (const w of workers) {
      w.postMessage(payload);
    }
  }
  for (const w of workers) {
    w.postMessage({cmd: 'done'});
  }

  Atomics.store(sync, 1, 1);
  let pages = 0;
  while (Atomics.load(sync, 2) < kNumWorkers && pages < kMaxPages) {
    if (pages <= Atomics.load(sync, 3)) {
      mem.grow(1);
      pages++;
    }
  }

  for (const w of workers) {
    if (!w.getMessage()) {
      allOk = false;
    }
  }
}

for (const w of workers) {
  w.terminateAndWait();
}

assertTrue(allOk);
