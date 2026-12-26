// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/wasm_gc_type_flow.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

using fast::BinaryOp;
using fast::Expression;
using fast::Statement;
using fast::Tree;
using fast::UnaryOp;
using wasm::AppendCountedSection;
using wasm::AppendEnd;
using wasm::AppendI32Const;
using wasm::AppendOp;
using wasm::BrOnCastInstruction;
using wasm::EncodeBrOnCastInstruction;
using wasm::EncodeCodeEntry;
using wasm::EncodeExportEntry;
using wasm::EncodeFuncTypeBody;
using wasm::EncodeHeapType;
using wasm::EncodeStructTypeBody;
using wasm::EncodeU32Leb;
using wasm::EncodeUtf8Name;
using wasm::EncodeValueType;
using wasm::StructFieldInfo;
using wasm::ValueType;
using wasm::ValueTypeKind;

REDLINE_TUNABLE(kMaxHierarchyDepth,
                "generators.WasmGcTypeFlow.max_hierarchy_depth", 4, 2, 6,
                "maximum depth of the generated struct subtype chain");
REDLINE_TUNABLE(kSiblingChance, "generators.WasmGcTypeFlow.sibling_chance", 0.5,
                0, 1, "probability of adding a sibling subtype under the root");
REDLINE_TUNABLE(kDescriptorChance,
                "generators.WasmGcTypeFlow.descriptor_chance", 0.35, 0, 1,
                "probability of pairing structs with custom descriptors");
REDLINE_TUNABLE(kArrayChance, "generators.WasmGcTypeFlow.array_chance", 0.35, 0,
                1, "probability of adding a mutable GC array type");
REDLINE_TUNABLE(kImportChance, "generators.WasmGcTypeFlow.import_chance", 0.5,
                0, 1, "probability of importing a void host callback");
REDLINE_TUNABLE(kMaxFunctions, "generators.WasmGcTypeFlow.max_functions", 4, 1,
                8, "maximum number of exported body functions");
REDLINE_TUNABLE(kMaxRefParams, "generators.WasmGcTypeFlow.max_ref_params", 3, 1,
                5, "maximum number of reference parameters per function");
REDLINE_TUNABLE(kMaxRefLocals, "generators.WasmGcTypeFlow.max_ref_locals", 4, 1,
                8, "maximum number of extra reference locals per function");
REDLINE_TUNABLE(kMaxStmts, "generators.WasmGcTypeFlow.max_stmts", 6, 1, 16,
                "maximum number of top-level statements per function");
REDLINE_TUNABLE(kMaxLoopDepth, "generators.WasmGcTypeFlow.max_loop_depth", 2, 0,
                3, "maximum nesting depth for generated loops");
REDLINE_TUNABLE(kMaxLoopIters, "generators.WasmGcTypeFlow.max_loop_iters", 24,
                2, 128, "maximum iteration bound for generated loops");
REDLINE_TUNABLE(kMaxLoopStmts, "generators.WasmGcTypeFlow.max_loop_stmts", 5, 1,
                10, "maximum statements inside one generated loop");
REDLINE_TUNABLE(kNullArgChance, "generators.WasmGcTypeFlow.null_arg_chance",
                0.3, 0, 1,
                "probability of passing null for a nullable argument");
REDLINE_TUNABLE(kHotLocalChance, "generators.WasmGcTypeFlow.hot_local_chance",
                0.55, 0, 1,
                "probability of reusing the most recently touched ref local");
REDLINE_TUNABLE(kSameFamilyCastChance,
                "generators.WasmGcTypeFlow.same_family_cast_chance", 0.75, 0, 1,
                "probability of picking a cast target in the same type family");
REDLINE_TUNABLE(kCoreStmtWeight, "generators.WasmGcTypeFlow.core_stmt_weight",
                3, 1, 10,
                "weight for core ref-flow, cast, test, branch, and loop ops");
REDLINE_TUNABLE(kAuxStmtWeight, "generators.WasmGcTypeFlow.aux_stmt_weight", 1,
                0, 10,
                "weight for secondary struct, select, diamond, and ref.eq ops");
REDLINE_TUNABLE(kExactCastChance, "generators.WasmGcTypeFlow.exact_cast_chance",
                0.45, 0, 1,
                "probability of exact target heap types with descriptors");
REDLINE_TUNABLE(kTierUpChance, "generators.WasmGcTypeFlow.tier_up_chance", 0.7,
                0, 1, "probability of calling %WasmTierUpFunction");
REDLINE_TUNABLE(kInlineWrapperChance,
                "generators.WasmGcTypeFlow.inline_wrapper_chance", 0.3, 0, 1,
                "probability of optimizing a wrapper when tier-up is skipped");
REDLINE_TUNABLE(kMaxCallsPerFunc,
                "generators.WasmGcTypeFlow.max_calls_per_func", 3, 1, 6,
                "maximum JavaScript calls per exported function");

constexpr uint32_t kNoType = UINT32_MAX;
constexpr uint8_t kVoidBlockType = 0x40;

struct TypeMeta {
  enum class Kind : uint8_t { kStruct, kArray };
  Kind kind = Kind::kStruct;
  uint32_t type_index = 0;
  uint32_t super_index = kNoType;
  uint32_t descriptor_index = kNoType;
  uint32_t describes_index = kNoType;
  bool is_final = false;
  std::vector<StructFieldInfo> fields;
  ValueType elem_type;
};

struct FuncSpec {
  std::string name;
  uint32_t sig_index = 0;
  std::vector<ValueType> params;
  std::vector<ValueType> locals;
  std::vector<uint8_t> code;
};

struct ModulePlan {
  std::vector<uint8_t> bytes;
  bool has_import = false;
  uint32_t num_constructors = 0;
  std::vector<uint32_t> ctor_struct_types;
  std::vector<std::pair<std::string, std::vector<ValueType>>> exports;
  std::vector<uint32_t> super_by_type;
};

struct ModuleBuilder {
  explicit ModuleBuilder(Random& rng_in) : rng(rng_in) {}

  Random& rng;
  bool use_descriptors = false;
  bool use_array = false;
  bool has_import = false;
  uint32_t import_func_index = 0;
  uint32_t import_sig_index = 0;
  uint32_t next_type_index = 0;
  uint32_t type_entry_count = 0;
  uint32_t array_type_index = kNoType;
  std::vector<uint32_t> struct_types;
  std::vector<uint32_t> descriptor_types;
  std::vector<TypeMeta> metas;
  std::vector<uint32_t> meta_by_type;
  std::vector<uint8_t> type_section_body;

  struct FuncSigEntry {
    std::vector<ValueType> params;
    std::vector<ValueType> results;
    uint32_t type_index = 0;
  };
  std::vector<FuncSigEntry> func_sigs;

  void RegisterMeta(TypeMeta meta) {
    if (meta.type_index >= meta_by_type.size()) {
      meta_by_type.resize(meta.type_index + 1, kNoType);
    }
    meta_by_type[meta.type_index] = static_cast<uint32_t>(metas.size());
    metas.push_back(std::move(meta));
  }

  const TypeMeta* FindMeta(uint32_t ti) const {
    if (ti >= meta_by_type.size() || meta_by_type[ti] == kNoType) {
      return nullptr;
    }
    return &metas[meta_by_type[ti]];
  }

  uint32_t AddFuncSig(std::vector<ValueType> params,
                      std::vector<ValueType> results) {
    for (const FuncSigEntry& e : func_sigs) {
      if (e.params == params && e.results == results) {
        return e.type_index;
      }
    }
    const uint32_t idx = next_type_index++;
    ++type_entry_count;
    EncodeFuncTypeBody(params, results, &type_section_body);
    func_sigs.push_back(
        FuncSigEntry{std::move(params), std::move(results), idx});
    return idx;
  }

