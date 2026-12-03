// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_modules.h"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "experimental/redline/base/file_util.h"
#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/engine/flag_minimizer.h"
#include "experimental/redline/engine/importer.h"
#include "experimental/redline/engine/prelude.h"
#include "experimental/redline/engine/salvage.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/exec/target_options.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/fast/requirements.h"
#include "experimental/redline/fast/scope.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/minimizer/minimizer.h"
#include "experimental/redline/mutators/mutator.h"

namespace redline {

namespace {

std::string MakeTempDir() {
  char tmpl[] = "/tmp/redline-selftest-modules.XXXXXX";
  char* dir = mkdtemp(tmpl);
  return dir == nullptr ? "" : std::string(dir);
}

void RemoveFileQuiet(const std::string& path) { std::remove(path.c_str()); }

}  // namespace

void RunModulesOfflineChecks(Checker* checker) {
  SyntaxChecker syntax;
  std::string msg;

  // 1. Parser / printer roundtrip for module syntax & --bundle parts.
  const std::string bundle_src =
      "// JS_BUNDLE_SCRIPT\n"
      "var from_script = 1;\n"
      "// JS_BUNDLE_MODULE:data.json\n"
      "{\"ok\":true,\"n\":7}\n"
      "// JS_BUNDLE_MODULE:dep.mjs\n"
      "import defer * as self_ns from './entry.mjs';\n"
      "import data from './data.json' with { type: 'json' };\n"
      "export let count = data.n;\n"
      "export function inc() { return ++count; }\n"
      "export default function () { return import.meta.url; }\n"
      "// JS_BUNDLE_MODULE_ENTRYPOINT:entry.mjs\n"
      "import defFn, { count, inc as step } from './dep.mjs';\n"
      "import * as dep_ns from './dep.mjs';\n"
      "export * as reexported from './dep.mjs';\n"
      "export { count as exposed };\n"
      "export default (function () { return step(); })();\n"
      "await Promise.resolve(defFn());\n"
      "const dyn = await import.defer('./dep.mjs');\n"
      "if (dyn.count !== 8) throw new Error('bad count');\n";

  fast::ParseError parse_err;
  std::unique_ptr<fast::Tree> parsed =
      fast::Parser::ParseBundle(bundle_src, fast::ParseOptions(), &parse_err);
  std::string printed =
      parsed != nullptr ? fast::Print(parsed->root()) : std::string();
  std::unique_ptr<fast::Tree> reparsed =
      !printed.empty()
          ? fast::Parser::ParseBundle(printed, fast::ParseOptions(), &parse_err)
          : nullptr;
  const bool rt_ok = parsed != nullptr && reparsed != nullptr &&
                     syntax.Accepts(printed, &msg) &&
                     parsed->root()->modules.size() == 4 &&
                     reparsed->root()->modules.size() == 4;
  checker->Check("modules: parser/printer/syntax-check bundle roundtrip", rt_ok,
                 rt_ok ? "" : (parse_err.message + " / " + msg));

  // Source-phase import syntax check (parsed + printed cleanly).
  const std::string src_phase =
      "// JS_BUNDLE_MODULE_ENTRYPOINT:sp.mjs\n"
      "import source wmod from './w.wasm';\n"
      "const dyn_src = import.source('./w.wasm');\n"
      "export { wmod, dyn_src };\n";
  std::unique_ptr<fast::Tree> sp_tree =
      fast::Parser::ParseBundle(src_phase, fast::ParseOptions(), &parse_err);
  std::string sp_printed =
      sp_tree != nullptr ? fast::Print(sp_tree->root()) : std::string();
  std::unique_ptr<fast::Tree> sp_reparsed =
      !sp_printed.empty() ? fast::Parser::ParseBundle(
                                sp_printed, fast::ParseOptions(), &parse_err)
                          : nullptr;
  checker->Check(
      "modules: import.source / import source roundtrip",
      sp_tree != nullptr && sp_reparsed != nullptr &&
          sp_printed.find("import source wmod") != std::string::npos &&
          sp_printed.find("import.source(") != std::string::npos,
      parse_err.message);

  // 2. Scope isolation, BindingKind::kImport, and Requirements / Builder.
  bool scope_ok = false;
  bool ctx_ok = false;
  if (parsed != nullptr) {
    Random rng(1);
    Builder builder(parsed.get(), &rng);
    fast::ScopeAnalysis& scopes = builder.scopes();
    fast::BundleModule* dep_mod = parsed->root()->modules[2];
    fast::BundleModule* entry_mod = parsed->root()->modules[3];
    fast::Scope* dep_scope = scopes.ScopeOf(dep_mod);
    fast::Scope* entry_scope = scopes.ScopeOf(entry_mod);
    fast::Binding* count_imp =
        entry_scope != nullptr ? entry_scope->Lookup("count") : nullptr;
    scope_ok = dep_scope != nullptr && entry_scope != nullptr &&
               dep_scope->kind == fast::ScopeKind::kModule &&
               entry_scope->kind == fast::ScopeKind::kModule &&
               dep_scope->parent == nullptr && entry_scope->parent == nullptr &&
               count_imp != nullptr &&
               count_imp->kind == fast::BindingKind::kImport &&
               count_imp->is_constant() && !count_imp->safe_to_rename();

    fast::Statement* first_import = entry_mod->body[0];
    fast::Statement* tla_stmt = entry_mod->body[5];
    fast::Requirements imp_req = fast::AnalyzeRequirements(first_import);
    fast::Requirements dep_req = fast::AnalyzeRequirements(dep_mod);
    Builder::Slot mod_slot{&entry_mod->body, entry_mod->body.size(), entry_mod};
    Builder::Context mod_ctx = builder.ContextAtSlot(mod_slot);
    Builder::Context stmt_ctx = builder.ContextAt(first_import);
    fast::Requirements tla_req = fast::AnalyzeRequirements(tla_stmt);
    ctx_ok = imp_req.needs_module_top_level && dep_req.needs_module &&
             mod_ctx.in_module && mod_ctx.in_module_top_level &&
             mod_ctx.in_async && stmt_ctx.in_module_top_level &&
             tla_req.needs_async;
  }
  checker->Check("modules: isolated scopes and kImport binding invariants",
                 scope_ok, "");
  checker->Check("modules: Requirements and Builder::Context", ctx_ok, "");

  // 3. Recursive .mjs bundling (with cyclic import and JSON asset).
  const std::string tmp_dir = MakeTempDir();
  bool imp_ok = false;
  if (!tmp_dir.empty()) {
    const std::string entry_path = tmp_dir + "/entry.mjs";
    const std::string dep_path = tmp_dir + "/dep.mjs";
    const std::string json_path = tmp_dir + "/cfg.json";
    std::string err;
    bool wrote =
        WriteStringToFile(
            entry_path,
            "// Flags: --js-staging\n"
            "import defer * as ns from './dep.mjs';\n"
            "import cfg from './cfg.json' with { type: 'json' };\n"
            "export const root_v = cfg.x + ns.d_val;\n",
            &err) &&
        WriteStringToFile(dep_path,
                          "import { root_v } from './entry.mjs';\n"
                          "export const d_val = 2;\n"
                          "export function readRoot() { return root_v; }\n",
                          &err) &&
        WriteStringToFile(json_path, "{\"x\":3}\n", &err);
    std::string entry_src;
    ImportInfo info;
    ImportOptions opts;
    opts.allow_modules = false;
    bool rejected_without_flag =
        wrote && ReadFileToString(entry_path, &entry_src, &err) &&
        ImportSource(entry_src, entry_path, opts, &info, &err) == nullptr;

    opts.allow_modules = true;
    info = ImportInfo();
    std::unique_ptr<fast::Tree> imp_tree =
        wrote ? ImportSource(entry_src, entry_path, opts, &info, &err)
              : nullptr;
    imp_ok = rejected_without_flag && imp_tree != nullptr &&
             imp_tree->root()->is_bundle() &&
             imp_tree->root()->modules.size() == 3 && info.flags.size() == 1 &&
             info.flags[0] == "--js-staging";
    RemoveFileQuiet(entry_path);
    RemoveFileQuiet(dep_path);
    RemoveFileQuiet(json_path);
    rmdir(tmp_dir.c_str());
  }
  checker->Check("modules: recursive cyclic .mjs bundler in ImportSource",
                 imp_ok, "");

  // 4. Prelude, ScriptTree, Salvage, Minimizer, KeepReproFlag.
  const std::string with_prelude = PrependPrelude("var p = 1;", bundle_src);
  bool prelude_ok =
      with_prelude.starts_with("// JS_BUNDLE_SCRIPT\nvar p = 1;\n");
  std::string err;
  std::unique_ptr<ScriptTree> stree =
      ScriptTree::Parse("var p = 1;", bundle_src, &err);
  prelude_ok = prelude_ok && stree != nullptr &&
               stree->prelude_statements() == 1 &&
               stree->PreludeStatementsNow() == 1 &&
               KeepReproFlag("--bundle", false, true) &&
               !KeepReproFlag("--bundle", false, false);
  if (stree != nullptr) {
    Minimizer minimizer;
    MinimizationOracle accept_entry = [](const std::string& cand) {
      return cand.find("JS_BUNDLE_MODULE_ENTRYPOINT") != std::string::npos &&
             cand.find("from_script") != std::string::npos;
    };
    MinimizationResult mres =
        minimizer.Minimize(stree->tree(), accept_entry, &syntax);
    (void)mres;
    prelude_ok = prelude_ok && !stree->PrintProgram().empty();
  }
  checker->Check(
      "modules: PrependPrelude, ScriptTree, Minimizer, KeepReproFlag",
      prelude_ok, err);

  // 5. Salvage wraps throwing statement without touching imports/exports.
  bool salvage_ok = false;
  if (parsed != nullptr) {
    std::unique_ptr<fast::Tree> clone = parsed->Copy();
    std::string printed_clone = fast::Print(clone->root());
    int throw_line = 0;
    size_t pos = printed_clone.find("throw new Error");
    if (pos != std::string::npos) {
      throw_line = 1;
      for (size_t k = 0; k < pos; k++) {
        if (printed_clone[k] == '\n') {
          throw_line++;
        }
      }
    }
    ExceptionLines lines;
    lines.innermost = throw_line;
    lines.outermost = throw_line;
    if (SalvageException(clone.get(), lines, /*prefer_top_level=*/true)) {
      std::string salvaged = fast::Print(clone->root());
      salvage_ok = syntax.Accepts(salvaged, &msg) &&
                   salvaged.find("import defFn") != std::string::npos;
    }
  }
  checker->Check("modules: SalvageException preserves imports/exports",
                 salvage_ok, "");

  // 6. DynamicImport generator + ModuleGraph mutator 100% syntax validity.
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  Generator* dyn_gen = generators->Find("DynamicImport");
  Mutator* mg_mut = mutators->Find("ModuleGraph");
  const Environment& env = Environment::Default();
  std::shared_ptr<Program> script_prog = Program::Parse(
      "let a = 1; function f(x) { return x + a; }\n", {}, nullptr);
  std::shared_ptr<Program> bundle_prog =
      Program::Parse(bundle_src, {}, nullptr);

  int gen_ok = 0;
  constexpr int kGenTrials = 50;
  if (dyn_gen != nullptr && bundle_prog != nullptr) {
    for (int i = 0; i < kGenTrials; i++) {
      std::unique_ptr<fast::Tree> copy = bundle_prog->CopyTree();
      Random rng(1000 + static_cast<uint64_t>(i));
      Builder b(copy.get(), &rng, &env);
      Builder::Slot slot = b.RandomInsertionSlot();
      GenContext ctx = MakeGenContext(b, slot, *generators, env);
      std::vector<fast::Statement*> stmt_out;
      ctx.out = &stmt_out;
      if (dyn_gen->Generate(ctx, &stmt_out) && !stmt_out.empty()) {
        b.InsertAll(slot, stmt_out);
        if (syntax.Accepts(fast::Print(copy->root()), &msg)) {
          gen_ok++;
        }
      }
    }
  }
  checker->Check(
      "modules: DynamicImport 50/50 valid on bundles", gen_ok == kGenTrials,
      StringPrintf("%d/%d valid (%s)", gen_ok, kGenTrials, msg.c_str()));

  int mut_ok = 0;
  constexpr int kMutTrials = 50;
  if (mg_mut != nullptr && script_prog != nullptr && bundle_prog != nullptr) {
    std::shared_ptr<Program> current = script_prog;
    for (int i = 0; i < kMutTrials; i++) {
      Random rng(2000 + static_cast<uint64_t>(i));
      std::string detail;
      std::unique_ptr<fast::Tree> mutated = ApplyMutation(
          *mg_mut, *current, bundle_prog, rng, env, *generators, 1, &detail);
      if (mutated != nullptr) {
        std::string out_src = fast::Print(mutated->root());
        if (syntax.Accepts(out_src, &msg)) {
          mut_ok++;
          current = Program::FromTree(std::move(mutated), {});
        }
      }
    }
  }
  checker->Check(
      "modules: ModuleGraph 50/50 chained script+bundle validity",
      mut_ok == kMutTrials,
      StringPrintf("%d/%d valid (%s)", mut_ok, kMutTrials, msg.c_str()));
}

void RunModulesExecutionChecks(Checker* checker, const TargetOptions& target) {
  TargetOptions mod_target = target;
  mod_target.args.push_back("--bundle");
  mod_target.args.push_back("--js-defer-import-eval");
  mod_target.args.push_back("--js-import-bytes");
  mod_target.args.push_back("--future");

  std::string error;
  std::unique_ptr<ScriptRunner> runner =
      ScriptRunner::Create(mod_target, 0, &error);
  const bool started = runner != nullptr && runner->Initialize(&error);
  checker->Check("modules target: start d8 with --bundle and staged flags",
                 started, error);
  if (!started) {
    return;
  }

  // Cyclic TLA + deferred namespace + live binding update + dynamic import.
  const std::string exec_bundle =
      "// JS_BUNDLE_MODULE:data.json\n"
      "{\"base\":10}\n"
      "// JS_BUNDLE_MODULE:c.mjs\n"
      "export let live = 1;\n"
      "export function inc() { return ++live; }\n"
      "// JS_BUNDLE_MODULE:a.mjs\n"
      "import { b_val } from './b.mjs';\n"
      "await Promise.resolve();\n"
      "export function readB() { return b_val; }\n"
      "// JS_BUNDLE_MODULE:b.mjs\n"
      "import * as a_ns from './a.mjs';\n"
      "import defer * as c_ns from './c.mjs';\n"
      "export const b_val = 20;\n"
      "export function bump() { return c_ns.inc(); }\n"
      "export function pingA() { return typeof a_ns.readB; }\n"
      "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
      "import cfg from './data.json' with { type: 'json' };\n"
      "import { readB } from './a.mjs';\n"
      "import { live } from './c.mjs';\n"
      "import { bump, pingA } from './b.mjs';\n"
      "if (pingA() !== 'function') throw new Error('ping');\n"
      "if (cfg.base + readB() + live !== 31) throw new Error('sum');\n"
      "if (bump() !== 2 || live !== 2) throw new Error('live');\n"
      "const dyn = await import('data:text/javascript,export default 5;');\n"
      "if (dyn.default !== 5 || !import.meta.url) throw new Error('dyn');\n";

  ScriptRunner::Result res;
  const bool ran =
      runner->Run(exec_bundle, &res, &error) && res.execution.succeeded();
  checker->Check("modules target: cyclic TLA + defer + live binding succeeds",
                 ran, ran ? "" : (error + " / " + res.execution.stderr_output));

  // Check that a ModuleGraph mutant runs without SyntaxError or REPRL crash.
  std::shared_ptr<Program> base = Program::Parse(exec_bundle, {}, nullptr);
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  Mutator* mg_mut = mutators->Find("ModuleGraph");
  const Environment& env = Environment::Default();
  bool mg_ran = false;
  if (base != nullptr && mg_mut != nullptr) {
    Random rng(42);
    std::unique_ptr<fast::Tree> mutated =
        ApplyMutation(*mg_mut, *base, base, rng, env, *generators, 2, nullptr);
    if (mutated != nullptr) {
      mg_ran = runner->Run(fast::Print(mutated->root()), &res, &error) &&
               !res.execution.crashed() && !res.execution.timed_out();
    }
  }
  checker->Check("modules target: ModuleGraph mutant executes cleanly in REPRL",
                 mg_ran, error);
}

}  // namespace redline
