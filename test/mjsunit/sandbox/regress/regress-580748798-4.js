// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax

// Forwarding an uncaged Wasm StructSet StoreOp(AnyTagged) into JSArray
// `elements` LoadOp(TaggedPointer) after JS-to-Wasm inlining must decompress
// the replacement into the main pointer-compression cage.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const baseStruct = builder.addStruct({fields: [], final: false});
const innerAnyStruct = builder.addStruct([makeField(kWasmAnyRef, true)]);
const externHolder = builder.addStruct({
  fields: [makeField(kWasmExternRef, false)],
  supertype: baseStruct,
});
const nestedHolder = builder.addStruct({
  fields: [makeField(wasmRefType(innerAnyStruct), false)],
  final: false,
});
const rootArray = builder.addArray(kWasmAnyRef, {mutable: false});

builder
    .addFunction('makeInner', makeSig([], [wasmRefType(innerAnyStruct)]))
    .addBody([
      kExprRefNull, kAnyRefCode,
      kGCPrefix, kExprStructNew, innerAnyStruct,
    ])
    .exportFunc();

builder
    .addFunction(
        'makeExternHolder',
        makeSig([kWasmExternRef], [wasmRefType(externHolder)]))
    .addBody([kExprLocalGet, 0, kGCPrefix, kExprStructNew, externHolder])
    .exportFunc();

builder
    .addFunction('makeNestedHolder', makeSig([], [wasmRefType(nestedHolder)]))
    .addBody([
      kExprRefNull, kAnyRefCode,
      kGCPrefix, kExprStructNew, innerAnyStruct,
      kGCPrefix, kExprStructNew, nestedHolder,
    ])
    .exportFunc();

builder
    .addFunction(
        'makeRoot', makeSig([kWasmExternRef], [wasmRefType(rootArray)]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kExprI32Const, 1,
      kGCPrefix, kExprArrayNew, rootArray,
    ])
    .exportFunc();

builder
    .addFunction('getExtern', makeSig([kWasmExternRef], [kWasmExternRef]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefCast, rootArray,
      kExprI32Const, 0,
      kGCPrefix, kExprArrayGet, rootArray,
      kGCPrefix, kExprRefCast, externHolder,
      kGCPrefix, kExprStructGet, externHolder, 0,
    ])
    .exportFunc();

builder
    .addFunction('setNestedVal', makeSig([kWasmExternRef, kWasmExternRef], []))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefCast, rootArray,
      kExprI32Const, 0,
      kGCPrefix, kExprArrayGet, rootArray,
      kGCPrefix, kExprRefCast, nestedHolder,
      kGCPrefix, kExprStructGet, nestedHolder, 0,
      kExprLocalGet, 1,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprStructSet, innerAnyStruct, 0,
    ])
    .exportFunc();

const wasm = builder.instantiate().exports;

const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const kHeapObjectTag = 1;
const kMapType = Sandbox.getInstanceTypeIdFor('MAP_TYPE');
const kWasmTypeInfoOffset = Sandbox.getFieldOffset(
    kMapType, 'constructor_or_back_pointer_or_native_context');
const kWasmTypeInfoType = Sandbox.getInstanceTypeIdFor('WASM_TYPE_INFO_TYPE');
const kSupertypesOffset =
    Sandbox.getFieldOffset(kWasmTypeInfoType, 'supertypes');
// WasmStruct::kHeaderSize == 2 * kTaggedSize (not exposed via getFieldOffset).
const kWasmStructField0Offset = 8;

const holder = wasm.makeExternHolder(wasm.makeInner());
const nestedMapTagged =
    memory.getUint32(Sandbox.getAddressOf(wasm.makeNestedHolder()), true);
const holderMap =
    memory.getUint32(Sandbox.getAddressOf(holder), true) - kHeapObjectTag;
const holderTypeInfo =
    memory.getUint32(holderMap + kWasmTypeInfoOffset, true) - kHeapObjectTag;
memory.setUint32(holderTypeInfo + kSupertypesOffset, nestedMapTagged, true);

const root = wasm.makeRoot(holder);
const jsArray = [1.1, 2.2, 3.3, 4.4];
jsArray.unique_map = 1;

function writeElement(arr, index, value, doWrite) {
  if (!doWrite) return 0;
  arr[index] = value;
  return 1;
}

function trigger(r, index, value, doWrite) {
  const arr = wasm.getExtern(r);
  wasm.setNestedVal(r, 0x3fffffff);
  return writeElement(arr, index, value, doWrite);
}

%WasmTierUpFunction(wasm.getExtern);
%WasmTierUpFunction(wasm.setNestedVal);
%PrepareFunctionForOptimization(writeElement);
%PrepareFunctionForOptimization(trigger);
for (let i = 0; i < 50; i++) {
  writeElement(jsArray, i & 3, 1.5, true);
  trigger(root, 0, 1.5, false);
}
%OptimizeFunctionOnNextCall(trigger);
trigger(root, 0, 1.5, false);

memory.setUint32(
    Sandbox.getAddressOf(holder) + kWasmStructField0Offset,
    Sandbox.getAddressOf(jsArray) + kHeapObjectTag, true);
Sandbox.corruptObjectField(jsArray, 'length', 0x7ffffffe);

trigger(root, 0x20000000, 13.37, true);