  bool IsHeapSubtype(uint32_t sub, uint32_t sup) const {
    uint32_t cur = sub;
    for (size_t step = 0; step <= metas.size() && cur != kNoType; ++step) {
      if (cur == sup) {
        return true;
      }
      const TypeMeta* m = FindMeta(cur);
      cur = (m != nullptr) ? m->super_index : kNoType;
    }
    return false;
  }

  bool IsSubtype(ValueType a, ValueType b) const {
    if (a.nullable && !b.nullable) {
      return false;
    }
    if (a.kind == ValueTypeKind::kNoneRef) {
      return b.IsRef();
    }
    if (b.kind == ValueTypeKind::kAnyRef) {
      return a.IsRef();
    }
    if (b.kind == ValueTypeKind::kEqRef) {
      return a.IsRef() && a.kind != ValueTypeKind::kAnyRef;
    }
    if (b.kind == ValueTypeKind::kStructRef) {
      if (a.kind == ValueTypeKind::kStructRef) {
        return true;
      }
      const TypeMeta* m = a.IsIndexedRef() ? FindMeta(a.type_index) : nullptr;
      return m != nullptr && m->kind == TypeMeta::Kind::kStruct;
    }
    if (b.kind == ValueTypeKind::kArrayRef) {
      if (a.kind == ValueTypeKind::kArrayRef) {
        return true;
      }
      const TypeMeta* m = a.IsIndexedRef() ? FindMeta(a.type_index) : nullptr;
      return m != nullptr && m->kind == TypeMeta::Kind::kArray;
    }
    if (b.kind == ValueTypeKind::kI31Ref) {
      return a.kind == ValueTypeKind::kI31Ref;
    }
    if (b.kind == ValueTypeKind::kNoneRef) {
      return false;
    }
    if (!a.IsIndexedRef() || !b.IsIndexedRef()) {
      return false;
    }
    if (b.exact) {
      return a.exact && a.type_index == b.type_index;
    }
    return IsHeapSubtype(a.type_index, b.type_index);
  }

  void AppendSubStruct(const TypeMeta& meta, std::vector<uint8_t>* out) {
    out->push_back(meta.is_final ? wasm::kTypeCodeSubFinal
                                 : wasm::kTypeCodeSub);
    if (meta.super_index != kNoType) {
      EncodeU32Leb(1, out);
      EncodeU32Leb(meta.super_index, out);
    } else {
      EncodeU32Leb(0, out);
    }
    if (meta.describes_index != kNoType) {
      out->push_back(wasm::kTypeCodeDescribes);
      EncodeU32Leb(meta.describes_index, out);
    }
    if (meta.descriptor_index != kNoType) {
      out->push_back(wasm::kTypeCodeDescriptor);
      EncodeU32Leb(meta.descriptor_index, out);
    }
    EncodeStructTypeBody(meta.fields, out);
  }

  void BuildTypes() {
    const int max_depth = std::max(2, kMaxHierarchyDepth.AsInt());
    const uint32_t depth = static_cast<uint32_t>(rng.Range(2, max_depth));
    const bool has_sibling = rng.Chance(kSiblingChance());
    const uint32_t total_structs = depth + (has_sibling ? 1u : 0u);
    use_descriptors = rng.Chance(kDescriptorChance());
    use_array = rng.Chance(kArrayChance());
    const bool wrap_rec = use_descriptors || rng.Coin();

    std::vector<TypeMeta> planned;
    for (uint32_t i = 0; i < total_structs; ++i) {
      const bool is_sib = has_sibling && i + 1 == total_structs;
      const uint32_t parent_slot = (i == 0) ? kNoType : (is_sib ? 0u : i - 1u);
      const bool has_child = (i == 0) || (!is_sib && i + 1 < depth);
      const bool is_final = !has_child && rng.Coin();
      const uint32_t s_idx = use_descriptors ? (2u * i) : i;
      const uint32_t d_idx = use_descriptors ? (2u * i + 1u) : kNoType;
      const uint32_t s_sup =
          (parent_slot == kNoType)
              ? kNoType
              : (use_descriptors ? (2u * parent_slot) : parent_slot);
      const uint32_t d_sup = (parent_slot == kNoType || !use_descriptors)
                                 ? kNoType
                                 : (2u * parent_slot + 1u);

      TypeMeta sm;
      sm.kind = TypeMeta::Kind::kStruct;
      sm.type_index = s_idx;
      sm.super_index = s_sup;
      sm.descriptor_index = d_idx;
      sm.is_final = is_final;
      if (parent_slot != kNoType) {
        sm.fields =
            planned[use_descriptors ? 2u * parent_slot : parent_slot].fields;
        const size_t fkind = rng.Index(4);
        const bool mut = rng.Coin();
        if (fkind == 0) {
          sm.fields.push_back(StructFieldInfo{ValueType::I32(), mut});
        } else if (fkind == 1) {
          sm.fields.push_back(StructFieldInfo{ValueType::I64(), mut});
        } else if (fkind == 2) {
          sm.fields.push_back(StructFieldInfo{ValueType::F64(), mut});
        } else {
          sm.fields.push_back(StructFieldInfo{
              ValueType::IndexedRef(0, /*is_nullable=*/true), mut});
        }
      } else {
        sm.fields.push_back(StructFieldInfo{ValueType::I32(), /*mut=*/true});
      }
      struct_types.push_back(s_idx);
      planned.push_back(sm);

      if (use_descriptors) {
        TypeMeta dm;
        dm.kind = TypeMeta::Kind::kStruct;
        dm.type_index = d_idx;
        dm.super_index = d_sup;
        dm.describes_index = s_idx;
        dm.is_final = is_final;
        if (parent_slot != kNoType) {
          dm.fields = planned[2u * parent_slot + 1u].fields;
        }
        dm.fields.push_back(StructFieldInfo{ValueType::I32(), /*mut=*/true});
        descriptor_types.push_back(d_idx);
        planned.push_back(dm);
      }
    }

    if (wrap_rec) {
      type_section_body.push_back(wasm::kTypeCodeRec);
      EncodeU32Leb(static_cast<uint32_t>(planned.size()), &type_section_body);
      ++type_entry_count;
    } else {
      type_entry_count += static_cast<uint32_t>(planned.size());
    }
    for (TypeMeta& m : planned) {
      AppendSubStruct(m, &type_section_body);
      RegisterMeta(std::move(m));
    }
    next_type_index = static_cast<uint32_t>(planned.size());

    if (use_array) {
      TypeMeta am;
      am.kind = TypeMeta::Kind::kArray;
      am.type_index = next_type_index++;
      am.is_final = true;
      am.elem_type = rng.Coin()
                         ? ValueType::I32()
                         : ValueType::IndexedRef(0, /*is_nullable=*/true);
      ++type_entry_count;
      type_section_body.push_back(wasm::kTypeCodeArray);
      wasm::EncodeStorageType(am.elem_type, &type_section_body);
      type_section_body.push_back(0x01);
      array_type_index = am.type_index;
      RegisterMeta(std::move(am));
    }
  }

