// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_module_edit.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

// Builds a minimal module with no table, no memory, no tag, one non-final
// struct, one non-final array, one immutable imported global and one function.
// Types:
//   type 0: sub () (struct (mut i32)).
//   type 1: sub () (array (mut i32)).
//   type 2: sub () (func (i32) -> (i32)).
// Import: global #0 `m.g0` (const i32).
// Defined function #0: type 2, returns param 0.
// Export: `f0` -> func #0.
std::vector<uint8_t> BuildModuleEditSeed() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();

  AppendWasmSection(&mod, 1,
                    {0x03,
                     // type 0: sub () (struct (mut i32))
                     0x50, 0x00, 0x5f, 0x01, 0x7f, 0x01,
                     // type 1: sub () (array (mut i32))
                     0x50, 0x00, 0x5e, 0x7f, 0x01,
                     // type 2: sub () (func (i32) -> (i32))
                     0x50, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f});

  // Import section: 1 immutable i32 global `m.g0`.
  AppendWasmSection(&mod, 2,
                    {0x01, 0x01, 'm', 0x02, 'g', '0', 0x03, 0x7f, 0x00});

  // Function section: func #0 uses type 2.
  AppendWasmSection(&mod, 3, {0x01, 0x02});

  // Export section: export func #0 as `f0`.
  AppendWasmSection(&mod, 7, {0x01, 0x02, 'f', '0', 0x00, 0x00});

  // Code section: func #0 is `local.get 0, end`.
  AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x20, 0x00, 0x0b});

  // Trailing custom section to check preservation.
  AppendWasmSection(&mod, 0, {0x03, 't', 'a', 'g', 0x42});
  return mod;
}

