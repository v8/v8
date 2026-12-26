// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_syntax_invalid.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/syntax_invalid.h"

namespace redline {

namespace {

struct TunableResetGuard {
  TunableResetGuard() { TunableRegistry::Instance().Reset(); }
  ~TunableResetGuard() { TunableRegistry::Instance().Reset(); }
};

ProgramPtr ParseOrNull(std::string_view source) {
  std::string err;
  return Program::Parse(source, Lineage{}, &err);
}

std::string ApplyOnce(Mutator& mutator, const Program& program, uint64_t seed,
                      const Environment& env, const GeneratorSet& generators,
                      std::string* detail) {
  Random rng(seed);
  std::unique_ptr<fast::Tree> mutated =
      ApplyMutation(mutator, program, nullptr, rng, env, generators, 1, detail);
  if (mutated == nullptr) {
    return "";
  }
  return fast::Print(mutated->root());
}

}  // namespace

void RunSyntaxInvalidChecks(Checker* checker) {
  TunableResetGuard reset;
  const Environment& env = Environment::Default();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  Mutator* registered = mutators->Find("SyntaxInvalid");
  checker->Check("SyntaxInvalid: registered with default weight 0",
                 registered != nullptr && registered->weight() == 0.0);
  if (registered == nullptr) {
    return;
  }

  SyntaxInvalidMutator mutator;
  SyntaxChecker syntax;

  // Empty input produces no mutation.
  ProgramPtr empty = ParseOrNull("");
  std::string detail;
  checker->Check(
      "SyntaxInvalid: skips empty programs",
      empty != nullptr &&
          ApplyOnce(mutator, *empty, 1, env, *generators, &detail).empty());

  // Lifting produces guarded parse calls across all 7 sinks and valid JS.
  ProgramPtr seed = ParseOrNull("let a = 1; function f(x) { return x + a; }");
  bool all_valid = seed != nullptr;
  bool seen_eval = false;
  bool seen_indirect = false;
  bool seen_fn = false;
  bool seen_async_fn = false;
  bool seen_gen_fn = false;
  bool seen_async_gen_fn = false;
  bool seen_import = false;
  std::string bad_msg;
  if (seed != nullptr) {
    for (uint64_t s = 1; s <= 120; ++s) {
      std::string out = ApplyOnce(mutator, *seed, s, env, *generators, &detail);
      if (out.empty()) {
        continue;
      }
      if (!syntax.Accepts(out, &bad_msg)) {
        all_valid = false;
        break;
      }
      seen_eval =
          seen_eval || detail.find("guarded eval ") != std::string::npos;
      seen_indirect =
          seen_indirect || out.find("(0, eval)(\"") != std::string::npos;
      seen_fn = seen_fn || out.find("new Function(\"") != std::string::npos;
      seen_async_fn =
          seen_async_fn ||
          out.find("async function() {}.constructor(") != std::string::npos;
      seen_gen_fn = seen_gen_fn || out.find("function*() {}.constructor(") !=
                                       std::string::npos;
      seen_async_gen_fn =
          seen_async_gen_fn ||
          out.find("async function*() {}.constructor(") != std::string::npos;
      seen_import = seen_import || out.find("import(\"data:text/javascript,") !=
                                       std::string::npos;
    }
  }
  checker->Check("SyntaxInvalid: lifted outputs stay valid JavaScript",
                 all_valid, bad_msg);
  checker->Check("SyntaxInvalid: reaches all 7 guarded parse sinks",
                 seen_eval && seen_indirect && seen_fn && seen_async_fn &&
                     seen_gen_fn && seen_async_gen_fn && seen_import);

  // Determinism holds for identical seeds.
  bool det_ok = seed != nullptr;
  if (det_ok) {
    const std::string a =
        ApplyOnce(mutator, *seed, 42, env, *generators, &detail);
    const std::string b =
        ApplyOnce(mutator, *seed, 42, env, *generators, &detail);
    det_ok = !a.empty() && a == b;
  }
  checker->Check("SyntaxInvalid: output is deterministic for a fixed seed",
                 det_ok);

  // Unguarded parse calls stay untouched even when edit_existing_chance is 1.
  std::string err;
  TunableRegistry& reg = TunableRegistry::Instance();
  ProgramPtr unguarded = ParseOrNull(
      "eval(\"let keep = 1;\");\n"
      "try { const g = () => eval(\"let inner = 2;\"); } catch {}\n"
      "try { eval(\"let fin = 3;\"); } finally {}\n"
      "try {} catch { eval(\"let cat = 4;\"); }\n"
      "try { import(\"data:text/javascript,let u1;\"); } catch {}\n"
      "try { import(\"data:text/javascript,let u2;\").catch?.(() => {}); } "
      "catch {}\n"
      "try { import(\"data:text/javascript,let u3;\").catch(null); } catch {}\n"
      "try { import(\"data:text/javascript,let u4;\").catch(...[]); } "
      "catch {}\n"
      "try { import(\"data:text/javascript,let u5;\").then(f, undefined); } "
      "catch {}\n"
      "try { import(\"data:text/javascript,let u6;\").then(...args, () => {}); "
      "} catch {}\n");
  bool unguarded_ok =
      unguarded != nullptr &&
      reg.Set("mutators.SyntaxInvalid.edit_existing_chance", 1.0, &err);
  std::string unguarded_err = err;
  if (unguarded_ok) {
    for (uint64_t s = 1; s <= 80; ++s) {
      std::string out =
          ApplyOnce(mutator, *unguarded, s, env, *generators, &detail);
      if (out.empty()) {
        continue;
      }
      if (detail.find("edited guarded parse string") != std::string::npos) {
        unguarded_ok = false;
        unguarded_err = "edited unguarded target: " + detail;
        break;
      }
    }
  }
  reg.Reset();
  checker->Check("SyntaxInvalid: leaves unguarded parse strings intact",
                 unguarded_ok, unguarded_err);

  // Editing an existing guarded import preserves the data URL prefix.
  ProgramPtr guarded_import = ParseOrNull(
      "try { import(\"data:text/javascript,let x = 1;\").catch(() => {}); } "
      "catch {}\n");
  bool prefix_ok = guarded_import != nullptr;
  bool prefix_changed = false;
  if (guarded_import != nullptr) {
    for (uint64_t s = 1; s <= 40; ++s) {
      std::string out =
          ApplyOnce(mutator, *guarded_import, s, env, *generators, &detail);
      if (out.empty()) {
        continue;
      }
      prefix_changed = true;
      if (out.find("import(\"data:text/javascript,") == std::string::npos ||
          !syntax.Accepts(out, &bad_msg)) {
        prefix_ok = false;
        break;
      }
    }
  }
  checker->Check(
      "SyntaxInvalid: preserves data URL prefix when editing guarded import",
      prefix_ok && prefix_changed, bad_msg);

  // Strict directive toggling adds and removes the exact prefix cleanly.
  ProgramPtr strict_seed =
      ParseOrNull("try { eval(\"let x = 1;\"); } catch {}\n");
  bool strict_ok = strict_seed != nullptr &&
                   reg.Set("mutators.SyntaxInvalid.strict_chance", 1.0, &err);
  if (strict_ok) {
    std::string added =
        ApplyOnce(mutator, *strict_seed, 3, env, *generators, &detail);
    ProgramPtr parsed_added = ParseOrNull(added);
    strict_ok = added.find("eval(\"'use strict'; ") != std::string::npos &&
                parsed_added != nullptr;
    if (strict_ok) {
      std::string removed =
          ApplyOnce(mutator, *parsed_added, 4, env, *generators, &detail);
      strict_ok = !removed.empty() && syntax.Accepts(removed, &bad_msg) &&
                  removed.find("eval(") != std::string::npos &&
                  removed.find("'use strict'; ") == std::string::npos;
    }
  }
  reg.Reset();
  checker->Check("SyntaxInvalid: toggles strict directive prefix cleanly",
                 strict_ok, err);

  // Malformed source text terminates and stays valid JavaScript.
  ProgramPtr malformed = ParseOrNull(
      "try { eval(\"\\\\ \\\"unterminated # 0_ `tmpl ${x\"); } catch "
      "{}\n");
  bool malformed_ok = malformed != nullptr;
  bool malformed_changed = false;
  if (malformed != nullptr) {
    for (uint64_t s = 1; s <= 40; ++s) {
      std::string out =
          ApplyOnce(mutator, *malformed, s, env, *generators, &detail);
      if (out.empty()) {
        continue;
      }
      malformed_changed = true;
      if (!syntax.Accepts(out, &bad_msg)) {
        malformed_ok = false;
        break;
      }
    }
  }
  checker->Check("SyntaxInvalid: handles malformed token streams safely",
                 malformed_ok && malformed_changed, bad_msg);

  // The max_parse_calls cap applies across the full tree under focus.
  ProgramPtr one_call =
      ParseOrNull("let z = 1; try { eval(\"let a = 1;\"); } catch {}\n");
  bool cap_ok =
      one_call != nullptr &&
      reg.Set("mutators.SyntaxInvalid.max_parse_calls", 1, &err) &&
      reg.Set("mutators.SyntaxInvalid.edit_existing_chance", 0.0, &err);
  if (cap_ok) {
    std::string out =
        ApplyOnce(mutator, *one_call, 7, env, *generators, &detail);
    cap_ok = !out.empty() &&
             detail.find("edited guarded parse string") != std::string::npos;
  }
  ProgramPtr focused = ParseOrNull(
      "try { eval(\"let outer = 1;\"); } catch {}\n"
      "function f() { let inner = 2; }\n");
  if (cap_ok) {
    cap_ok = focused != nullptr && focused->tree().root()->body.size() == 2;
  }
  if (cap_ok) {
    const auto* fn =
        focused->tree().root()->body[1]->As<fast::FunctionDeclaration>();
    cap_ok = fn != nullptr && fn->body != nullptr;
    if (cap_ok) {
      Random rng(9);
      std::unique_ptr<fast::Tree> mutated =
          ApplyMutation(mutator, *focused, nullptr, rng, env, *generators, 1,
                        &detail, nullptr, fn->body->id);
      // Focused insertion skips at the cap, and fallback edits the outer call.
      cap_ok = mutated != nullptr &&
               detail.find("edited guarded parse string") != std::string::npos;
    }
  }
  checker->Check("SyntaxInvalid: obeys max_parse_calls limit", cap_ok,
                 cap_ok ? "" : detail + " " + err);
}

}  // namespace redline