  std::vector<ValueType> AllCastTargets() const {
    std::vector<ValueType> out = {
        ValueType::AbstractRef(ValueTypeKind::kAnyRef, false),
        ValueType::AbstractRef(ValueTypeKind::kAnyRef, true),
        ValueType::AbstractRef(ValueTypeKind::kEqRef, false),
        ValueType::AbstractRef(ValueTypeKind::kEqRef, true),
        ValueType::AbstractRef(ValueTypeKind::kStructRef, false),
        ValueType::AbstractRef(ValueTypeKind::kStructRef, true),
        ValueType::AbstractRef(ValueTypeKind::kI31Ref, false),
        ValueType::AbstractRef(ValueTypeKind::kI31Ref, true),
        ValueType::AbstractRef(ValueTypeKind::kNoneRef, true),
    };
    if (use_array) {
      out.push_back(ValueType::AbstractRef(ValueTypeKind::kArrayRef, false));
      out.push_back(ValueType::AbstractRef(ValueTypeKind::kArrayRef, true));
      out.push_back(ValueType::IndexedRef(array_type_index, false));
      out.push_back(ValueType::IndexedRef(array_type_index, true));
    }
    for (uint32_t ti : struct_types) {
      out.push_back(ValueType::IndexedRef(ti, false));
      out.push_back(ValueType::IndexedRef(ti, true));
    }
    for (uint32_t ti : descriptor_types) {
      out.push_back(ValueType::IndexedRef(ti, false));
      out.push_back(ValueType::IndexedRef(ti, true));
    }
    return out;
  }

  void EmitDefaultStruct(uint32_t ti, std::vector<uint8_t>* code) {
    const TypeMeta* m = FindMeta(ti);
    if (m != nullptr && m->descriptor_index != kNoType) {
      AppendOp(wasm::kOpStructNewDefault, code);
      EncodeU32Leb(m->descriptor_index, code);
      AppendOp(wasm::kOpStructNewDefaultDesc, code);
      EncodeU32Leb(ti, code);
      return;
    }
    AppendOp(wasm::kOpStructNewDefault, code);
    EncodeU32Leb(ti, code);
  }

  ValueType PickRandomRefType(bool allow_exact, bool allow_descriptor) {
    std::vector<ValueType> pool = {
        ValueType::AbstractRef(ValueTypeKind::kAnyRef, true),
        ValueType::AbstractRef(ValueTypeKind::kEqRef, true),
        ValueType::AbstractRef(ValueTypeKind::kStructRef, true),
    };
    for (uint32_t ti : struct_types) {
      pool.push_back(ValueType::IndexedRef(ti, true));
      pool.push_back(ValueType::IndexedRef(ti, false));
      if (allow_exact && use_descriptors) {
        pool.push_back(ValueType::IndexedRef(ti, true, /*is_exact=*/true));
      }
    }
    if (allow_descriptor) {
      for (uint32_t ti : descriptor_types) {
        pool.push_back(ValueType::IndexedRef(ti, true));
        if (allow_exact && use_descriptors) {
          pool.push_back(ValueType::IndexedRef(ti, true, /*is_exact=*/true));
        }
      }
    }
    if (use_array && !allow_descriptor) {
      pool.push_back(ValueType::IndexedRef(array_type_index, true));
    }
    return rng.Pick(pool);
  }

  struct FuncCtx {
    std::vector<ValueType> all_locals;
    std::vector<uint32_t> ref_locals;
    uint32_t i32_param = kNoType;
    uint32_t acc_local = 0;
    uint32_t hot_ref = kNoType;
    std::vector<uint32_t> loop_counters;
  };

  uint32_t PickRefLocal(FuncCtx& fctx) {
    if (fctx.hot_ref != kNoType && rng.Chance(kHotLocalChance())) {
      return fctx.hot_ref;
    }
    const uint32_t pick = rng.Pick(fctx.ref_locals);
    fctx.hot_ref = pick;
    return pick;
  }

  void EmitLocalGet(uint32_t idx, std::vector<uint8_t>* code) {
    AppendOp(wasm::kOpLocalGet, code);
    EncodeU32Leb(idx, code);
  }

  void EmitLocalSet(uint32_t idx, std::vector<uint8_t>* code) {
    AppendOp(wasm::kOpLocalSet, code);
    EncodeU32Leb(idx, code);
  }

  void EmitLocalTee(uint32_t idx, std::vector<uint8_t>* code) {
    AppendOp(wasm::kOpLocalTee, code);
    EncodeU32Leb(idx, code);
  }

  void EmitConsumeI32(FuncCtx& fctx, int depth, std::vector<uint8_t>* code) {
    const size_t choice = rng.Index(has_import ? 3 : 2);
    if (choice == 0) {
      EmitLocalGet(fctx.acc_local, code);
      AppendOp(wasm::kOpI32Add, code);
      EmitLocalSet(fctx.acc_local, code);
    } else if (choice == 1) {
      AppendOp(wasm::kOpIf, code);
      code->push_back(kVoidBlockType);
      if (depth > 0 && rng.Coin()) {
        EmitStmt(fctx, depth - 1, /*loop_depth=*/kMaxLoopDepth.AsInt(), code);
      }
      AppendEnd(code);
    } else {
      AppendOp(wasm::kOpCall, code);
      EncodeU32Leb(import_func_index, code);
    }
  }

  std::vector<uint32_t> CompatibleDestLocals(const FuncCtx& fctx,
                                             ValueType val_type) const {
    std::vector<uint32_t> out;
    for (uint32_t idx : fctx.ref_locals) {
      if (IsSubtype(val_type, fctx.all_locals[idx])) {
        out.push_back(idx);
      }
    }
    return out;
  }

  std::vector<uint32_t> CompatibleSrcLocals(const FuncCtx& fctx,
                                            ValueType req_type) const {
    std::vector<uint32_t> out;
    for (uint32_t idx : fctx.ref_locals) {
      if (IsSubtype(fctx.all_locals[idx], req_type)) {
        out.push_back(idx);
      }
    }
    return out;
  }

  bool EmitRefValue(const FuncCtx& fctx, ValueType req,
                    std::vector<uint8_t>* code, uint32_t avoid = kNoType) {
    std::vector<uint32_t> srcs = CompatibleSrcLocals(fctx, req);
    std::vector<uint32_t> other_srcs;
    for (uint32_t idx : srcs) {
      if (idx != avoid) {
        other_srcs.push_back(idx);
      }
    }
    const std::vector<uint32_t>& pref = other_srcs.empty() ? srcs : other_srcs;
    const size_t mode = rng.Index(4);
    if (!pref.empty() && mode <= 1) {
      EmitLocalGet(rng.Pick(pref), code);
      return true;
    }
    if (req.nullable && mode == 2) {
      std::vector<uint8_t> ht;
      if (EncodeHeapType(req, &ht)) {
        AppendOp(wasm::kOpRefNull, code);
        code->insert(code->end(), ht.begin(), ht.end());
        return true;
      }
    }
    if (req.IsIndexedRef()) {
      const TypeMeta* m = FindMeta(req.type_index);
      if (m != nullptr && m->kind == TypeMeta::Kind::kStruct) {
        EmitDefaultStruct(req.type_index, code);
        return true;
      }
      if (m != nullptr && m->kind == TypeMeta::Kind::kArray) {
        AppendI32Const(static_cast<int32_t>(rng.Index(4)), code);
        AppendOp(wasm::kOpArrayNewDefault, code);
        EncodeU32Leb(req.type_index, code);
        return true;
      }
    }
    if (req.kind == ValueTypeKind::kAnyRef ||
        req.kind == ValueTypeKind::kEqRef ||
        req.kind == ValueTypeKind::kI31Ref) {
      AppendI32Const(static_cast<int32_t>(rng.Range(-4, 8)), code);
      AppendOp(wasm::kOpRefI31, code);
      return true;
    }
    if (req.kind == ValueTypeKind::kStructRef && !struct_types.empty()) {
      EmitDefaultStruct(rng.Pick(struct_types), code);
      return true;
    }
    if (req.kind == ValueTypeKind::kArrayRef && use_array) {
      AppendI32Const(static_cast<int32_t>(rng.Index(4)), code);
      AppendOp(wasm::kOpArrayNewDefault, code);
      EncodeU32Leb(array_type_index, code);
      return true;
    }
    if (!srcs.empty()) {
      EmitLocalGet(rng.Pick(srcs), code);
      return true;
    }
    if (req.nullable) {
      std::vector<uint8_t> ht;
      if (EncodeHeapType(req, &ht)) {
        AppendOp(wasm::kOpRefNull, code);
        code->insert(code->end(), ht.begin(), ht.end());
        return true;
      }
    }
    return false;
  }

