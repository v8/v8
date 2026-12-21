// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Turboshaft's LoopUnrollingReducer::PartiallyUnrollLoop must not elide the
// only loop stack check when GetPartialUnrollCount returns 1 for huge
// functions.

const workerCode = `
  d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

  const builder = new WasmModuleBuilder();
  const terminate = builder.addImport('env', 'terminate', kSig_v_v);

  const prefix = [
    kExprCallFunction, terminate,
    kExprLoop, kWasmVoid,
      kExprLocalGet, 0,
      kExprI32Const, 1,
      kExprI32Sub,
      kExprLocalTee, 0,
      kExprBrIf, 0,
    kExprEnd,
    kExprI32Const, 0,
  ];

  // Pad with > 1,000,000 Turboshaft ops split across small blocks so
  // op_id_count() exceeds
  // LoopUnrollingAnalyzer::kMaxFunctionSizeForPartialUnrolling and
  // GetPartialUnrollCount returns 1, while keeping --wasm-random-rescheduling
  // fast (its ready-op scan is quadratic within a single dependent chain).
  const kBlocks = 5_005;
  const kClzPerBlock = 200;
  const kBytesPerBlock = 2 + 2 + 2 + kClzPerBlock + 4 + 1;
  const body = new Uint8Array(prefix.length + kBlocks * kBytesPerBlock + 1);
  let pos = 0;
  body.set(prefix, pos);
  pos += prefix.length;
  for (let i = 0; i < kBlocks; i++) {
    body[pos++] = kExprLocalGet;
    body[pos++] = 0;
    body[pos++] = kExprIf;
    body[pos++] = kWasmI32;
    body[pos++] = kExprI32Const;
    body[pos++] = 0;
    body.fill(kExprI32Clz, pos, pos + kClzPerBlock);
    pos += kClzPerBlock;
    body[pos++] = kExprElse;
    body[pos++] = kExprI32Const;
    body[pos++] = 0;
    body[pos++] = kExprEnd;
    body[pos++] = kExprI32Ior;
  }
  body[pos++] = kExprEnd;

  builder.addFunction('spin', kSig_i_i)
      .addBodyWithEnd(body)
      .exportFunc();

  const instance = builder.instantiate({env: {terminate: d8.terminate}});
  %WasmTierUpFunction(instance.exports.spin);
  postMessage('ready');
  instance.exports.spin(2);
  postMessage('not interrupted');
`;

const w = new Worker(workerCode, {type: 'string'});
assertEquals('ready', w.getMessage());
const msg = w.getMessage();
w.terminateAndWait();
assertEquals(undefined, msg);
