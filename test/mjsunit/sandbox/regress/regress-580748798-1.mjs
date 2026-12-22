// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// MODULE
// Flags: --sandbox-testing --allow-natives-syntax

// Forwarding an uncaged LoadOp(TaggedSigned) (`x.outSmi` at PropertyArray+8)
// into LoadOp(TaggedPointer) (`targetArr.elements` at JSArray+8) in
// LateLoadEliminationReducer must decompress the replacement into the main
// pointer-compression cage.

export let targetArr = [1.1, 2.2];
const keepExport = () => targetArr;

function makeTemplate() {
  const o = {};
  o.in0 = 1;
  o.in1 = 1;
  o.in2 = 1;
  o.in3 = 1;
  o.outSmi = 42;
  return o;
}
const template = makeTemplate();

import(import.meta.url).then((ns) => {
  const kFuncType =
      Sandbox.getInstanceTypeIdFor('JS_FUNCTION_WITHOUT_PROTOTYPE_TYPE');
  const kContextOffset = Sandbox.getFieldOffset(kFuncType, 'context');
  const kSourceTextModuleType =
      Sandbox.getInstanceTypeIdFor('SOURCE_TEXT_MODULE_TYPE');
  const kRegularExportsOffset =
      Sandbox.getFieldOffset(kSourceTextModuleType, 'regular_exports');
  const kFixedArrayType = Sandbox.getInstanceTypeIdFor('FIXED_ARRAY_TYPE');
  const kFixedArrayObjectsOffset =
      Sandbox.getFieldOffset(kFixedArrayType, 'objects');
  const kJSArrayType = Sandbox.getInstanceTypeIdFor('JS_ARRAY_TYPE');
  const kElementsOffset = Sandbox.getFieldOffset(kJSArrayType, 'elements');
  const kModuleContextType =
      Sandbox.getInstanceTypeIdFor('MODULE_CONTEXT_TYPE');
  const kCtxElementsOffset =
      Sandbox.getFieldOffset(kModuleContextType, 'elements');

  const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
  const readPtr = (addr) => memory.getUint32(addr, true) - 1;

  const moduleCtx = readPtr(Sandbox.getAddressOf(keepExport) + kContextOffset);
  let moduleAddr = 0;
  for (let off = kCtxElementsOffset; off <= kCtxElementsOffset + 16; off += 4) {
    const cand = readPtr(moduleCtx + off);
    if (cand > 0 &&
        Sandbox.getInstanceTypeIdOfObjectAt(cand) === kSourceTextModuleType) {
      moduleAddr = cand;
      break;
    }
  }
  const regularExports = readPtr(moduleAddr + kRegularExportsOffset);
  const cellAddr = readPtr(regularExports + kFixedArrayObjectsOffset);
  const cellMap = memory.getUint32(cellAddr, true);
  const templateMap = memory.getUint32(Sandbox.getAddressOf(template), true);

  const box = [template];
  const boxElems = readPtr(Sandbox.getAddressOf(box) + kElementsOffset);
  memory.setUint32(boxElems + kFixedArrayObjectsOffset, cellAddr | 1, true);

  Object.defineProperty(globalThis, 'gCell', {value: box[0]});
  Object.defineProperty(globalThis, 'gTemplate', {value: template});

  function readOutSmi(x) {
    return x.outSmi;
  }
  function writeElem(a, idx) {
    a[idx] = 1.5;
  }
  function trigger(idx, run) {
    if (!run) return false;
    let x = gTemplate;
    let next = gTemplate;
    for (let i = 0; i < 4; i++) {
      x = next;
      next = gCell;
    }
    const s = readOutSmi(x);
    writeElem(ns.targetArr, idx);
    return s === 0;
  }

  %PrepareFunctionForOptimization(readOutSmi);
  %PrepareFunctionForOptimization(writeElem);
  %PrepareFunctionForOptimization(trigger);
  for (let i = 0; i < 10; i++) {
    readOutSmi(template);
    writeElem(targetArr, 0);
  }
  memory.setUint32(cellAddr, templateMap, true);
  for (let i = 0; i < 5; i++) {
    trigger(0, true);
  }
  memory.setUint32(cellAddr, cellMap, true);
  %OptimizeFunctionOnNextCall(trigger);
  trigger(0, false);

  memory.setUint32(cellAddr, templateMap, true);
  Sandbox.corruptObjectField(targetArr, 'elements', 0xffffffff);
  Sandbox.corruptObjectField(targetArr, 'length', 0x7ffffffe);
  trigger(0x10000000, true);
});