  void EmitFallbackOrExit(const FuncCtx& fctx, ValueType req,
                          std::vector<uint8_t>* code) {
    const size_t mode = rng.Index(3);
    if (mode == 0) {
      EmitLocalGet(fctx.acc_local, code);
      AppendOp(wasm::kOpReturn, code);
      return;
    }
    if (mode == 1) {
      AppendOp(wasm::kOpUnreachable, code);
      return;
    }
    if (!EmitRefValue(fctx, req, code)) {
      EmitLocalGet(fctx.acc_local, code);
      AppendOp(wasm::kOpReturn, code);
    }
  }

  void EmitFieldGet(uint32_t ti, const TypeMeta& m, FuncCtx& fctx, int depth,
                    std::vector<uint8_t>* code) {
    if (m.fields.empty()) {
      AppendOp(wasm::kOpDrop, code);
      return;
    }
    const uint32_t fi = static_cast<uint32_t>(rng.Index(m.fields.size()));
    AppendOp(wasm::kOpStructGet, code);
    EncodeU32Leb(ti, code);
    EncodeU32Leb(fi, code);
    const ValueType ft = m.fields[fi].type;
    if (ft == ValueType::I32()) {
      EmitConsumeI32(fctx, depth - 1, code);
    } else if (ft.IsRef()) {
      EmitConsumeRef(fctx, ft, depth - 1, code);
    } else {
      AppendOp(wasm::kOpDrop, code);
    }
  }

  ValueType PickCastTarget(ValueType src_type) {
    ValueType target = ValueType::AbstractRef(ValueTypeKind::kEqRef, true);
    if (rng.Chance(kSameFamilyCastChance())) {
      const TypeMeta* m =
          src_type.IsIndexedRef() ? FindMeta(src_type.type_index) : nullptr;
      const std::vector<uint32_t>& family =
          (m != nullptr && m->describes_index != kNoType) ? descriptor_types
                                                          : struct_types;
      if (!family.empty()) {
        const uint32_t picked = rng.Pick(family);
        const bool is_nullable = rng.Coin();
        target = ValueType::IndexedRef(picked, is_nullable);
      }
    } else {
      target = rng.Pick(AllCastTargets());
    }
    if (use_descriptors && target.IsIndexedRef() &&
        rng.Chance(kExactCastChance())) {
      target.exact = true;
    }
    return target;
  }

  void EmitConsumeRef(FuncCtx& fctx, ValueType val_type, int depth,
                      std::vector<uint8_t>* code) {
    if (depth <= 0) {
      const std::vector<uint32_t> dsts = CompatibleDestLocals(fctx, val_type);
      if (!dsts.empty() && rng.Coin()) {
        EmitLocalSet(rng.Pick(dsts), code);
      } else {
        AppendOp(wasm::kOpDrop, code);
      }
      return;
    }

    const TypeMeta* meta =
        val_type.IsIndexedRef() ? FindMeta(val_type.type_index) : nullptr;
    const std::vector<uint32_t> dsts = CompatibleDestLocals(fctx, val_type);

    enum class Action : uint8_t {
      kSetLocal,
      kTeeLocal,
      kRefCast,
      kRefTest,
      kRefIsNull,
      kAsNonNull,
      kStructGet,
      kGetDesc,
      kArrayLen,
    };
    std::vector<Action> actions = {Action::kRefCast, Action::kRefTest,
                                   Action::kRefIsNull};
    if (!dsts.empty()) {
      actions.push_back(Action::kSetLocal);
      actions.push_back(Action::kTeeLocal);
    }
    if (val_type.nullable) {
      actions.push_back(Action::kAsNonNull);
    }
    if (meta != nullptr && meta->kind == TypeMeta::Kind::kStruct) {
      actions.push_back(Action::kStructGet);
      if (use_descriptors && meta->descriptor_index != kNoType) {
        actions.push_back(Action::kGetDesc);
      }
    }
    if (val_type.kind == ValueTypeKind::kArrayRef ||
        (meta != nullptr && meta->kind == TypeMeta::Kind::kArray)) {
      actions.push_back(Action::kArrayLen);
    }

    switch (rng.Pick(actions)) {
      case Action::kSetLocal: {
        const uint32_t dst = rng.Pick(dsts);
        EmitLocalSet(dst, code);
        fctx.hot_ref = dst;
        return;
      }
      case Action::kTeeLocal: {
        const uint32_t dst = rng.Pick(dsts);
        EmitLocalTee(dst, code);
        fctx.hot_ref = dst;
        EmitConsumeRef(fctx, fctx.all_locals[dst], depth - 1, code);
        return;
      }
      case Action::kRefCast: {
        const ValueType target = PickCastTarget(val_type);
        std::vector<uint8_t> ht;
        if (!EncodeHeapType(target, &ht)) {
          AppendOp(wasm::kOpDrop, code);
          return;
        }
        AppendOp(target.nullable ? wasm::kOpRefCastNull : wasm::kOpRefCast,
                 code);
        code->insert(code->end(), ht.begin(), ht.end());
        EmitConsumeRef(fctx, target, depth - 1, code);
        return;
      }
      case Action::kRefTest: {
        const ValueType target = PickCastTarget(val_type);
        std::vector<uint8_t> ht;
        if (!EncodeHeapType(target, &ht)) {
          AppendOp(wasm::kOpDrop, code);
          return;
        }
        AppendOp(target.nullable ? wasm::kOpRefTestNull : wasm::kOpRefTest,
                 code);
        code->insert(code->end(), ht.begin(), ht.end());
        EmitConsumeI32(fctx, depth - 1, code);
        return;
      }
      case Action::kRefIsNull:
        AppendOp(wasm::kOpRefIsNull, code);
        EmitConsumeI32(fctx, depth - 1, code);
        return;
      case Action::kAsNonNull: {
        AppendOp(wasm::kOpRefAsNonNull, code);
        ValueType nn = val_type;
        nn.nullable = false;
        EmitConsumeRef(fctx, nn, depth - 1, code);
        return;
      }
      case Action::kStructGet:
        EmitFieldGet(val_type.type_index, *meta, fctx, depth, code);
        return;
      case Action::kGetDesc: {
        AppendOp(wasm::kOpRefGetDesc, code);
        EncodeU32Leb(val_type.type_index, code);
        const ValueType desc_type = ValueType::IndexedRef(
            meta->descriptor_index, /*is_nullable=*/false, val_type.exact);
        EmitConsumeRef(fctx, desc_type, depth - 1, code);
        return;
      }
      case Action::kArrayLen:
        AppendOp(wasm::kOpArrayLen, code);
        EmitConsumeI32(fctx, depth - 1, code);
        return;
    }
  }

