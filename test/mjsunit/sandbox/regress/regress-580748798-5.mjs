// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// MODULE
// Flags: --sandbox-testing --allow-natives-syntax

// Forwarding a mixed PhiOp(LoadOp(TaggedSigned), HeapObject) through
// CheckHeapObject and StoreOp(TaggedPointer) into LoadOp(TaggedPointer)
// (`targetArr.elements`) must decompress the replacement into the main
// pointer-compression cage.

export let targetArr = [1.1];
const keepExport = () => targetArr;

function makeTemplate() {
  const o = {};
  o.in0 = 1;
  o.in1 = 1;
  o.in2 = 1;
  o.in3 = 1;
  o.outObj = {x: 1};
  o.outObj = [1];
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
  const kLengthOffset = Sandbox.getFieldOffset(kJSArrayType, 'length');
  const kModuleContextType =
      Sandbox.getInstanceTypeIdFor('MODULE_CONTEXT_TYPE');
  const kCtxElementsOffset =
      Sandbox.getFieldOffset(kModuleContextType, 'elements');
  const kCellType = Sandbox.getInstanceTypeIdFor('CELL_TYPE');
  const kCellValueOffset = Sandbox.getFieldOffset(kCellType, 'maybe_value');
  const kFirstInObjectPropOffset = kElementsOffset + 4;

  const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
  const read32 = (addr) => memory.getUint32(addr >>> 0, true);
  const write32 = (addr, val) => memory.setUint32(addr >>> 0, val >>> 0, true);
  const readPtr = (addr) => read32(addr) - 1;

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
  const cellMap = read32(cellAddr);
  const templateMap = read32(Sandbox.getAddressOf(template));

  const box = [template];
  const boxElems = readPtr(Sandbox.getAddressOf(box) + kElementsOffset);
  write32(boxElems + kFixedArrayObjectsOffset, cellAddr | 1);
  const cellObj = box[0];

  Object.defineProperty(globalThis, 'gCell', {
    value: cellObj,
    writable: false,
    configurable: false,
  });
  Object.defineProperty(globalThis, 'gTemplate', {
    value: template,
    writable: false,
    configurable: false,
  });

  const smiSrc = {smi: 0};
  smiSrc.smi = 1;
  const heapGuard = {ptr: {a: 1}};
  heapGuard.ptr = [1, 2];
  const fallback = {r: 1, s: 2};
  const fallbackAddr0 = Sandbox.getAddressOf(fallback);
  const origFallbackElems = read32(fallbackAddr0 + kElementsOffset);
  const origFallbackProp0 = read32(fallbackAddr0 + kFirstInObjectPropOffset);

  const doubleArr = targetArr;
  const origDoubleArrElements =
      read32(Sandbox.getAddressOf(doubleArr) + kElementsOffset);

  function writeProp(x, val) {
    x.outObj = val;
  }
  function writeElem(a, idx) {
    a[idx] = 1.1;
  }
  function trigger(src, guard, fb, useSmi, pickV, idx, run) {
    const raw = src.smi;
    const v = useSmi ? raw : fb;
    if (!run) return false;
    guard.ptr = v;
    const vPtr = pickV ? v : fb;
    let x = gTemplate;
    let next = gTemplate;
    for (let i = 0; i < 4; i++) {
      x = next;
      next = gCell;
    }
    writeProp(x, vPtr);
    writeElem(ns.targetArr, idx);
    return true;
  }

  %PrepareFunctionForOptimization(writeProp);
  %PrepareFunctionForOptimization(writeElem);
  %PrepareFunctionForOptimization(trigger);
  for (let i = 0; i < 20; i++) {
    writeProp(template, fallback);
    writeElem(doubleArr, 0);
  }
  write32(Sandbox.getAddressOf(gCell), templateMap);
  for (let i = 0; i < 6; i++) {
    trigger(smiSrc, heapGuard, fallback, false, (i & 1) === 0, 0, true);
    write32(Sandbox.getAddressOf(doubleArr) + kElementsOffset,
            origDoubleArrElements);
    const curFallbackAddr = Sandbox.getAddressOf(fallback);
    write32(curFallbackAddr + kElementsOffset, origFallbackElems);
    write32(curFallbackAddr + kFirstInObjectPropOffset, origFallbackProp0);
  }
  write32(Sandbox.getAddressOf(gCell), cellMap);
  for (let i = 0; i < 10; i++) {
    trigger(smiSrc, heapGuard, fallback, (i & 1) === 0, (i & 1) === 0, 0,
            false);
  }
  %OptimizeFunctionOnNextCall(trigger);
  trigger(smiSrc, heapGuard, fallback, true, true, 0, false);

  const youngGuard = {ptr: {a: 1}};
  youngGuard.ptr = [1, 2];
  const youngDoubleArr = [1.1];
  const curCellAddr = Sandbox.getAddressOf(gCell);
  const arrAddr = Sandbox.getAddressOf(youngDoubleArr);
  write32(curCellAddr, templateMap);
  write32(curCellAddr + kCellValueOffset, arrAddr | 1);
  write32(arrAddr + kLengthOffset, 0x7ffffffe);
  write32(Sandbox.getAddressOf(smiSrc) + kFirstInObjectPropOffset, 0xffffffff);

  trigger(smiSrc, youngGuard, fallback, true, true, 0x10000000, true);
});