void CheckGapEdits(Checker* checker) {
  TunableRegistry& reg = TunableRegistry::Instance();
  reg.Reset();
  bool def_zero = true;
  for (const char* tname :
       {"mutators.WasmModuleEdit.custom_section_weight",
        "mutators.WasmModuleEdit.stringref_weight",
        "mutators.WasmModuleEdit.subtype_gap_weight",
        "mutators.WasmModuleEdit.table_memory_start_weight"}) {
    const Tunable* tun = reg.Find(tname);
    if (tun == nullptr || tun->default_value() != 0.0) {
      def_zero = false;
    }
  }

  auto mutators = MutatorSet::CreateDefault();
  auto generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();
  Mutator* mut = mutators->Find("WasmModuleEdit");
  const std::vector<uint8_t> mod = BuildModuleEditSeed();
  auto a0 = wasm::AnalyzeModule(mod);
  wasm::ModuleEditPlan setup;
  setup.appends.push_back(
      wasm::VectorSectionAppend{wasm::kSectionTable, 1, {0x70, 0x00, 0x04}});
  setup.appends.push_back(
      wasm::VectorSectionAppend{wasm::kSectionMemory, 1, {0x00, 0x01}});
  std::vector<uint8_t> rich_mod;
  bool ok = def_zero && mut != nullptr && a0 != nullptr &&
            wasm::ApplyModuleSectionEdits(mod, *a0, setup, &rich_mod);
  auto prog = ok ? WrapWasmBytesProgram(rich_mod) : nullptr;
  ok = ok && prog != nullptr;

  bool seen_bh = false;
  bool seen_name = false;
  bool seen_debug = false;
  bool seen_str = false;
  bool seen_sub = false;
  bool seen_eh = false;
  bool seen_gc = false;
  bool seen_table = false;
  bool seen_mem = false;
  bool seen_start = false;
  bool seen_rm_start = false;
  std::string err;

  auto has_start_section = [](const wasm::ModuleAnalysis& a) {
    return std::ranges::any_of(a.sections, [](const wasm::SectionInfo& s) {
      return s.id == wasm::kSectionStart;
    });
  };
  auto run_mode = [&](const char* only_weight, int steps, int seed_base,
                      const Program& target_prog) {
    auto target_tree = target_prog.CopyTree();
    auto target_lit = FindFirstWasmLiteral(target_tree.get());
    auto base_a = target_lit != nullptr ? wasm::AnalyzeModule(target_lit->bytes)
                                        : nullptr;
    reg.Reset();
    for (const char* w :
         {"mutators.WasmModuleEdit.custom_section_weight",
          "mutators.WasmModuleEdit.stringref_weight",
          "mutators.WasmModuleEdit.subtype_gap_weight",
          "mutators.WasmModuleEdit.table_memory_start_weight"}) {
      ok = ok && reg.Set(w, 0.0, &err);
    }
    ok = ok && reg.Set(only_weight, 10.0, &err);
    for (int i = 0; i < steps && ok; ++i) {
      Random rng(static_cast<uint64_t>(seed_base + i));
      std::string detail;
      auto out = ApplyMutation(*mut, target_prog, nullptr, rng, env,
                               *generators, 1, &detail);
      if (out == nullptr) {
        continue;
      }
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      auto analyzed =
          lit != nullptr ? wasm::AnalyzeModule(lit->bytes, &err) : nullptr;
      if (analyzed == nullptr) {
        ok = false;
        break;
      }
      if (detail.find("branch_hints") != std::string::npos &&
          std::ranges::find(analyzed->custom_section_names,
                            "metadata.code.branch_hint") !=
              analyzed->custom_section_names.end()) {
        seen_bh = true;
      }
      if (detail.find("add-custom name") != std::string::npos &&
          std::ranges::find(analyzed->custom_section_names, "name") !=
              analyzed->custom_section_names.end()) {
        seen_name = true;
      }
      if (detail.find("add-custom debug") != std::string::npos) {
        seen_debug = true;
      }
      if (detail.find("add-stringref") != std::string::npos &&
          analyzed->num_stringref_literals > 0) {
        seen_str = true;
      }
      if (detail.find("add-subtype-variance") != std::string::npos) {
        seen_sub = true;
      }
      if (detail.find("add-legacy-eh-rethrow-delegate") != std::string::npos) {
        seen_eh = true;
      }
      if (detail.find("add-constexpr-gc-seg-numeric") != std::string::npos) {
        seen_gc = true;
      }
      if (detail.find("add-table") != std::string::npos && base_a != nullptr &&
          analyzed->num_tables == base_a->num_tables + 1) {
        seen_table = true;
      }
      if (detail.find("add-memory") != std::string::npos && base_a != nullptr &&
          analyzed->num_memories == base_a->num_memories + 1) {
        seen_mem = true;
      }
      if (detail.find("set-start") != std::string::npos &&
          has_start_section(*analyzed)) {
        seen_start = true;
      }
      if (detail.find("remove-start") != std::string::npos &&
          !has_start_section(*analyzed)) {
        seen_rm_start = true;
      }
    }
  };

  if (ok) {
    run_mode("mutators.WasmModuleEdit.custom_section_weight", 25, 41000, *prog);
    run_mode("mutators.WasmModuleEdit.stringref_weight", 15, 42000, *prog);
    run_mode("mutators.WasmModuleEdit.subtype_gap_weight", 30, 43000, *prog);
    run_mode("mutators.WasmModuleEdit.table_memory_start_weight", 30, 43500,
             *prog);
  }
  // Build a module with a `start` section so `remove-start` also executes.
  std::vector<uint8_t> start_mod;
  auto a_rich_st = ok ? wasm::AnalyzeModule(rich_mod, &err) : nullptr;
  wasm::ModuleEditPlan st_setup;
  st_setup.appends.push_back(
      wasm::VectorSectionAppend{wasm::kSectionType, 1, {0x60, 0x00, 0x00}});
  if (a_rich_st != nullptr) {
    std::vector<uint8_t> f_ent;
    wasm::EncodeU32Leb(a_rich_st->num_types, &f_ent);
    st_setup.appends.push_back(
        wasm::VectorSectionAppend{wasm::kSectionFunction, 1, std::move(f_ent)});
    st_setup.appends.push_back(
        wasm::VectorSectionAppend{wasm::kSectionCode, 1, {0x02, 0x00, 0x0b}});
    st_setup.set_start_function = a_rich_st->num_functions;
  }
  ok = ok && a_rich_st != nullptr &&
       wasm::ApplyModuleSectionEdits(rich_mod, *a_rich_st, st_setup, &start_mod,
                                     &err);
  auto start_prog = ok ? WrapWasmBytesProgram(start_mod) : nullptr;
  if (ok && start_prog != nullptr) {
    run_mode("mutators.WasmModuleEdit.table_memory_start_weight", 40, 43700,
             *start_prog);
  }
  reg.Reset();

  const bool all_hit = ok && seen_bh && seen_name && seen_debug && seen_str &&
                       seen_sub && seen_eh && seen_gc && seen_table &&
                       seen_mem && seen_start && seen_rm_start;
  checker->Check(
      "WasmModuleEdit: weight-0 gap modes stay valid and cover all shapes",
      all_hit,
      err.empty()
          ? StringPrintf(
                "bh=%d nm=%d dbg=%d str=%d sub=%d eh=%d gc=%d tbl=%d mem=%d "
                "st=%d rmst=%d",
                seen_bh, seen_name, seen_debug, seen_str, seen_sub, seen_eh,
                seen_gc, seen_table, seen_mem, seen_start, seen_rm_start)
          : err);

  // Check that `ref.cast_desc_eq` encodes multi-byte `s33` heap types at
  // index >= 64.
  auto a_rich = wasm::AnalyzeModule(rich_mod, &err);
  std::vector<uint8_t> pad_types;
  for (int i = 0; i < 64; ++i) {
    pad_types.push_back(0x60);
    pad_types.push_back(0x00);
    pad_types.push_back(0x00);
  }
  wasm::ModuleEditPlan setup_64;
  setup_64.appends.push_back(
      wasm::VectorSectionAppend{wasm::kSectionType, 64, std::move(pad_types)});
  std::vector<uint8_t> mod_64;
  bool ok_64 =
      a_rich != nullptr &&
      wasm::ApplyModuleSectionEdits(rich_mod, *a_rich, setup_64, &mod_64, &err);
  auto prog_64 = ok_64 ? WrapWasmBytesProgram(mod_64) : nullptr;
  ok_64 = ok_64 && prog_64 != nullptr;
  bool seen_gc_64 = false;
  if (ok_64) {
    reg.Reset();
    for (const char* w :
         {"mutators.WasmModuleEdit.custom_section_weight",
          "mutators.WasmModuleEdit.stringref_weight",
          "mutators.WasmModuleEdit.table_memory_start_weight"}) {
      ok_64 = ok_64 && reg.Set(w, 0.0, &err);
    }
    ok_64 = ok_64 &&
            reg.Set("mutators.WasmModuleEdit.subtype_gap_weight", 10.0, &err);
    for (int i = 0; i < 20 && ok_64; ++i) {
      Random rng(static_cast<uint64_t>(44000 + i));
      std::string detail;
      auto out = ApplyMutation(*mut, *prog_64, nullptr, rng, env, *generators,
                               1, &detail);
      if (out == nullptr) {
        continue;
      }
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      auto analyzed =
          lit != nullptr ? wasm::AnalyzeModule(lit->bytes, &err) : nullptr;
      if (analyzed == nullptr || analyzed->num_types <= 64) {
        ok_64 = false;
        break;
      }
      if (detail.find("add-constexpr-gc-seg-numeric") != std::string::npos) {
        seen_gc_64 = true;
      }
    }
    reg.Reset();
  }
  checker->Check(
      "WasmModuleEdit: subtype_gap_weight validates s33 heap types at >= 64",
      ok_64 && seen_gc_64, err);

  // Zero edit weights must return no-op before calling AnalyzeModule.
  const std::vector<uint8_t> damaged_bytes = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x21, 0x01, 0x00,
  };
  auto damaged_prog = WrapWasmBytesProgram(damaged_bytes);
  bool zero_weight_ok =
      mut != nullptr && damaged_prog != nullptr &&
      reg.Set("mutators.WasmModuleEdit.custom_section_weight", 0.0, &err) &&
      reg.Set("mutators.WasmModuleEdit.stringref_weight", 0.0, &err) &&
      reg.Set("mutators.WasmModuleEdit.subtype_gap_weight", 0.0, &err) &&
      reg.Set("mutators.WasmModuleEdit.table_memory_start_weight", 0.0, &err);
  uint64_t zero_fail_delta = 0;
  if (zero_weight_ok) {
    const wasm::TypingStats before = wasm::TypingManager::Instance().Stats();
    Random zrng(51001);
    std::string zdetail;
    auto out = ApplyMutation(*mut, *damaged_prog, nullptr, zrng, env,
                             *generators, 1, &zdetail);
    const wasm::TypingStats after = wasm::TypingManager::Instance().Stats();
    zero_fail_delta = after.failures - before.failures;
    zero_weight_ok = out == nullptr && zero_fail_delta == 0;
  }
  reg.Reset();
  checker->Check(
      "WasmModuleEdit: zero edit weights skip AnalyzeModule", zero_weight_ok,
      StringPrintf("ok=%d dfail=%llu", zero_weight_ok ? 1 : 0,
                   static_cast<unsigned long long>(zero_fail_delta)));

  // Check standalone `set_start_function` (insert, replace, conflict).
  bool start_api_ok = ok && !start_mod.empty();
  std::string start_err;
  if (start_api_ok) {
    auto a_with = wasm::AnalyzeModule(start_mod, &start_err);
    wasm::ModuleEditPlan rm_plan;
    rm_plan.removals.push_back(wasm::kSectionStart);
    std::vector<uint8_t> no_start;
    start_api_ok = a_with != nullptr && has_start_section(*a_with) &&
                   wasm::ApplyModuleSectionEdits(start_mod, *a_with, rm_plan,
                                                 &no_start, &start_err);
    if (start_api_ok) {
      auto a_without = wasm::AnalyzeModule(no_start, &start_err);
      wasm::ModuleEditPlan ins_plan;
      ins_plan.set_start_function = a_rich_st->num_functions;
      std::vector<uint8_t> reinserted;
      std::vector<uint8_t> replaced;
      std::vector<uint8_t> conflict;
      wasm::ModuleEditPlan bad_plan;
      bad_plan.set_start_function = a_rich_st->num_functions;
      bad_plan.removals.push_back(wasm::kSectionStart);
      std::string conflict_err;
      start_api_ok =
          a_without != nullptr && !has_start_section(*a_without) &&
          wasm::ApplyModuleSectionEdits(no_start, *a_without, ins_plan,
                                        &reinserted, &start_err) &&
          wasm::ApplyModuleSectionEdits(start_mod, *a_with, ins_plan, &replaced,
                                        &start_err) &&
          !wasm::ApplyModuleSectionEdits(start_mod, *a_with, bad_plan,
                                         &conflict, &conflict_err);
      auto a_re =
          start_api_ok ? wasm::AnalyzeModule(reinserted, &start_err) : nullptr;
      auto a_rep =
          start_api_ok ? wasm::AnalyzeModule(replaced, &start_err) : nullptr;
      start_api_ok = start_api_ok && a_re != nullptr &&
                     has_start_section(*a_re) && a_rep != nullptr &&
                     has_start_section(*a_rep) && !conflict_err.empty();
    }
  }
  checker->Check("WasmModuleEdit: standalone set_start_function works",
                 start_api_ok, start_err);

  // Check default-0 neutrality and emission of the 4 optional `WasmModule`
  // tunables.
  reg.Reset();
  const char* const kOptTunables[] = {
      "generators.WasmModule.stringref_probability",
      "generators.WasmModule.noexnref_probability",
      "generators.WasmModule.elem_drop_probability",
      "generators.WasmModule.unreachable_probability",
  };
  bool opt_def_zero = true;
  for (const char* tname : kOptTunables) {
    const Tunable* tun = reg.Find(tname);
    if (tun == nullptr || tun->default_value() != 0.0) {
      opt_def_zero = false;
    }
  }
  Generator* wm = generators->Find("WasmModule");
  auto gen_bytes = [&](uint64_t seed) -> std::string {
    if (wm == nullptr) {
      return "";
    }
    Random r(seed);
    fast::Tree t;
    t.set_root(t.New<fast::Program>());
    Builder b(&t, &r, &env);
    GenContext ctx(b, *generators, env);
    std::vector<fast::Statement*> stmts;
    if (!wm->Generate(ctx, &stmts) || stmts.empty()) {
      return "";
    }
    auto* root = t.root()->Cast<fast::Program>();
    root->body.insert(root->body.end(), stmts.begin(), stmts.end());
    return fast::Print(root);
  };
  const std::string def_src = gen_bytes(12345);
  bool opt_set_ok = opt_def_zero && wm != nullptr && !def_src.empty();
  for (const char* tname : kOptTunables) {
    opt_set_ok = opt_set_ok && reg.Set(tname, 0.0, &err);
  }
  const bool neutral = opt_set_ok && gen_bytes(12345) == def_src;
  for (const char* tname : kOptTunables) {
    opt_set_ok = opt_set_ok && reg.Set(tname, 0.5, &err);
  }
  bool all_valid = opt_set_ok;
  bool seen_str_sec = false;
  bool seen_noexn = false;
  bool seen_edrop = false;
  bool seen_unreach = false;
  for (int i = 0; i < 60 && all_valid; ++i) {
    Random r(61000 + static_cast<uint64_t>(i));
    fast::Tree t;
    t.set_root(t.New<fast::Program>());
    Builder b(&t, &r, &env);
    GenContext ctx(b, *generators, env);
    std::vector<fast::Statement*> stmts;
    if (!wm->Generate(ctx, &stmts)) {
      continue;
    }
    auto* root = t.root()->Cast<fast::Program>();
    root->body.insert(root->body.end(), stmts.begin(), stmts.end());
    fast::Walk(root, [&](fast::Node* n) {
      auto* lit = n->As<fast::WasmBytesLiteral>();
      if (lit == nullptr) {
        return true;
      }
      auto a = wasm::AnalyzeModule(lit->bytes, &err);
      if (a == nullptr) {
        all_valid = false;
        return false;
      }
      for (const auto& s : a->sections) {
        if (s.id == 14) {
          seen_str_sec = true;
        }
      }
      for (const auto& g : a->globals) {
        if (g.type.kind == wasm::ValueTypeKind::kNoExnRef) {
          seen_noexn = true;
        }
      }
      std::unordered_map<uint32_t, uint64_t> counts;
      if (wasm::CountModuleOpcodes(lit->bytes, &counts, nullptr)) {
        seen_edrop = seen_edrop || counts.contains(wasm::kOpElemDrop);
        seen_unreach = seen_unreach || counts.contains(wasm::kOpUnreachable);
      }
      return true;
    });
  }
  reg.Reset();
  checker->Check(
      "WasmModule: default-0 optional tunables stay neutral and emit valid "
      "modules",
      opt_def_zero && neutral && all_valid && seen_str_sec && seen_noexn &&
          seen_edrop && seen_unreach,
      StringPrintf("def0=%d neut=%d valid=%d str=%d noexn=%d edrop=%d unr=%d "
                   "%s",
                   opt_def_zero ? 1 : 0, neutral ? 1 : 0, all_valid ? 1 : 0,
                   seen_str_sec ? 1 : 0, seen_noexn ? 1 : 0, seen_edrop ? 1 : 0,
                   seen_unreach ? 1 : 0, err.c_str()));
}

}  // namespace

void RunWasmModuleEditChecks(Checker* checker) {
  std::string v8_err;
  if (!checker->Check("WasmModuleEdit: V8 initializes",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  CheckGapEdits(checker);
}

}  // namespace redline