  void EmitRefBranchStmt(FuncCtx& fctx, int depth, std::vector<uint8_t>* code) {
    if (fctx.ref_locals.empty()) {
      return;
    }
    const uint32_t src_idx = PickRefLocal(fctx);
    const ValueType src_t = fctx.all_locals[src_idx];

    enum class BranchKind : uint8_t {
      kBrOnNull,
      kBrOnNonNull,
      kBrOnCast,
      kBrOnCastFail,
    };
    std::vector<BranchKind> kinds = {BranchKind::kBrOnCast,
                                     BranchKind::kBrOnCastFail};
    if (src_t.nullable) {
      kinds.push_back(BranchKind::kBrOnNull);
      kinds.push_back(BranchKind::kBrOnNonNull);
    }
    const BranchKind kind = rng.Pick(kinds);
    if (kind == BranchKind::kBrOnNull) {
      AppendOp(wasm::kOpBlock, code);
      code->push_back(kVoidBlockType);
      EmitLocalGet(src_idx, code);
      AppendOp(wasm::kOpBrOnNull, code);
      EncodeU32Leb(0, code);
      ValueType nn = src_t;
      nn.nullable = false;
      EmitConsumeRef(fctx, nn, depth, code);
      if (rng.Coin()) {
        EmitLocalGet(fctx.acc_local, code);
        AppendOp(wasm::kOpReturn, code);
      }
      AppendEnd(code);
      return;
    }
    if (kind == BranchKind::kBrOnNonNull) {
      ValueType nn = src_t;
      nn.nullable = false;
      std::vector<uint8_t> bt;
      if (!EncodeValueType(nn, &bt)) {
        return;
      }
      AppendOp(wasm::kOpBlock, code);
      code->insert(code->end(), bt.begin(), bt.end());
      EmitLocalGet(src_idx, code);
      AppendOp(wasm::kOpBrOnNonNull, code);
      EncodeU32Leb(0, code);
      EmitFallbackOrExit(fctx, nn, code);
      AppendEnd(code);
      EmitConsumeRef(fctx, nn, depth, code);
      return;
    }

    ValueType src_imm = src_t;
    std::vector<ValueType> concrete_cands;
    std::vector<ValueType> abstract_cands;
    for (ValueType cand : AllCastTargets()) {
      if (cand.kind == ValueTypeKind::kNoneRef || cand == src_imm ||
          !IsSubtype(cand, src_imm)) {
        continue;
      }
      if (cand.IsIndexedRef()) {
        concrete_cands.push_back(cand);
      } else {
        abstract_cands.push_back(cand);
      }
    }
    if (use_descriptors && src_imm.IsIndexedRef() && !src_imm.exact) {
      concrete_cands.push_back(ValueType::IndexedRef(src_imm.type_index, false,
                                                     /*is_exact=*/true));
      if (src_imm.nullable) {
        concrete_cands.push_back(ValueType::IndexedRef(src_imm.type_index, true,
                                                       /*is_exact=*/true));
      }
    }
    const std::vector<ValueType>& dst_cands =
        (!concrete_cands.empty() && rng.Chance(kSameFamilyCastChance()))
            ? concrete_cands
            : (abstract_cands.empty() ? concrete_cands : abstract_cands);
    if (dst_cands.empty()) {
      return;
    }
    const ValueType dst_imm = rng.Pick(dst_cands);
    ValueType diff = src_imm;
    diff.nullable = src_imm.nullable && !dst_imm.nullable;

    const bool on_fail = (kind == BranchKind::kBrOnCastFail);
    const ValueType taken_t = on_fail ? diff : dst_imm;
    const ValueType fall_t = on_fail ? dst_imm : diff;
    std::vector<uint8_t> bt;
    if (!EncodeValueType(taken_t, &bt)) {
      return;
    }
    BrOnCastInstruction br{on_fail ? wasm::kOpBrOnCastFail : wasm::kOpBrOnCast,
                           0, src_imm, dst_imm};
    std::vector<uint8_t> br_bytes;
    if (!EncodeBrOnCastInstruction(br, &br_bytes)) {
      return;
    }
    AppendOp(wasm::kOpBlock, code);
    code->insert(code->end(), bt.begin(), bt.end());
    EmitLocalGet(src_idx, code);
    code->insert(code->end(), br_bytes.begin(), br_bytes.end());
    EmitConsumeRef(fctx, fall_t, depth, code);
    EmitFallbackOrExit(fctx, taken_t, code);
    AppendEnd(code);
    EmitConsumeRef(fctx, taken_t, depth, code);
  }

  void EmitCastDescEqStmt(FuncCtx& fctx, int depth,
                          std::vector<uint8_t>* code) {
    if (!use_descriptors || fctx.ref_locals.empty() || struct_types.empty()) {
      return;
    }
    const uint32_t ti = rng.Pick(struct_types);
    const TypeMeta* m = FindMeta(ti);
    if (m == nullptr || m->descriptor_index == kNoType) {
      return;
    }
    const bool exact_imm = rng.Chance(kExactCastChance());
    const ValueType desc_req = ValueType::IndexedRef(
        m->descriptor_index, /*is_nullable=*/true, exact_imm);
    const std::vector<uint32_t> desc_srcs = CompatibleSrcLocals(fctx, desc_req);
    if (desc_srcs.empty()) {
      return;
    }
    const bool null_res = rng.Coin();
    const ValueType target = ValueType::IndexedRef(ti, null_res, exact_imm);
    std::vector<uint8_t> ht;
    if (!EncodeHeapType(target, &ht)) {
      return;
    }
    EmitLocalGet(rng.Pick(fctx.ref_locals), code);
    EmitLocalGet(rng.Pick(desc_srcs), code);
    AppendOp(null_res ? wasm::kOpRefCastDescEqNull : wasm::kOpRefCastDescEq,
             code);
    code->insert(code->end(), ht.begin(), ht.end());
    EmitConsumeRef(fctx, target, depth, code);
  }

