// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_v8_wasm_gen.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/fast/tree.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/v8_random_module.h"

namespace redline {

namespace {

constexpr uint64_t kSeedBase = 20261127;

std::vector<std::vector<uint8_t>> CollectWasmBytes(fast::Node* root) {
  std::vector<std::vector<uint8_t>> out;
  fast::Walk(root, [&](fast::Node* n) {
    if (auto* w = n->As<fast::WasmBytesLiteral>()) {
      out.push_back(w->bytes);
    }
    return true;
  });
  return out;
}

bool HasMixedEh(const wasm::ModuleAnalysis& analysis) {
  bool saw_legacy_try = false;
  bool saw_try_table = false;
  for (const wasm::FunctionAnalysis& fn : analysis.functions) {
    for (const wasm::InstructionRecord& inst : fn.instructions) {
      const std::string_view name(inst.opcode_name);
      if (name == "try") {
        saw_legacy_try = true;
      } else if (name == "try_table") {
        saw_try_table = true;
      }
    }
  }
  return saw_legacy_try && saw_try_table;
}

struct GeneratedProgram {
  std::string source;
  std::vector<std::vector<uint8_t>> modules;
};

bool GenerateOne(Generator* gen, const GeneratorSet& generators,
                 const Environment& env, uint64_t seed, bool allow_natives,
                 GeneratedProgram* out) {
  *out = GeneratedProgram{};
  Random rng(seed);
  auto tree = std::make_unique<fast::Tree>();
  tree->set_root(tree->New<fast::Program>());
  Builder builder(tree.get(), &rng, &env);
  GenContext ctx(builder, generators, env);
  ctx.natives = allow_natives;
  std::vector<fast::Statement*> stmts;
  ctx.out = &stmts;
  if (!gen->Generate(ctx, &stmts) || stmts.empty()) {
    return false;
  }
  auto* root = tree->root()->Cast<fast::Program>();
  root->body.insert(root->body.end(), stmts.begin(), stmts.end());
  out->modules = CollectWasmBytes(tree->root());
  out->source = fast::Print(tree->root());
  return true;
}

bool ApplyTunables(const std::vector<std::pair<const char*, double>>& pairs,
                   std::string* err) {
  TunableRegistry& reg = TunableRegistry::Instance();
  reg.Reset();
  for (const auto& [name, value] : pairs) {
    if (!reg.Set(name, value, err)) {
      return false;
    }
  }
  return true;
}

struct ModeCase {
  const char* label;
  std::optional<wasm::V8GenEntryPoint> expected_mode;
  std::vector<std::pair<const char*, double>> tunables;
  bool expect_builtins;
  bool expect_imports;
};

std::optional<std::string_view> PropKeyName(fast::Expression* key) {
  if (key == nullptr) {
    return std::nullopt;
  }
  if (const auto* id = key->As<fast::Identifier>()) {
    return id->name;
  }
  if (const auto* str = key->As<fast::StringLiteral>()) {
    return str->value;
  }
  return std::nullopt;
}

bool CheckImportObjectMatches(const fast::Node* root,
                              const wasm::ModuleAnalysis& analysis,
                              std::string* error) {
  std::map<std::string, std::set<std::string>> expected;
  for (const wasm::ImportInfo& imp : analysis.imports) {
    if (imp.builtin_kind == wasm::BuiltinImportKind::kNone) {
      expected[imp.module_name].insert(imp.field_name);
    }
  }
  if (expected.empty()) {
    return true;
  }
  std::map<std::string, std::set<std::string>> emitted;
  bool found_decl = false;
  fast::Walk(const_cast<fast::Node*>(root), [&](fast::Node* node) {
    const auto* decl = node->As<fast::VariableDeclarator>();
    if (decl == nullptr || decl->target == nullptr || decl->init == nullptr) {
      return true;
    }
    const auto* id = decl->target->As<fast::Identifier>();
    if (id == nullptr || id->name != "imports0") {
      return true;
    }
    found_decl = true;
    const auto* obj = decl->init->As<fast::ObjectExpression>();
    if (obj == nullptr) {
      return true;
    }
    for (fast::Node* mnode : obj->properties) {
      const auto* mprop = mnode->As<fast::Property>();
      const auto mod_name =
          mprop != nullptr ? PropKeyName(mprop->key) : std::nullopt;
      const auto* inner = mprop != nullptr && mprop->value != nullptr
                              ? mprop->value->As<fast::ObjectExpression>()
                              : nullptr;
      if (!mod_name.has_value() || inner == nullptr) {
        continue;
      }
      auto& fields = emitted[std::string(*mod_name)];
      for (fast::Node* fnode : inner->properties) {
        const auto* fprop = fnode->As<fast::Property>();
        const auto fname =
            fprop != nullptr ? PropKeyName(fprop->key) : std::nullopt;
        if (fname.has_value()) {
          fields.insert(std::string(*fname));
        }
      }
    }
    return false;
  });
  if (!found_decl) {
    *error = "missing imports0 declaration";
    return false;
  }
  if (emitted != expected) {
    *error = "imports0 does not match module non-builtin imports";
    return false;
  }
  return true;
}

bool HasFuncExportSig(const wasm::ModuleAnalysis& analysis,
                      std::string_view name,
                      std::initializer_list<wasm::ValueTypeKind> params,
                      std::initializer_list<wasm::ValueTypeKind> results) {
  for (const wasm::ExportInfo& exp : analysis.exports) {
    if (exp.kind != wasm::ImportExportKind::kFunction || exp.name != name) {
      continue;
    }
    const wasm::FunctionSigInfo& sig = analysis.FunctionSig(exp.index);
    if (sig.params.size() != params.size() ||
        sig.results.size() != results.size()) {
      return false;
    }
    size_t idx = 0;
    for (wasm::ValueTypeKind k : params) {
      if (sig.params[idx++].kind != k) {
        return false;
      }
    }
    idx = 0;
    for (wasm::ValueTypeKind k : results) {
      if (sig.results[idx++].kind != k) {
        return false;
      }
    }
    return true;
  }
  return false;
}

bool HasExportKind(const wasm::ModuleAnalysis& analysis, std::string_view name,
                   wasm::ImportExportKind kind) {
  return std::ranges::any_of(analysis.exports, [&](const wasm::ExportInfo& e) {
    return e.kind == kind && e.name == name;
  });
}

}  // namespace

void RunV8WasmGenChecks(Checker* checker) {
  TunableRegistry& reg = TunableRegistry::Instance();
  reg.Reset();

  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  Generator* gen = generators->Find("V8WasmModule");

  if (!wasm::HasV8RandomModuleGenerator()) {
    wasm::V8GenRequest req;
    const uint8_t bytes[4] = {1, 2, 3, 4};
    req.data = bytes;
    wasm::V8GenModule mod;
    Random rng(kSeedBase);
    fast::Tree tree;
    tree.set_root(tree.New<fast::Program>());
    const Environment& env = Environment::Default();
    Builder builder(&tree, &rng, &env);
    GenContext ctx(builder, *generators, env);
    GeneratedProgram prog;
    const bool ok =
        gen != nullptr && gen->weight() == 0.0 && !gen->Applicable(ctx) &&
        !GenerateOne(gen, *generators, env, kSeedBase, true, &prog) &&
        !wasm::GenerateV8WasmModule(req, &mod);
    checker->Check(
        "V8WasmModule: inapplicable when V8_WASM_RANDOM_FUZZERS is undefined",
        ok, ok ? "registered at weight 0, inapplicable" : "unexpected state");
    return;
  }

  checker->Check(
      "V8WasmModule: registered with default weight 0",
      gen != nullptr && gen->weight() == 0.0,
      gen != nullptr ? StringPrintf("weight=%.1f", gen->weight()) : "missing");
  if (gen == nullptr) {
    return;
  }

  std::string v8_err;
  if (!checker->Check("V8WasmModule: V8 initializes with mixed EH",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  SyntaxChecker syntax;
  const Environment& env = Environment::Default();

  const std::vector<ModeCase> cases = {
      {"Random(MVP)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 1},
        {"generators.V8WasmModule.simd_weight", 0},
        {"generators.V8WasmModule.wasmgc_weight", 0},
        {"generators.V8WasmModule.all_weight", 0},
        {"generators.V8WasmModule.import_chance", 1}},
       false,
       true},
      {"Random(Simd)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 0},
        {"generators.V8WasmModule.simd_weight", 1},
        {"generators.V8WasmModule.wasmgc_weight", 0},
        {"generators.V8WasmModule.all_weight", 0},
        {"generators.V8WasmModule.import_chance", 0}},
       false,
       false},
      {"Random(WasmGC)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 0},
        {"generators.V8WasmModule.simd_weight", 0},
        {"generators.V8WasmModule.wasmgc_weight", 1},
        {"generators.V8WasmModule.all_weight", 0},
        {"generators.V8WasmModule.import_chance", 1}},
       true,
       true},
      {"Random(All)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 0},
        {"generators.V8WasmModule.simd_weight", 0},
        {"generators.V8WasmModule.wasmgc_weight", 0},
        {"generators.V8WasmModule.all_weight", 1},
        {"generators.V8WasmModule.import_chance", 0}},
       true,
       false},
      {"InitExpressions",
       wasm::V8GenEntryPoint::kInitExpressions,
       {{"generators.V8WasmModule.init_expr_chance", 1},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0}},
       false,
       false},
      {"Deopt",
       wasm::V8GenEntryPoint::kDeopt,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 1},
        {"generators.V8WasmModule.revec_chance", 0}},
       true,
       false},
      {"Revec",
       wasm::V8GenEntryPoint::kRevec,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 1}},
       true,
       false},
  };

  constexpr int kSamplesPerMode = 20;
  int total_modules = 0;
  int analyzed_ok = 0;
  int mixed_eh_modules = 0;
  bool all_modes_ok = true;
  bool all_roundtrip_ok = true;
  bool all_syntax_ok = true;
  std::string detail;

  for (size_t c = 0; c < cases.size(); ++c) {
    const ModeCase& mc = cases[c];
    std::string terr;
    if (!ApplyTunables(mc.tunables, &terr)) {
      all_modes_ok = false;
      detail = StringPrintf("%s: tunable error: %s", mc.label, terr.c_str());
      break;
    }
    for (int i = 0; i < kSamplesPerMode; ++i) {
      const uint64_t seed = kSeedBase + static_cast<uint64_t>(c) * 1000 +
                            static_cast<uint64_t>(i);
      GeneratedProgram prog;
      if (!GenerateOne(gen, *generators, env, seed, /*allow_natives=*/true,
                       &prog)) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d produced no output", mc.label, i);
        break;
      }
      if (prog.modules.size() != 1 || prog.modules[0].size() < 8) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d had %zu WasmBytesLiteral nodes",
                              mc.label, i, prog.modules.size());
        break;
      }
      const bool has_builtins =
          prog.source.find("\"js-string\"") != std::string::npos;
      if (has_builtins != mc.expect_builtins) {
        all_modes_ok = false;
        detail =
            StringPrintf("%s sample %d builtins=%d expected=%d", mc.label, i,
                         has_builtins ? 1 : 0, mc.expect_builtins ? 1 : 0);
        break;
      }
      const bool has_imports_obj =
          prog.source.find("imports0") != std::string::npos;
      if (mc.expect_imports && !has_imports_obj) {
        all_modes_ok = false;
        detail =
            StringPrintf("%s sample %d missing import object", mc.label, i);
        break;
      }
      if (!mc.expect_imports && has_imports_obj) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d unexpectedly emitted imports0",
                              mc.label, i);
        break;
      }

      ++total_modules;
      std::string analyze_err;
      std::shared_ptr<const wasm::ModuleAnalysis> analysis =
          wasm::AnalyzeModule(prog.modules[0], &analyze_err);
      if (analysis == nullptr) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d AnalyzeModule failed: %s", mc.label,
                              i, analyze_err.c_str());
        break;
      }
      if (mc.expected_mode == wasm::V8GenEntryPoint::kInitExpressions) {
        if (!HasExportKind(*analysis, "f0",
                           wasm::ImportExportKind::kFunction) ||
            !HasExportKind(*analysis, "g0", wasm::ImportExportKind::kGlobal) ||
            prog.source.find(".value") == std::string::npos) {
          all_modes_ok = false;
          detail = StringPrintf("%s sample %d missing f0/g0 init-expr exports",
                                mc.label, i);
          break;
        }
      } else if (mc.expected_mode == wasm::V8GenEntryPoint::kDeopt) {
        if (!HasFuncExportSig(*analysis, "main", {wasm::ValueTypeKind::kI32},
                              {wasm::ValueTypeKind::kI32}) ||
            !HasExportKind(*analysis, "call_target_index",
                           wasm::ImportExportKind::kGlobal) ||
            prog.source.find(".main") == std::string::npos) {
          all_modes_ok = false;
          detail =
              StringPrintf("%s sample %d failed Deopt mode check", mc.label, i);
          break;
        }
      } else if (mc.expected_mode == wasm::V8GenEntryPoint::kRevec) {
        if (!HasFuncExportSig(
                *analysis, "main",
                {wasm::ValueTypeKind::kI32, wasm::ValueTypeKind::kI32,
                 wasm::ValueTypeKind::kI32},
                {wasm::ValueTypeKind::kI32}) ||
            HasExportKind(*analysis, "call_target_index",
                          wasm::ImportExportKind::kGlobal) ||
            prog.source.find(".main") == std::string::npos) {
          all_modes_ok = false;
          detail =
              StringPrintf("%s sample %d failed Revec mode check", mc.label, i);
          break;
        }
      }
      ++analyzed_ok;
      if (HasMixedEh(*analysis)) {
        ++mixed_eh_modules;
      }

      std::string parse_err;
      std::shared_ptr<Program> parsed =
          Program::Parse(prog.source, Lineage{}, &parse_err);
      if (parsed == nullptr) {
        all_roundtrip_ok = false;
        detail = StringPrintf("%s sample %d Program::Parse failed: %s",
                              mc.label, i, parse_err.c_str());
        break;
      }
      std::unique_ptr<fast::Tree> reparsed_tree = parsed->CopyTree();
      if (mc.expect_imports &&
          !CheckImportObjectMatches(reparsed_tree->root(), *analysis,
                                    &parse_err)) {
        all_modes_ok = false;
        detail =
            StringPrintf("%s sample %d: %s", mc.label, i, parse_err.c_str());
        break;
      }
      const std::string reprinted = fast::Print(reparsed_tree->root());
      const auto reparsed_bytes = CollectWasmBytes(reparsed_tree->root());
      if (reprinted != prog.source || reparsed_bytes != prog.modules) {
        all_roundtrip_ok = false;
        detail = StringPrintf("%s sample %d round-trip mismatch", mc.label, i);
        break;
      }

      std::string syntax_err;
      if (!syntax.Accepts(prog.source, &syntax_err)) {
        all_syntax_ok = false;
        detail = StringPrintf("%s sample %d V8 SyntaxChecker rejected: %s",
                              mc.label, i, syntax_err.c_str());
        break;
      }
    }
    if (!all_modes_ok || !all_roundtrip_ok || !all_syntax_ok) {
      break;
    }
  }

  checker->Check(
      "V8WasmModule: all entry points produce modules accepted by "
      "AnalyzeModule",
      all_modes_ok &&
          total_modules == static_cast<int>(cases.size()) * kSamplesPerMode &&
          analyzed_ok == total_modules && mixed_eh_modules > 0,
      all_modes_ok ? StringPrintf("%d/%d valid (%d mixed-EH)", analyzed_ok,
                                  total_modules, mixed_eh_modules)
                   : detail);

  checker->Check(
      "V8WasmModule: output parses, round-trips through Program and passes V8",
      all_roundtrip_ok && all_syntax_ok,
      (all_roundtrip_ok && all_syntax_ok)
          ? StringPrintf("%d/%d round-tripped and V8-accepted", total_modules,
                         total_modules)
          : detail);

  // Determinism: the same seed produces the exact same program in one build.
  bool det_ok = true;
  std::string det_detail;
  for (size_t c = 0; c < cases.size(); ++c) {
    const ModeCase& mc = cases[c];
    std::string terr;
    if (!ApplyTunables(mc.tunables, &terr)) {
      det_ok = false;
      det_detail = terr;
      break;
    }
    const uint64_t seed = kSeedBase + 90000 + static_cast<uint64_t>(c);
    GeneratedProgram a;
    GeneratedProgram b;
    if (!GenerateOne(gen, *generators, env, seed, /*allow_natives=*/true, &a) ||
        !GenerateOne(gen, *generators, env, seed, /*allow_natives=*/true, &b) ||
        a.source != b.source || a.modules != b.modules) {
      det_ok = false;
      det_detail = StringPrintf("%s differed for identical seed", mc.label);
      break;
    }
  }
  checker->Check("V8WasmModule: same seed gives the same program", det_ok,
                 det_ok ? StringPrintf("%zu modes deterministic", cases.size())
                        : det_detail);

  // Gating: `natives = false` emits no `%` runtime calls.
  reg.Reset();
  bool no_natives_ok = true;
  std::string natives_detail;
  for (int i = 0; i < 20; ++i) {
    GeneratedProgram prog;
    if (!GenerateOne(gen, *generators, env,
                     kSeedBase + 50000 + static_cast<uint64_t>(i),
                     /*allow_natives=*/false, &prog)) {
      no_natives_ok = false;
      natives_detail = "generation failed with natives=false";
      break;
    }
    if (prog.source.find('%') != std::string::npos) {
      no_natives_ok = false;
      natives_detail = "emitted native call when natives=false";
      break;
    }
  }
  checker->Check("V8WasmModule: natives=false emits no runtime calls",
                 no_natives_ok, no_natives_ok ? "20/20 clean" : natives_detail);

  // Normalized entry-point selection when probabilities exceed 1.0:
  // `init_expr_chance + deopt_chance > 1.0` must still leave weight for
  // `revec_chance`.
  {
    std::string norm_err;
    bool norm_ok =
        ApplyTunables({{"generators.V8WasmModule.init_expr_chance", 0.6},
                       {"generators.V8WasmModule.deopt_chance", 0.6},
                       {"generators.V8WasmModule.revec_chance", 0.6}},
                      &norm_err);
    bool saw_init = false;
    bool saw_deopt = false;
    bool saw_revec = false;
    for (int i = 0; i < 60 && norm_ok; ++i) {
      GeneratedProgram prog;
      if (!GenerateOne(gen, *generators, env,
                       kSeedBase + 80000 + static_cast<uint64_t>(i), true,
                       &prog) ||
          prog.modules.size() != 1) {
        norm_ok = false;
        break;
      }
      auto a = wasm::AnalyzeModule(prog.modules[0], &norm_err);
      if (a == nullptr) {
        norm_ok = false;
        break;
      }
      if (HasExportKind(*a, "g0", wasm::ImportExportKind::kGlobal) &&
          HasExportKind(*a, "f0", wasm::ImportExportKind::kFunction)) {
        saw_init = true;
      } else if (HasExportKind(*a, "call_target_index",
                               wasm::ImportExportKind::kGlobal)) {
        saw_deopt = true;
      } else if (HasFuncExportSig(
                     *a, "main",
                     {wasm::ValueTypeKind::kI32, wasm::ValueTypeKind::kI32,
                      wasm::ValueTypeKind::kI32},
                     {wasm::ValueTypeKind::kI32})) {
        saw_revec = true;
      }
    }
    checker->Check(
        "V8WasmModule: normalized chances fire all entry points above 1.0",
        norm_ok && saw_init && saw_deopt && saw_revec,
        StringPrintf("ok=%d init=%d deopt=%d revec=%d err=%s", norm_ok,
                     saw_init, saw_deopt, saw_revec, norm_err.c_str()));
  }

  // `GenerateV8WasmModule` rejects bad import types and non-kRandom imports,
  // normalizes empty `module_name` to `"m"`, and avoids empty
  // `kInitExpressions` signatures.
  {
    const std::array<uint8_t, 16> seed = {1, 2,  3,  4,  5,  6,  7,  8,
                                          9, 10, 11, 12, 13, 14, 15, 16};
    auto reject_import = [&](wasm::ValueType bad_type) {
      wasm::V8GenRequest req;
      req.entry_point = wasm::V8GenEntryPoint::kRandom;
      req.options = wasm::V8GenOptions::kAll;
      req.data = seed;
      req.imports.push_back(wasm::FunctionPort{
          "m", "f0", wasm::FunctionSignature{{bad_type}, {}}});
      wasm::V8GenModule mod;
      return !wasm::GenerateV8WasmModule(req, &mod) && mod.bytes.empty();
    };
    const wasm::ValueType shared_any{wasm::ValueTypeKind::kAnyRef, true, false,
                                     true};
    const wasm::ValueType exact_any{wasm::ValueTypeKind::kAnyRef, true, true,
                                    false};
    const bool rejects_bad_types =
        reject_import(wasm::ValueType::V128()) &&
        reject_import(wasm::ValueType::IndexedRef(0, true)) &&
        reject_import(wasm::ValueType{wasm::ValueTypeKind::kStringRef, true}) &&
        reject_import(shared_any) && reject_import(exact_any);

    bool rejects_non_random_imports = true;
    for (wasm::V8GenEntryPoint ep :
         {wasm::V8GenEntryPoint::kInitExpressions,
          wasm::V8GenEntryPoint::kDeopt, wasm::V8GenEntryPoint::kRevec}) {
      wasm::V8GenRequest req;
      req.entry_point = ep;
      req.data = seed;
      req.imports.push_back(wasm::FunctionPort{
          "m", "f0", wasm::FunctionSignature{{wasm::ValueType::I32()}, {}}});
      wasm::V8GenModule mod;
      if (wasm::GenerateV8WasmModule(req, &mod)) {
        rejects_non_random_imports = false;
      }
    }

    wasm::V8GenRequest norm_req;
    norm_req.entry_point = wasm::V8GenEntryPoint::kRandom;
    norm_req.options = wasm::V8GenOptions::kMvp;
    norm_req.data = seed;
    norm_req.imports.push_back(
        wasm::FunctionPort{"", "f0",
                           wasm::FunctionSignature{{wasm::ValueType::I32()},
                                                   {wasm::ValueType::I32()}}});
    wasm::V8GenModule norm_mod;
    std::string emp_err;
    auto norm_analysis = wasm::GenerateV8WasmModule(norm_req, &norm_mod)
                             ? wasm::AnalyzeModule(norm_mod.bytes, &emp_err)
                             : nullptr;
    const bool normalized_empty_mod =
        norm_analysis != nullptr && norm_mod.imports.size() == 1 &&
        norm_mod.imports[0].module_name == "m" &&
        !norm_analysis->imports.empty() &&
        norm_analysis->imports[0].module_name == "m";

    wasm::V8GenRequest init_req;
    init_req.entry_point = wasm::V8GenEntryPoint::kInitExpressions;
    init_req.data = seed;
    wasm::V8GenModule init_mod;
    const bool init_exports_ok =
        wasm::GenerateV8WasmModule(init_req, &init_mod) &&
        init_mod.exports.empty() && !init_mod.exported_globals.empty();

    checker->Check(
        "V8WasmModule: GenerateV8WasmModule checks inputs and init outputs",
        rejects_bad_types && rejects_non_random_imports &&
            normalized_empty_mod && init_exports_ok &&
            !wasm::GenerateV8WasmModule(init_req, nullptr),
        StringPrintf("bad=%d nonrand=%d norm=%d init=%d", rejects_bad_types,
                     rejects_non_random_imports, normalized_empty_mod,
                     init_exports_ok));
  }

  reg.Reset();
}

}  // namespace redline