  void EmitStmt(FuncCtx& fctx, int depth, int loop_depth,
                std::vector<uint8_t>* code) {
    if (fctx.ref_locals.empty()) {
      return;
    }
    const int max_loop_depth = std::max(0, kMaxLoopDepth.AsInt());
    enum class StmtKind : uint8_t {
      kAssignRef,
      kCastAndUse,
      kTestAndUse,
      kRefBranch,
      kStructSet,
      kSelectRef,
      kDiamondIf,
      kLoop,
      kCastDescEq,
      kRefEq,
      kNullAssert,
    };
    const double core_w = kCoreStmtWeight();
    const double aux_w = kAuxStmtWeight();
    std::vector<StmtKind> kinds;
    std::vector<double> weights;
    auto add = [&](StmtKind k, double w) {
      if (w > 0.0) {
        kinds.push_back(k);
        weights.push_back(w);
      }
    };
    add(StmtKind::kAssignRef, core_w);
    add(StmtKind::kCastAndUse, core_w);
    add(StmtKind::kTestAndUse, core_w);
    add(StmtKind::kRefBranch, core_w);
    add(StmtKind::kStructSet, aux_w);
    add(StmtKind::kSelectRef, aux_w);
    add(StmtKind::kDiamondIf, aux_w);
    add(StmtKind::kRefEq, aux_w);
    add(StmtKind::kNullAssert, aux_w);
    if (use_descriptors) {
      add(StmtKind::kCastDescEq, aux_w);
    }
    if (loop_depth < max_loop_depth &&
        static_cast<size_t>(loop_depth) < fctx.loop_counters.size()) {
      add(StmtKind::kLoop, core_w);
    }
    if (kinds.empty()) {
      return;
    }

    switch (kinds[rng.Weighted(weights)]) {
      case StmtKind::kAssignRef: {
        const uint32_t dst = rng.Pick(fctx.ref_locals);
        if (EmitRefValue(fctx, fctx.all_locals[dst], code, /*avoid=*/dst)) {
          EmitLocalSet(dst, code);
          fctx.hot_ref = dst;
        }
        return;
      }
      case StmtKind::kCastAndUse: {
        const uint32_t src = PickRefLocal(fctx);
        const ValueType target = PickCastTarget(fctx.all_locals[src]);
        std::vector<uint8_t> ht;
        if (!EncodeHeapType(target, &ht)) {
          return;
        }
        EmitLocalGet(src, code);
        AppendOp(target.nullable ? wasm::kOpRefCastNull : wasm::kOpRefCast,
                 code);
        code->insert(code->end(), ht.begin(), ht.end());
        EmitConsumeRef(fctx, target, std::max(1, depth), code);
        return;
      }
      case StmtKind::kTestAndUse: {
        const uint32_t src = PickRefLocal(fctx);
        const ValueType st = fctx.all_locals[src];
        if (st.IsIndexedRef()) {
          const TypeMeta* m = FindMeta(st.type_index);
          if (use_descriptors && m != nullptr &&
              m->descriptor_index != kNoType && rng.Coin()) {
            EmitLocalGet(src, code);
            AppendOp(wasm::kOpRefGetDesc, code);
            EncodeU32Leb(st.type_index, code);
            const ValueType dt = ValueType::IndexedRef(
                m->descriptor_index, /*is_nullable=*/false, st.exact);
            EmitConsumeRef(fctx, dt, std::max(1, depth), code);
            return;
          }
        }
        EmitLocalGet(src, code);
        if (rng.Coin()) {
          const ValueType target = PickCastTarget(st);
          std::vector<uint8_t> ht;
          if (!EncodeHeapType(target, &ht)) {
            AppendOp(wasm::kOpDrop, code);
            return;
          }
          AppendOp(target.nullable ? wasm::kOpRefTestNull : wasm::kOpRefTest,
                   code);
          code->insert(code->end(), ht.begin(), ht.end());
        } else {
          AppendOp(wasm::kOpRefIsNull, code);
        }
        EmitConsumeI32(fctx, depth, code);
        return;
      }
      case StmtKind::kRefBranch:
        EmitRefBranchStmt(fctx, std::max(1, depth), code);
        return;
      case StmtKind::kStructSet: {
        std::vector<uint32_t> cands;
        for (uint32_t idx : fctx.ref_locals) {
          const ValueType lt = fctx.all_locals[idx];
          const TypeMeta* m =
              lt.IsIndexedRef() ? FindMeta(lt.type_index) : nullptr;
          if (m != nullptr && m->kind == TypeMeta::Kind::kStruct &&
              !m->fields.empty() && m->fields[0].mut &&
              m->fields[0].type == ValueType::I32()) {
            cands.push_back(idx);
          }
        }
        if (cands.empty()) {
          return;
        }
        const uint32_t idx = rng.Pick(cands);
        const uint32_t ti = fctx.all_locals[idx].type_index;
        EmitLocalGet(idx, code);
        EmitLocalGet(fctx.acc_local, code);
        AppendOp(wasm::kOpStructSet, code);
        EncodeU32Leb(ti, code);
        EncodeU32Leb(0, code);
        return;
      }
      case StmtKind::kSelectRef: {
        const uint32_t dst = rng.Pick(fctx.ref_locals);
        const ValueType dt = fctx.all_locals[dst];
        std::vector<uint8_t> vt;
        if (!EncodeValueType(dt, &vt)) {
          return;
        }
        const size_t saved = code->size();
        if (!EmitRefValue(fctx, dt, code) || !EmitRefValue(fctx, dt, code)) {
          code->resize(saved);
          return;
        }
        EmitLocalGet(fctx.acc_local, code);
        AppendOp(wasm::kOpSelectWithType, code);
        EncodeU32Leb(1, code);
        code->insert(code->end(), vt.begin(), vt.end());
        EmitLocalSet(dst, code);
        return;
      }
      case StmtKind::kDiamondIf: {
        const uint32_t dst = rng.Pick(fctx.ref_locals);
        const ValueType dt = fctx.all_locals[dst];
        std::vector<uint8_t> bt;
        if (!EncodeValueType(dt, &bt)) {
          return;
        }
        const size_t saved = code->size();
        const uint32_t cond_ref = rng.Pick(fctx.ref_locals);
        EmitLocalGet(cond_ref, code);
        AppendOp(wasm::kOpRefIsNull, code);
        AppendOp(wasm::kOpIf, code);
        code->insert(code->end(), bt.begin(), bt.end());
        if (!EmitRefValue(fctx, dt, code)) {
          code->resize(saved);
          return;
        }
        AppendOp(wasm::kOpElse, code);
        if (!EmitRefValue(fctx, dt, code)) {
          code->resize(saved);
          return;
        }
        AppendEnd(code);
        EmitLocalSet(dst, code);
        return;
      }
      case StmtKind::kLoop: {
        const uint32_t ctr =
            fctx.loop_counters[static_cast<size_t>(loop_depth)];
        const int max_iters = std::max(2, kMaxLoopIters.AsInt());
        const int32_t iters = static_cast<int32_t>(rng.Range(2, max_iters));
        const bool count_down = rng.Coin();
        if (count_down && fctx.i32_param != kNoType && rng.Coin()) {
          EmitLocalGet(fctx.i32_param, code);
          AppendI32Const(static_cast<int32_t>(max_iters), code);
          AppendOp(wasm::kOpI32RemU, code);
          AppendI32Const(1, code);
          AppendOp(wasm::kOpI32Add, code);
        } else {
          AppendI32Const(count_down ? iters : 0, code);
        }
        EmitLocalSet(ctr, code);
        AppendOp(wasm::kOpLoop, code);
        code->push_back(kVoidBlockType);
        const int max_body = std::max(1, kMaxLoopStmts.AsInt());
        const int min_body = std::min(2, max_body);
        const uint32_t body_n =
            static_cast<uint32_t>(rng.Range(min_body, max_body));
        for (uint32_t s = 0; s < body_n; ++s) {
          EmitStmt(fctx, std::max(1, depth - 1), loop_depth + 1, code);
        }
        EmitLocalGet(ctr, code);
        AppendI32Const(1, code);
        if (count_down) {
          AppendOp(wasm::kOpI32Sub, code);
          EmitLocalTee(ctr, code);
        } else {
          AppendOp(wasm::kOpI32Add, code);
          EmitLocalTee(ctr, code);
          AppendI32Const(iters, code);
          AppendOp(wasm::kOpI32LtU, code);
        }
        AppendOp(wasm::kOpBrIf, code);
        EncodeU32Leb(0, code);
        AppendEnd(code);
        return;
      }
      case StmtKind::kCastDescEq:
        EmitCastDescEqStmt(fctx, std::max(1, depth), code);
        return;
      case StmtKind::kRefEq: {
        const std::vector<uint32_t> eqs = CompatibleSrcLocals(
            fctx, ValueType::AbstractRef(ValueTypeKind::kEqRef, true));
        if (eqs.empty()) {
          return;
        }
        EmitLocalGet(rng.Pick(eqs), code);
        EmitLocalGet(rng.Pick(eqs), code);
        AppendOp(wasm::kOpRefEq, code);
        EmitConsumeI32(fctx, depth - 1, code);
        return;
      }
      case StmtKind::kNullAssert: {
        const uint32_t src = rng.Pick(fctx.ref_locals);
        const ValueType st = fctx.all_locals[src];
        EmitLocalGet(src, code);
        if (rng.Coin()) {
          AppendOp(wasm::kOpRefAsNonNull, code);
          ValueType nn = st;
          nn.nullable = false;
          EmitConsumeRef(fctx, nn, std::max(1, depth), code);
        } else {
          std::vector<uint8_t> ht;
          const ValueType none_t =
              ValueType::AbstractRef(ValueTypeKind::kNoneRef, true);
          if (EncodeHeapType(none_t, &ht)) {
            AppendOp(wasm::kOpRefCastNull, code);
            code->insert(code->end(), ht.begin(), ht.end());
          }
          AppendOp(wasm::kOpDrop, code);
        }
        return;
      }
    }
  }

  FuncSpec BuildBodyFunc(uint32_t fn_num) {
    FuncSpec spec;
    spec.name = "f" + std::to_string(fn_num);
    FuncCtx fctx;
    if (rng.Coin()) {
      fctx.i32_param = static_cast<uint32_t>(spec.params.size());
      spec.params.push_back(ValueType::I32());
      fctx.all_locals.push_back(ValueType::I32());
    }
    const int n_ref_params =
        static_cast<int>(rng.Range(1, std::max(1, kMaxRefParams.AsInt())));
    for (int i = 0; i < n_ref_params; ++i) {
      const ValueType pt =
          PickRandomRefType(/*allow_exact=*/false, /*allow_descriptor=*/false);
      fctx.ref_locals.push_back(static_cast<uint32_t>(fctx.all_locals.size()));
      spec.params.push_back(pt);
      fctx.all_locals.push_back(pt);
    }

    fctx.acc_local = static_cast<uint32_t>(fctx.all_locals.size());
    spec.locals.push_back(ValueType::I32());
    fctx.all_locals.push_back(ValueType::I32());

    const int max_loop_depth = std::max(0, kMaxLoopDepth.AsInt());
    for (int i = 0; i < max_loop_depth; ++i) {
      fctx.loop_counters.push_back(
          static_cast<uint32_t>(fctx.all_locals.size()));
      spec.locals.push_back(ValueType::I32());
      fctx.all_locals.push_back(ValueType::I32());
    }

    const int n_ref_locals =
        static_cast<int>(rng.Range(1, std::max(1, kMaxRefLocals.AsInt())));
    for (int i = 0; i < n_ref_locals; ++i) {
      const ValueType lt = PickRandomRefType(
          /*allow_exact=*/true, /*allow_descriptor=*/use_descriptors);
      const uint32_t idx = static_cast<uint32_t>(fctx.all_locals.size());
      spec.locals.push_back(lt);
      fctx.all_locals.push_back(lt);
      if (!lt.nullable) {
        EmitDefaultStruct(lt.type_index, &spec.code);
        EmitLocalSet(idx, &spec.code);
      }
      fctx.ref_locals.push_back(idx);
    }

    if (!fctx.ref_locals.empty()) {
      fctx.hot_ref = fctx.ref_locals.front();
    }
    const int max_s = std::max(1, kMaxStmts.AsInt());
    const int n_stmts = static_cast<int>(rng.Range(std::min(2, max_s), max_s));
    for (int i = 0; i < n_stmts; ++i) {
      EmitStmt(fctx, /*depth=*/2, /*loop_depth=*/0, &spec.code);
    }
    bool emitted_result = false;
    if (use_descriptors && rng.Coin()) {
      for (uint32_t idx : fctx.ref_locals) {
        const ValueType lt = fctx.all_locals[idx];
        const TypeMeta* m =
            lt.IsIndexedRef() ? FindMeta(lt.type_index) : nullptr;
        if (m != nullptr && m->describes_index != kNoType) {
          EmitLocalGet(idx, &spec.code);
          AppendOp(wasm::kOpStructGet, &spec.code);
          EncodeU32Leb(lt.type_index, &spec.code);
          EncodeU32Leb(0, &spec.code);
          EmitLocalGet(fctx.acc_local, &spec.code);
          AppendOp(wasm::kOpI32Add, &spec.code);
          emitted_result = true;
          break;
        }
      }
    }
    if (!emitted_result) {
      EmitLocalGet(fctx.acc_local, &spec.code);
    }
    AppendEnd(&spec.code);
    spec.sig_index = AddFuncSig(spec.params, {ValueType::I32()});
    return spec;
  }

  ModulePlan Build() {
    BuildTypes();
    has_import = rng.Chance(kImportChance());
    if (has_import) {
      import_sig_index = AddFuncSig({ValueType::I32()}, {});
      import_func_index = 0;
    }

    std::vector<FuncSpec> defs;
    for (size_t i = 0; i < struct_types.size(); ++i) {
      const uint32_t ti = struct_types[i];
      FuncSpec ctor;
      ctor.name = "c" + std::to_string(i);
      ctor.sig_index = AddFuncSig({}, {ValueType::IndexedRef(ti, false)});
      EmitDefaultStruct(ti, &ctor.code);
      AppendEnd(&ctor.code);
      defs.push_back(std::move(ctor));
    }
    const uint32_t num_ctors = static_cast<uint32_t>(struct_types.size());
    const uint32_t num_fns =
        static_cast<uint32_t>(rng.Range(1, std::max(1, kMaxFunctions.AsInt())));
    for (uint32_t i = 0; i < num_fns; ++i) {
      defs.push_back(BuildBodyFunc(i));
    }

    ModulePlan plan;
    plan.has_import = has_import;
    plan.num_constructors = num_ctors;
    plan.ctor_struct_types = struct_types;
    plan.super_by_type.assign(next_type_index, kNoType);
    for (const TypeMeta& m : metas) {
      plan.super_by_type[m.type_index] = m.super_index;
    }

    plan.bytes.assign(wasm::kWasmModuleHeaderBytes.begin(),
                      wasm::kWasmModuleHeaderBytes.end());
    AppendCountedSection(wasm::kSectionType, type_entry_count,
                         type_section_body, &plan.bytes);
    if (has_import) {
      std::vector<uint8_t> imp;
      EncodeUtf8Name("m", &imp);
      EncodeUtf8Name("f", &imp);
      imp.push_back(wasm::kExternalFunction);
      EncodeU32Leb(import_sig_index, &imp);
      AppendCountedSection(wasm::kSectionImport, 1, imp, &plan.bytes);
    }

    std::vector<uint8_t> fn_sec;
    std::vector<uint8_t> exp_sec;
    std::vector<uint8_t> code_sec;
    const uint32_t base_fn = has_import ? 1u : 0u;
    for (size_t i = 0; i < defs.size(); ++i) {
      EncodeU32Leb(defs[i].sig_index, &fn_sec);
      EncodeExportEntry(defs[i].name, wasm::kExternalFunction,
                        base_fn + static_cast<uint32_t>(i), &exp_sec);
      EncodeCodeEntry(defs[i].locals, defs[i].code, &code_sec);
      if (i >= num_ctors) {
        plan.exports.emplace_back(defs[i].name, defs[i].params);
      }
    }
    const uint32_t def_count = static_cast<uint32_t>(defs.size());
    AppendCountedSection(wasm::kSectionFunction, def_count, fn_sec,
                         &plan.bytes);
    AppendCountedSection(wasm::kSectionExport, def_count, exp_sec, &plan.bytes);
    AppendCountedSection(wasm::kSectionCode, def_count, code_sec, &plan.bytes);
    return plan;
  }
};

Statement* Guarded(GenContext& ctx, std::vector<Statement*> body) {
  return mk::Try(ctx.tree(), std::move(body), ctx.builder.FreshName("e"), {});
}

bool IsStructSubtype(const std::vector<uint32_t>& super_by_type, uint32_t sub,
                     uint32_t sup) {
  uint32_t cur = sub;
  for (size_t step = 0; step <= super_by_type.size() && cur != kNoType;
       ++step) {
    if (cur == sup) {
      return true;
    }
    cur = (cur < super_by_type.size()) ? super_by_type[cur] : kNoType;
  }
  return false;
}

Expression* MakeJsArg(GenContext& ctx, const ModulePlan& plan,
                      const std::vector<std::string_view>& obj_vars,
                      ValueType pt) {
  Tree* t = ctx.tree();
  Random& r = ctx.rng();
  if (pt == ValueType::I32()) {
    return mk::Num(t, static_cast<double>(r.Range(1, 16)));
  }
  std::vector<std::string_view> matching;
  for (size_t i = 0; i < obj_vars.size(); ++i) {
    const uint32_t ti = plan.ctor_struct_types[i];
    if (pt.kind == ValueTypeKind::kAnyRef || pt.kind == ValueTypeKind::kEqRef ||
        pt.kind == ValueTypeKind::kStructRef ||
        (pt.IsIndexedRef() &&
         IsStructSubtype(plan.super_by_type, ti, pt.type_index))) {
      matching.push_back(obj_vars[i]);
    }
  }
  if (pt.nullable && r.Chance(kNullArgChance())) {
    return mk::Null(t);
  }
  if (pt.kind == ValueTypeKind::kAnyRef && r.Coin()) {
    return mk::Num(t, static_cast<double>(r.Range(0, 8)));
  }
  if (!matching.empty()) {
    return mk::Id(t, r.Pick(matching));
  }
  return mk::Null(t);
}

}  // namespace

std::vector<uint8_t> BuildRandomWasmGcTypeFlowModule(Random& rng) {
  ModuleBuilder builder(rng);
  return builder.Build().bytes;
}

bool GenWasmGcTypeFlow(GenContext& ctx, CodeGen& cg,
                       std::vector<Statement*>* out) {
  Random& r = ctx.rng();
  ModuleBuilder builder(r);
  ModulePlan plan = builder.Build();
  Tree* t = ctx.tree();

  const std::string_view bytes_name = ctx.builder.FreshName("wbytes");
  out->push_back(mk::Const(t, bytes_name,
                           mk::New(t, mk::Id(t, "Uint8Array"),
                                   {mk::WasmBytes(t, std::move(plan.bytes))})));
  ctx.Declare(bytes_name, JsType::kObject, true);

  const std::string_view exp_name = ctx.builder.FreshName("wexp");
  out->push_back(mk::Let(t, exp_name, mk::Object(t, {})));
  ctx.Declare(exp_name, JsType::kObject, false);

  std::vector<fast::Node*> imp_props;
  if (plan.has_import) {
    Expression* inner = mk::Object(t, {mk::Prop(t, "f", mk::Arrow(t, {}, {}))});
    imp_props.push_back(mk::Prop(t, "m", inner));
  }
  const std::string_view mod_name = ctx.builder.FreshName("wmod");
  const std::string_view inst_name = ctx.builder.FreshName("winst");
  out->push_back(Guarded(
      ctx,
      {mk::Const(t, mod_name,
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                         {mk::Id(t, bytes_name)})),
       mk::Const(
           t, inst_name,
           mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                   {mk::Id(t, mod_name), mk::Object(t, std::move(imp_props))})),
       mk::ExprStmt(
           t, mk::Assign(t, mk::Id(t, exp_name),
                         mk::Member(t, mk::Id(t, inst_name), "exports")))}));

  std::vector<std::string_view> obj_vars;
  obj_vars.reserve(plan.num_constructors);
  for (uint32_t i = 0; i < plan.num_constructors; ++i) {
    const std::string_view v = ctx.builder.FreshName("wobj");
    const std::string cname = "c" + std::to_string(i);
    out->push_back(mk::Let(t, v, mk::Null(t)));
    ctx.Declare(v, JsType::kObject, false);
    out->push_back(Guarded(
        ctx,
        {mk::ExprStmt(
            t, mk::Assign(t, mk::Id(t, v),
                          mk::Call(t, mk::Member(t, mk::Id(t, exp_name), cname),
                                   {})))}));
    obj_vars.push_back(v);
  }

  const int max_calls = std::max(1, kMaxCallsPerFunc.AsInt());
  for (const auto& [fname, params] : plan.exports) {
    const std::string_view fn_var = ctx.builder.FreshName("wfn");
    out->push_back(
        mk::Const(t, fn_var, mk::Member(t, mk::Id(t, exp_name), fname)));
    ctx.Declare(fn_var, JsType::kFunction, true);
    std::vector<Statement*> calls;
    const int n_calls = static_cast<int>(r.Range(1, max_calls));
    for (int c = 0; c < n_calls; ++c) {
      std::vector<Expression*> args;
      args.reserve(params.size());
      for (const ValueType& pt : params) {
        args.push_back(MakeJsArg(ctx, plan, obj_vars, pt));
      }
      calls.push_back(Guarded(
          ctx,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_var), std::move(args)))}));
    }
    if (ctx.natives && r.Chance(kTierUpChance())) {
      calls.push_back(Guarded(ctx, {cg.Stmt(mk::Native(t, "WasmTierUpFunction",
                                                       {mk::Id(t, fn_var)}))}));
      std::vector<Expression*> args;
      for (const ValueType& pt : params) {
        args.push_back(MakeJsArg(ctx, plan, obj_vars, pt));
      }
      calls.push_back(Guarded(
          ctx,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_var), std::move(args)))}));
    } else if (ctx.natives && r.Chance(kInlineWrapperChance())) {
      const std::string_view wrap = ctx.builder.FreshName("wwrap");
      std::vector<std::string_view> pnames;
      std::vector<Expression*> call_args;
      for (size_t pi = 0; pi < params.size(); ++pi) {
        const std::string_view pn = ctx.builder.FreshName("a");
        pnames.push_back(pn);
        call_args.push_back(mk::Id(t, pn));
      }
      calls.push_back(mk::Const(
          t, wrap,
          mk::ArrowExpr(t, std::move(pnames),
                        mk::Call(t, mk::Id(t, fn_var), std::move(call_args)))));
      calls.push_back(cg.Stmt(
          mk::Native(t, "PrepareFunctionForOptimization", {mk::Id(t, wrap)})));
      for (int c = 0; c < 2; ++c) {
        std::vector<Expression*> args;
        for (const ValueType& pt : params) {
          args.push_back(MakeJsArg(ctx, plan, obj_vars, pt));
        }
        calls.push_back(Guarded(
            ctx,
            {mk::ExprStmt(t, mk::Call(t, mk::Id(t, wrap), std::move(args)))}));
      }
      calls.push_back(cg.Stmt(
          mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, wrap)})));
      std::vector<Expression*> args;
      for (const ValueType& pt : params) {
        args.push_back(MakeJsArg(ctx, plan, obj_vars, pt));
      }
      calls.push_back(Guarded(
          ctx,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, wrap), std::move(args)))}));
    }
    Expression* is_fn =
        mk::Binary(t, BinaryOp::kStrictEq,
                   mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, fn_var)),
                   mk::Str(t, "function"));
    out->push_back(mk::If(t, is_fn, mk::Block(t, std::move(calls))));
  }
  return true;
}

}  // namespace redline
