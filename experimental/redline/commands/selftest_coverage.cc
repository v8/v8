// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_coverage.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
#include "experimental/redline/fast/tree.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/v8_random_module.h"

namespace redline {

namespace {

constexpr uint8_t kNumWasmSections = 15;
constexpr int kWasmGenSamples = 500;
constexpr int kMutatorNodeSamples = 250;

template <typename T>
struct ExcludedItem {
  T item;
  const char* reason;
};

// WebAssembly type definition kinds that generators cannot emit under default
// or pre-staged flags, paired with 1 reason each.
constexpr ExcludedItem<wasm::TypeDefKind> kExcludedGenTypeDefs[] = {
    {wasm::TypeDefKind::kCont,
     "requires experimental --wasm-wasmfx which defaults to off"},
};

// WebAssembly value type kinds that `WasmModule` and `V8WasmModule` do not
// emit under default or pre-staged flags, paired with 1 reason each.
constexpr ExcludedItem<wasm::ValueTypeKind> kExcludedGenValueTypes[] = {
    {wasm::ValueTypeKind::kVoid,
     "internal sentinel for empty block or result, not a wire value type"},
    {wasm::ValueTypeKind::kTop,
     "internal typing sentinel, not an encodable wire value type"},
    {wasm::ValueTypeKind::kBottom,
     "internal typing sentinel, not an encodable wire value type"},
    {wasm::ValueTypeKind::kF16,
     "requires experimental --wasm-fp16 which defaults to off"},
    {wasm::ValueTypeKind::kContRef,
     "requires experimental --wasm-wasmfx which defaults to off"},
    {wasm::ValueTypeKind::kNoContRef,
     "requires experimental --wasm-wasmfx which defaults to off"},
    {wasm::ValueTypeKind::kWaitqueueRef,
     "requires experimental --wasm-shared which defaults to off"},
    {wasm::ValueTypeKind::kNoWaitqueueRef,
     "requires experimental --wasm-shared which defaults to off"},
    {wasm::ValueTypeKind::kExternString,
     "internal V8 heap type for imported strings with no wire code"},
};

// Non-empty opcode families absent from `WasmModule` and `V8WasmModule`
// output, paired with 1 reason each.
constexpr ExcludedItem<const char*> kExcludedGenOpcodeFamilies[] = {
    {"experimental_or_other",
     "holds only opcodes behind off-by-default flags such as --wasm-fp16, "
     "--wasm-wasmfx, --wasm-shared, --wasm-ref-cast-nop, and testing"},
};

// WebAssembly sections that validity-preserving mutators do not edit, paired
// with 1 reason each.
constexpr ExcludedItem<uint8_t> kExcludedMutSections[] = {
    {2,
     "appending to the import section shifts all defined index spaces and "
     "requires matching JavaScript import entries"},
};

// FAST node kinds that offline mutators copy, insert, wrap, or reorder instead
// of deleting or rewriting in place, paired with 1 reason each.
constexpr ExcludedItem<const char*> kIndirectFastNodeKinds[] = {
    {"EmptyStatement", "no child or operator to rewrite in place"},
    {"DebuggerStatement", "no child or operator to rewrite in place"},
    {"LabeledStatement",
     "mutators edit the inner body or wrap the enclosing block"},
    {"BreakStatement", "mutators duplicate or splice without rewriting target"},
    {"ContinueStatement",
     "mutators duplicate or splice without rewriting target"},
    {"TryStatement",
     "Fixup removes redundant try blocks at runtime and needs a target"},
    {"FunctionDeclaration",
     "mutators edit the body and calls without replacing the declaration"},
    {"VariableDeclaration",
     "mutators edit declarator initializers instead of the wrapper"},
    {"ImportDeclaration",
     "ModuleGraph appends static imports instead of deleting existing ones"},
    {"ExportNamedDeclaration",
     "ModuleGraph appends named exports instead of deleting existing ones"},
    {"ExportAllDeclaration",
     "ModuleGraph appends re-exports instead of deleting existing ones"},
    {"ObjectPattern",
     "mutators edit bound defaults and inputs instead of destructuring shape"},
    {"ArrayPattern",
     "mutators edit bound defaults and inputs instead of destructuring shape"},
    {"RestElement",
     "mutators leave rest binding structure intact to keep valid syntax"},
    {"CatchClause", "mutators edit the catch body rather than the clause node"},
    {"ImportAttribute",
     "ModuleGraph creates attributes with new JSON imports only"},
    {"ImportSpecifier", "ModuleGraph creates specifiers with new imports only"},
    {"ExportSpecifier", "ModuleGraph creates specifiers with new exports only"},
};

const char* ValueTypeKindName(wasm::ValueTypeKind kind) {
  using K = wasm::ValueTypeKind;
  switch (kind) {
    case K::kVoid:
      return "void";
    case K::kI32:
      return "i32";
    case K::kI64:
      return "i64";
    case K::kF32:
      return "f32";
    case K::kF64:
      return "f64";
    case K::kV128:
      return "v128";
    case K::kI8:
      return "i8";
    case K::kI16:
      return "i16";
    case K::kF16:
      return "f16";
    case K::kFuncRef:
      return "funcref";
    case K::kExternRef:
      return "externref";
    case K::kAnyRef:
      return "anyref";
    case K::kEqRef:
      return "eqref";
    case K::kI31Ref:
      return "i31ref";
    case K::kStructRef:
      return "structref";
    case K::kArrayRef:
      return "arrayref";
    case K::kExnRef:
      return "exnref";
    case K::kContRef:
      return "contref";
    case K::kWaitqueueRef:
      return "waitqueueref";
    case K::kNoneRef:
      return "noneref";
    case K::kNoFuncRef:
      return "nofuncref";
    case K::kNoExternRef:
      return "noexternref";
    case K::kNoExnRef:
      return "noexnref";
    case K::kNoContRef:
      return "nocontref";
    case K::kNoWaitqueueRef:
      return "nowaitqueueref";
    case K::kStringRef:
      return "stringref";
    case K::kStringViewWtf8:
      return "stringview_wtf8";
    case K::kStringViewWtf16:
      return "stringview_wtf16";
    case K::kStringViewIter:
      return "stringview_iter";
    case K::kExternString:
      return "externstring";
    case K::kIndexedRef:
      return "indexedref";
    case K::kTop:
      return "top";
    case K::kBottom:
      return "bottom";
  }
  return "unknown";
}

constexpr wasm::ValueTypeKind kAllValueTypeKinds[] = {
    wasm::ValueTypeKind::kVoid,
    wasm::ValueTypeKind::kI32,
    wasm::ValueTypeKind::kI64,
    wasm::ValueTypeKind::kF32,
    wasm::ValueTypeKind::kF64,
    wasm::ValueTypeKind::kV128,
    wasm::ValueTypeKind::kI8,
    wasm::ValueTypeKind::kI16,
    wasm::ValueTypeKind::kF16,
    wasm::ValueTypeKind::kFuncRef,
    wasm::ValueTypeKind::kExternRef,
    wasm::ValueTypeKind::kAnyRef,
    wasm::ValueTypeKind::kEqRef,
    wasm::ValueTypeKind::kI31Ref,
    wasm::ValueTypeKind::kStructRef,
    wasm::ValueTypeKind::kArrayRef,
    wasm::ValueTypeKind::kExnRef,
    wasm::ValueTypeKind::kContRef,
    wasm::ValueTypeKind::kWaitqueueRef,
    wasm::ValueTypeKind::kNoneRef,
    wasm::ValueTypeKind::kNoFuncRef,
    wasm::ValueTypeKind::kNoExternRef,
    wasm::ValueTypeKind::kNoExnRef,
    wasm::ValueTypeKind::kNoContRef,
    wasm::ValueTypeKind::kNoWaitqueueRef,
    wasm::ValueTypeKind::kStringRef,
    wasm::ValueTypeKind::kStringViewWtf8,
    wasm::ValueTypeKind::kStringViewWtf16,
    wasm::ValueTypeKind::kStringViewIter,
    wasm::ValueTypeKind::kExternString,
    wasm::ValueTypeKind::kIndexedRef,
    wasm::ValueTypeKind::kTop,
    wasm::ValueTypeKind::kBottom,
};

const char* TypeDefKindName(wasm::TypeDefKind kind) {
  switch (kind) {
    case wasm::TypeDefKind::kFunction:
      return "function";
    case wasm::TypeDefKind::kStruct:
      return "struct";
    case wasm::TypeDefKind::kArray:
      return "array";
    case wasm::TypeDefKind::kCont:
      return "cont";
  }
  return "unknown";
}

constexpr wasm::TypeDefKind kAllTypeDefKinds[] = {
    wasm::TypeDefKind::kFunction,
    wasm::TypeDefKind::kStruct,
    wasm::TypeDefKind::kArray,
    wasm::TypeDefKind::kCont,
};

std::string JoinNames(const std::vector<std::string>& items, size_t limit = 0) {
  std::string out;
  const size_t n = (limit > 0 && items.size() > limit) ? limit : items.size();
  for (size_t i = 0; i < n; ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += items[i];
  }
  if (n < items.size()) {
    out += StringPrintf(" (+%zu more)", items.size() - n);
  }
  return out;
}

template <typename T, size_t N>
bool HasExclusion(const ExcludedItem<T> (&list)[N], const T& value) {
  for (const auto& entry : list) {
    if constexpr (std::is_same_v<T, const char*>) {
      if (std::string_view(entry.item) == value && entry.reason != nullptr &&
          entry.reason[0] != '\0') {
        return true;
      }
    } else {
      if (entry.item == value && entry.reason != nullptr &&
          entry.reason[0] != '\0') {
        return true;
      }
    }
  }
  return false;
}

std::string FormatOpcodeClassSig(const wasm::OpcodeClass& cls) {
  std::string out = "(";
  for (size_t i = 0; i < cls.params.size(); ++i) {
    if (i > 0) {
      out += ",";
    }
    out += cls.params[i].ToString();
  }
  out += ")->(";
  for (size_t i = 0; i < cls.results.size(); ++i) {
    if (i > 0) {
      out += ",";
    }
    out += cls.results[i].ToString();
  }
  out += ")";
  return out;
}

void RecordValueTypes(const wasm::ModuleAnalysis& a,
                      std::set<wasm::ValueTypeKind>* seen_vt) {
  auto add = [&](const wasm::ValueType& vt) { seen_vt->insert(vt.kind); };
  for (const wasm::TypeDefInfo& td : a.types) {
    for (const auto& p : td.params) add(p);
    for (const auto& r : td.results) add(r);
    for (const auto& f : td.fields) add(f.type);
    if (td.kind == wasm::TypeDefKind::kArray) {
      add(td.element_type);
    }
  }
  for (const auto& g : a.globals) add(g.type);
  for (const auto& t : a.tables) add(t.element_type);
  for (const auto& tag : a.tags) {
    for (const auto& p : tag.params) add(p);
    for (const auto& r : tag.results) add(r);
  }
  for (const auto& e : a.elem_segments) add(e.type);
  for (const auto& fn : a.functions) {
    for (const auto& p : fn.params) add(p);
    for (const auto& r : fn.results) add(r);
    for (const auto& l : fn.locals) add(l);
    for (const auto& s : fn.stack_pool) add(s);
  }
}

bool GenerateWasmSample(Generator* gen, const GeneratorSet& generators,
                        const Environment& env, uint64_t seed,
                        std::vector<std::vector<uint8_t>>* modules) {
  Random rng(seed);
  auto tree = std::make_unique<fast::Tree>();
  tree->set_root(tree->New<fast::Program>());
  Builder builder(tree.get(), &rng, &env);
  GenContext ctx(builder, generators, env);
  ctx.natives = true;
  std::vector<fast::Statement*> stmts;
  ctx.out = &stmts;
  if (!gen->Generate(ctx, &stmts) || stmts.empty()) {
    return false;
  }
  auto* root = tree->root()->Cast<fast::Program>();
  root->body.insert(root->body.end(), stmts.begin(), stmts.end());
  fast::Walk(tree->root(), [&](fast::Node* n) {
    if (auto* w = n->As<fast::WasmBytesLiteral>()) {
      modules->push_back(w->bytes);
    }
    return true;
  });
  return !modules->empty();
}

std::map<std::string, int> CountOpcodesByFamily() {
  std::map<std::string, int> counts;
  for (const auto& info : wasm::AllV8Opcodes()) {
    counts[wasm::OpcodeFamilyName(info.opcode)]++;
  }
  return counts;
}

void CheckWasmGeneratorCoverage(Checker* checker) {
  ScopedTunableRestore restore;
  std::string err;
  const bool tun_ok =
      restore.Set("generators.WasmModule.gc_type_probability", 0.55, &err) &&
      restore.Set("generators.WasmModule.imported_memory_probability", 0.5,
                  &err) &&
      restore.Set("generators.WasmModule.js_string_builtins_probability", 0.2,
                  &err) &&
      restore.Set("generators.WasmModule.memory_probability", 0.65, &err) &&
      restore.Set("generators.WasmModule.shared_memory_probability", 0.45,
                  &err) &&
      restore.Set("generators.WasmModule.simd_type_probability", 0.45, &err) &&
      restore.Set("generators.WasmModule.table64_probability", 0.4, &err) &&
      restore.Set("generators.WasmModule.stringref_probability", 0.5, &err) &&
      restore.Set("generators.WasmModule.noexnref_probability", 0.5, &err) &&
      restore.Set("generators.WasmModule.elem_drop_probability", 0.5, &err) &&
      restore.Set("generators.WasmModule.unreachable_probability", 0.5, &err);
  if (!tun_ok) {
    checker->Check("coverage wasm gen: configure tunables", false, err);
    return;
  }

  auto generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();
  Generator* wm = generators->Find("WasmModule");
  Generator* v8m = generators->Find("V8WasmModule");
  if (wm == nullptr || v8m == nullptr) {
    checker->Check("coverage wasm gen: locate Wasm generators", false,
                   "missing WasmModule or V8WasmModule");
    return;
  }

  std::set<uint8_t> seen_sections;
  std::set<wasm::TypeDefKind> seen_td;
  std::set<wasm::ValueTypeKind> seen_vt;
  std::unordered_set<uint32_t> seen_ops;
  std::set<std::string> seen_families;
  int total_modules = 0;

  auto sample = [&](Generator* g, uint64_t seed_base, int count) {
    for (int i = 0; i < count; ++i) {
      std::vector<std::vector<uint8_t>> mods;
      if (!GenerateWasmSample(g, *generators, env,
                              seed_base + static_cast<uint64_t>(i), &mods)) {
        continue;
      }
      for (const auto& bytes : mods) {
        auto a = wasm::AnalyzeModule(bytes);
        if (a == nullptr) {
          continue;
        }
        total_modules++;
        for (const auto& sec : a->sections) {
          seen_sections.insert(sec.id);
        }
        for (const auto& td : a->types) {
          seen_td.insert(td.kind);
        }
        RecordValueTypes(*a, &seen_vt);
        std::unordered_map<uint32_t, uint64_t> counts;
        if (wasm::CountModuleOpcodes(bytes, &counts, nullptr)) {
          for (const auto& [op, c] : counts) {
            if (c > 0) {
              seen_ops.insert(op);
              seen_families.insert(wasm::OpcodeFamilyName(op));
            }
          }
        }
      }
    }
  };

  const bool has_v8_gen = wasm::HasV8RandomModuleGenerator();
  sample(wm, 0x510000ull, kWasmGenSamples);
  if (has_v8_gen) {
    sample(v8m, 0x520000ull, kWasmGenSamples);
  }

  const uint32_t kRequiredOpcodes[] = {
      wasm::kOpElemDrop,     wasm::kOpUnreachable,   wasm::kOpStringConst,
      wasm::kOpStringAsWtf8, wasm::kOpStringAsWtf16, wasm::kOpStringAsIter,
  };
  std::vector<std::string> miss_req;
  for (uint32_t op : kRequiredOpcodes) {
    if (!seen_ops.contains(op)) {
      miss_req.emplace_back(wasm::OpcodeName(op));
    }
  }
  checker->Check(
      "coverage wasm gen: optional `WasmModule` opcodes appear when enabled",
      miss_req.empty(),
      miss_req.empty()
          ? StringPrintf("%zu/%zu opcodes", std::size(kRequiredOpcodes),
                         std::size(kRequiredOpcodes))
          : "missing: " + JoinNames(miss_req));

  if (!has_v8_gen) {
    checker->Check(
        "coverage wasm gen: skips combined V8WasmModule matrix when "
        "V8_WASM_RANDOM_FUZZERS is off",
        total_modules > 0,
        StringPrintf("%d WasmModule modules", total_modules));
    return;
  }

  std::vector<std::string> miss_sec;
  for (uint8_t id = 0; id < kNumWasmSections; ++id) {
    if (!seen_sections.contains(id)) {
      miss_sec.push_back(StringPrintf("%u(%s)", id, wasm::SectionName(id)));
    }
  }
  checker->Check(
      "coverage wasm gen: all 15 sections appear in generated modules",
      miss_sec.empty(),
      miss_sec.empty()
          ? StringPrintf("%zu/%u across %d modules", seen_sections.size(),
                         kNumWasmSections, total_modules)
          : "missing: " + JoinNames(miss_sec));

  std::vector<std::string> miss_td;
  std::vector<std::string> stale_td;
  for (wasm::TypeDefKind k : kAllTypeDefKinds) {
    const bool seen = seen_td.contains(k);
    const bool excl = HasExclusion(kExcludedGenTypeDefs, k);
    if (!seen && !excl) {
      miss_td.emplace_back(TypeDefKindName(k));
    } else if (seen && excl) {
      stale_td.emplace_back(TypeDefKindName(k));
    }
  }
  checker->Check(
      "coverage wasm gen: every typedef kind is emitted or excluded",
      miss_td.empty() && stale_td.empty(),
      miss_td.empty() && stale_td.empty()
          ? StringPrintf("%zu emitted + %zu excluded = %zu total",
                         seen_td.size(), std::size(kExcludedGenTypeDefs),
                         std::size(kAllTypeDefKinds))
          : StringPrintf("missing=[%s] stale=[%s]", JoinNames(miss_td).c_str(),
                         JoinNames(stale_td).c_str()));

  std::vector<std::string> miss_vt;
  std::vector<std::string> stale_vt;
  for (wasm::ValueTypeKind k : kAllValueTypeKinds) {
    const bool seen = seen_vt.contains(k);
    const bool excl = HasExclusion(kExcludedGenValueTypes, k);
    if (!seen && !excl) {
      miss_vt.emplace_back(ValueTypeKindName(k));
    } else if (seen && excl) {
      stale_vt.emplace_back(ValueTypeKindName(k));
    }
  }
  checker->Check(
      "coverage wasm gen: every value type kind is emitted or excluded",
      miss_vt.empty() && stale_vt.empty(),
      miss_vt.empty() && stale_vt.empty()
          ? StringPrintf("%zu emitted + %zu excluded = %zu total",
                         seen_vt.size(), std::size(kExcludedGenValueTypes),
                         std::size(kAllValueTypeKinds))
          : StringPrintf("missing=[%s] stale=[%s]", JoinNames(miss_vt).c_str(),
                         JoinNames(stale_vt).c_str()));

  const std::map<std::string, int> fam_totals = CountOpcodesByFamily();
  size_t non_empty_fams = 0;
  std::vector<std::string> miss_fam;
  std::vector<std::string> stale_fam;
  for (const char* fam : wasm::AllOpcodeFamilies()) {
    auto it = fam_totals.find(fam);
    if (it == fam_totals.end() || it->second == 0) {
      continue;
    }
    non_empty_fams++;
    const bool seen = seen_families.contains(fam);
    const bool excl = HasExclusion(kExcludedGenOpcodeFamilies, fam);
    if (!seen && !excl) {
      miss_fam.emplace_back(fam);
    } else if (seen && excl) {
      stale_fam.emplace_back(fam);
    }
  }
  std::unordered_set<uint32_t> excl_ops;
  for (const auto& e : wasm::AllExcludedSynthOpcodes()) {
    excl_ops.insert(e.opcode);
  }
  size_t non_excl_ops = 0;
  size_t seen_non_excl_ops = 0;
  std::vector<std::string> miss_core_ops;
  for (const auto& info : wasm::AllV8Opcodes()) {
    if (excl_ops.contains(info.opcode)) {
      continue;
    }
    non_excl_ops++;
    if (seen_ops.contains(info.opcode)) {
      seen_non_excl_ops++;
      continue;
    }
    const std::string_view fam = wasm::OpcodeFamilyName(info.opcode);
    if (fam != "stringref" && fam != "experimental_or_other") {
      miss_core_ops.emplace_back(wasm::OpcodeName(info.opcode));
    }
  }
  checker->Check(
      "coverage wasm gen: every non-empty opcode family is emitted or excluded",
      miss_fam.empty() && stale_fam.empty(),
      miss_fam.empty() && stale_fam.empty()
          ? StringPrintf("%zu emitted + %zu excluded = %zu non-empty "
                         "(%zu/%zu non-excl opcodes, %zu unseen outside "
                         "stringref/experimental: %s)",
                         seen_families.size(),
                         std::size(kExcludedGenOpcodeFamilies), non_empty_fams,
                         seen_non_excl_ops, non_excl_ops, miss_core_ops.size(),
                         JoinNames(miss_core_ops).c_str())
          : StringPrintf("missing=[%s] stale=[%s]", JoinNames(miss_fam).c_str(),
                         JoinNames(stale_fam).c_str()));
}

struct NodeSnap {
  fast::NodeKind kind = fast::NodeKind::kProgram;
  std::vector<uint32_t> children;
  std::string text;
};

using TreeSnap = std::unordered_map<uint32_t, NodeSnap>;

TreeSnap SnapshotTree(fast::Tree* tree) {
  TreeSnap snap;
  fast::PrintOptions opts;
  opts.pretty = false;
  fast::Walk(tree->root(), [&](fast::Node* n) {
    NodeSnap s;
    s.kind = n->kind;
    fast::ForEachChild(n, [&](fast::Node* c) {
      if (c != nullptr) {
        s.children.push_back(c->id);
      }
    });
    s.text = fast::Print(n, opts);
    snap.emplace(n->id, std::move(s));
    return true;
  });
  return snap;
}

void DiffSnapshots(const TreeSnap& before, const TreeSnap& after,
                   std::vector<bool>* removed, std::vector<bool>* in_place,
                   std::vector<bool>* inserted) {
  for (const auto& [id, bs] : before) {
    const size_t k = static_cast<size_t>(bs.kind);
    auto it = after.find(id);
    if (it == after.end()) {
      (*removed)[k] = true;
      continue;
    }
    const NodeSnap& as = it->second;
    if (bs.kind != as.kind || bs.children != as.children) {
      (*in_place)[k] = true;
      continue;
    }
    if (bs.text != as.text) {
      bool any_child_text_changed = false;
      for (uint32_t cid : bs.children) {
        auto bit = before.find(cid);
        auto ait = after.find(cid);
        if (bit == before.end() || ait == after.end() ||
            bit->second.text != ait->second.text) {
          any_child_text_changed = true;
          break;
        }
      }
      if (!any_child_text_changed) {
        (*in_place)[k] = true;
      }
    }
  }
  for (const auto& [id, as] : after) {
    if (!before.contains(id)) {
      (*inserted)[static_cast<size_t>(as.kind)] = true;
    }
  }
}

void CheckFastMutatorCoverage(Checker* checker) {
  // Script covering every non-module FAST node kind.
  const std::string rich_script = R"JS(
;
debugger;
let a = 1;
const b = true;
var c = null;
let big = 2n;
let str = "hello";
let re = /ab+/gi;
let arr = [1, ...[2, 3]];
let obj = {x: 1, y: 2, get z() { return this.x; }, m(p = 4) { return p; }};
with (obj) { a = x + 1; }
function tag(s, v) { return s[0] + v; }
let tpl = `v=${a}`;
let tt = tag`v=${a}`;
let chain = obj?.x;
let cond = b ? a : 0;
let bin = a + 2;
let log = b && true;
let un = -a;
let upd = a++;
let seq = (a = 3, a + 1);
let fn = function(p, ...rest) { return p + rest.length; };
let af = (q) => q * 2;
let [d0, d1 = 5, ...drest] = [10, 20, 30];
let {x: ox, y: oy = 6, ...orest} = obj;
let call_r = fn(1, 2, 3);
let new_r = new Date(0);
function* gen(k) { yield k; }
async function afn(p) { return await p; }
function meta_f() { return new.target; }
class Base { base_m() { return 1; } }
class Sub extends Base {
  #priv = 7;
  pub = 8;
  static { let s = 9; }
  constructor() { super(); }
  sub_m() { return super.base_m() + this.#priv; }
}
const CExpr = class { k() { return 2; } };
if (b) { a = 4; } else { a = 5; }
switch (a) { case 4: break; default: a = 6; }
lbl: { for (let i = 0; i < 2; i++) { if (i === 0) continue; break lbl; } }
for (let k in obj) { str = k; }
for (const v of arr) { a = v; }
while (a > 10) { a--; }
do { a++; } while (a < 0);
try { throw new Error("e"); } catch (err) { a = 0; } finally { a = 1; }
let nc = %GetOptimizationStatus(fn);
let wb = new Uint8Array([0,97,115,109,1,0,0,0,1,5,1,96,0,1,127,3,2,1,0,10,6,1,4,0,65,1,11]);
)JS";

  const std::string rich_bundle =
      "// JS_BUNDLE_MODULE:data.json\n"
      "{\"ok\":true}\n"
      "// JS_BUNDLE_MODULE:dep.mjs\n"
      "export let count = 1;\n"
      "export function inc() { return ++count; }\n"
      "export default function () { return import.meta.url; }\n"
      "// JS_BUNDLE_MODULE_ENTRYPOINT:entry.mjs\n"
      "import defFn, { count, inc as step } from './dep.mjs';\n"
      "import data from './data.json' with { type: 'json' };\n"
      "export * as reexp from './dep.mjs';\n"
      "export { count as exposed };\n"
      "export default step();\n"
      "const dyn = import('./dep.mjs');\n";

  auto p_script = Program::Parse(rich_script, {}, nullptr);
  auto p_bundle = Program::Parse(rich_bundle, {}, nullptr);
  if (p_script == nullptr || p_bundle == nullptr) {
    checker->Check("coverage fast mut: parse seed programs", false,
                   "seed parse failed");
    return;
  }

  std::vector<std::shared_ptr<Program>> seeds = {p_script, p_bundle};
  std::vector<TreeSnap> snaps;
  std::vector<bool> seed_kinds(fast::kNumNodeKinds, false);
  for (const auto& s : seeds) {
    auto copy = s->CopyTree();
    snaps.push_back(SnapshotTree(copy.get()));
    for (const auto& [id, ns] : snaps.back()) {
      seed_kinds[static_cast<size_t>(ns.kind)] = true;
    }
  }
  std::vector<std::string> missing_seed;
  for (int i = 0; i < fast::kNumNodeKinds; ++i) {
    if (!seed_kinds[static_cast<size_t>(i)]) {
      missing_seed.emplace_back(
          fast::NodeKindName(static_cast<fast::NodeKind>(i)));
    }
  }
  checker->Check(
      "coverage fast mut: seeds cover every FAST node kind",
      missing_seed.empty(),
      missing_seed.empty()
          ? StringPrintf("%d/%d", fast::kNumNodeKinds, fast::kNumNodeKinds)
          : JoinNames(missing_seed));

  ScopedTunableRestore restore;
  std::string tun_err;
  if (!(restore.Set("mutators.WasmModuleEdit.custom_section_weight", 1.0,
                    &tun_err) &&
        restore.Set("mutators.WasmModuleEdit.stringref_weight", 1.0,
                    &tun_err) &&
        restore.Set("mutators.WasmModuleEdit.subtype_gap_weight", 1.0,
                    &tun_err) &&
        restore.Set("mutators.WasmModuleEdit.table_memory_start_weight", 1.0,
                    &tun_err))) {
    checker->Check("coverage fast mut: configure tunables", false, tun_err);
    return;
  }

  auto mutators = MutatorSet::CreateDefault();
  auto generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();

  std::vector<bool> removed(fast::kNumNodeKinds, false);
  std::vector<bool> in_place(fast::kNumNodeKinds, false);
  std::vector<bool> inserted(fast::kNumNodeKinds, false);
  std::vector<bool> mg_inserted(fast::kNumNodeKinds, false);

  for (Mutator* m : mutators->candidates()) {
    if (m->runtime_assisted()) {
      continue;
    }
    const bool is_mg = (m->name() == "ModuleGraph");
    for (size_t si = 0; si < seeds.size(); ++si) {
      const auto& seed = seeds[si];
      const auto& partner = seeds[(si + 1) % seeds.size()];
      for (int i = 0; i < kMutatorNodeSamples; ++i) {
        Random rng(0x610000ull + Program::HashSource(m->name()) + si * 1000 +
                   static_cast<uint64_t>(i));
        std::string detail;
        auto out = ApplyMutation(*m, *seed, partner, rng, env, *generators, 1,
                                 &detail);
        if (out == nullptr) {
          continue;
        }
        TreeSnap after = SnapshotTree(out.get());
        DiffSnapshots(snaps[si], after, &removed, &in_place,
                      is_mg ? &mg_inserted : &inserted);
      }
    }
  }
  for (int i = 0; i < fast::kNumNodeKinds; ++i) {
    if (mg_inserted[static_cast<size_t>(i)]) {
      inserted[static_cast<size_t>(i)] = true;
    }
  }

  std::vector<std::string> mg_miss;
  for (const char* mk :
       {"BundleModule", "ImportAttribute", "ImportDeclaration",
        "ImportSpecifier", "ExportNamedDeclaration", "ExportSpecifier",
        "ExportDefaultDeclaration", "ExportAllDeclaration"}) {
    for (int i = 0; i < fast::kNumNodeKinds; ++i) {
      if (std::string_view(
              fast::NodeKindName(static_cast<fast::NodeKind>(i))) == mk &&
          !mg_inserted[static_cast<size_t>(i)]) {
        mg_miss.emplace_back(mk);
      }
    }
  }
  checker->Check("coverage fast mut: ModuleGraph produces all 8 module kinds",
                 mg_miss.empty(), JoinNames(mg_miss));

  std::vector<std::string> miss_any;
  std::vector<std::string> miss_direct;
  std::vector<std::string> stale_indirect;
  size_t direct_count = 0;
  for (int i = 0; i < fast::kNumNodeKinds; ++i) {
    const char* name = fast::NodeKindName(static_cast<fast::NodeKind>(i));
    const size_t k = static_cast<size_t>(i);
    const bool direct = removed[k] || in_place[k];
    if (direct) {
      direct_count++;
    }
    if (!direct && !inserted[k]) {
      miss_any.emplace_back(name);
    }
    const bool listed = HasExclusion(kIndirectFastNodeKinds, name);
    if (!direct && !listed) {
      miss_direct.emplace_back(name);
    } else if (direct && listed) {
      stale_indirect.emplace_back(name);
    }
  }
  checker->Check(
      "coverage fast mut: every FAST node kind is changed or inserted",
      miss_any.empty(),
      miss_any.empty() ? StringPrintf("%d/%d kinds", fast::kNumNodeKinds,
                                      fast::kNumNodeKinds)
                       : "missing: " + JoinNames(miss_any));
  checker->Check(
      "coverage fast mut: every non-direct node kind is listed with a reason",
      miss_direct.empty() && stale_indirect.empty(),
      miss_direct.empty() && stale_indirect.empty()
          ? StringPrintf("%zu direct + %zu indirect = %d total", direct_count,
                         std::size(kIndirectFastNodeKinds), fast::kNumNodeKinds)
          : StringPrintf("missing=[%s] stale=[%s]",
                         JoinNames(miss_direct).c_str(),
                         JoinNames(stale_indirect).c_str()));
}

using SectionMap = std::map<uint8_t, std::vector<std::vector<uint8_t>>>;

SectionMap SnapshotSections(const std::vector<uint8_t>& bytes,
                            const wasm::ModuleAnalysis& a) {
  SectionMap out;
  for (const auto& s : a.sections) {
    out[s.id].emplace_back(bytes.begin() + s.payload_offset,
                           bytes.begin() + s.payload_offset + s.payload_size);
  }
  return out;
}

std::vector<uint8_t> BuildRichWasmFixture() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  AppendWasmSection(
      &mod, 1,
      {
          0x01, 0x4e, 0x08, 0x50, 0x00, 0x5f, 0x02, 0x7f, 0x01, 0x78,
          0x00, 0x4f, 0x01, 0x00, 0x5f, 0x03, 0x7f, 0x01, 0x78, 0x00,
          0x63, 0x00, 0x01, 0x5e, 0x77, 0x01, 0x5e, 0x6e, 0x01, 0x60,
          0x00, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x0d, 0x7f,
          0x7e, 0x7d, 0x7c, 0x7b, 0x70, 0x6f, 0x6e, 0x6d, 0x6c, 0x63,
          0x00, 0x63, 0x02, 0x63, 0x03, 0x01, 0x7f, 0x5e, 0x70, 0x01,
      });
  AppendWasmSection(&mod, 3, {0x03, 0x04, 0x05, 0x06});
  AppendWasmSection(&mod, 4,
                    {0x02, 0x70, 0x01, 0x04, 0x10, 0x6f, 0x01, 0x04, 0x10});
  AppendWasmSection(&mod, 5, {0x03, 0x00, 0x01, 0x03, 0x01, 0x02, 0x04, 0x01});
  AppendWasmSection(&mod, 13, {0x01, 0x00, 0x04});
  AppendWasmSection(&mod, 6, {0x04, 0x7f, 0x01, 0x41, 0x07, 0x0b, 0x7e, 0x01,
                              0x42, 0x00, 0x0b, 0x7d, 0x01, 0x43, 0x00, 0x00,
                              0x00, 0x00, 0x0b, 0x6e, 0x01, 0xd0, 0x6e, 0x0b});
  AppendWasmSection(&mod, 9,
                    {0x03, 0x00, 0x41, 0x00, 0x0b, 0x02, 0x00, 0x01, 0x03, 0x00,
                     0x02, 0x00, 0x01, 0x01, 0x00, 0x02, 0x00, 0x01});
  AppendWasmSection(&mod, 12, {0x01});
  std::vector<uint8_t> code = {0x03};
  AppendWasmCodeBody(&code, {0x00, 0x0b});
  AppendWasmCodeBody(&code, {0x00, 0x20, 0x00, 0x0b});
  // Include scalar and `v128` leaves for `WasmInsert`.
  AppendWasmCodeBody(&code, {0x00, 0x20, 0x01, 0x1a, 0x20, 0x02, 0x1a, 0x20,
                             0x03, 0x1a, 0x20, 0x04, 0x1a, 0x20, 0x00, 0x0b});
  AppendWasmSection(&mod, 10, code);
  AppendWasmSection(&mod, 11, {0x01, 0x01, 0x04, 0x01, 0x02, 0x03, 0x04});
  return mod;
}

std::vector<uint8_t> BuildV128LeafFixture() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  // Function `(v128, i32, i64, f32, f64) -> (v128)` with 1 `v128` leaf.
  AppendWasmSection(
      &mod, 1, {0x01, 0x60, 0x05, 0x7b, 0x7f, 0x7e, 0x7d, 0x7c, 0x01, 0x7b});
  AppendWasmSection(&mod, 3, {0x01, 0x00});
  AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x20, 0x00, 0x0b});
  return mod;
}

std::vector<uint8_t> BuildStringRefFixture() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  AppendWasmSection(&mod, 1, {0x03, 0x5e, 0x78, 0x01, 0x5e, 0x77, 0x01, 0x60,
                              0x08, 0x7f, 0x67, 0x64, 0x67, 0x66, 0x60, 0x61,
                              0x63, 0x00, 0x63, 0x01, 0x01, 0x7f});
  AppendWasmSection(&mod, 3, {0x01, 0x02});
  AppendWasmSection(&mod, 5, {0x01, 0x00, 0x01});
  AppendWasmSection(&mod, 14,
                    {0x00, 0x02, 0x03, 'f', 'o', 'o', 0x03, 'b', 'a', 'r'});
  AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x20, 0x00, 0x0b});
  return mod;
}

std::vector<uint8_t> BuildFp16Fixture() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  AppendWasmSection(&mod, 1, {0x01, 0x60, 0x03, 0x7f, 0x7d, 0x7b, 0x01, 0x7d});
  AppendWasmSection(&mod, 3, {0x01, 0x00});
  AppendWasmSection(&mod, 5, {0x01, 0x00, 0x01});
  std::vector<uint8_t> code = {0x01};
  AppendWasmCodeBody(
      &code, {0x00, 0x20, 0x01, 0xfd, 0xa0, 0x02, 0x1a, 0x20, 0x01, 0x0b});
  AppendWasmSection(&mod, 10, code);
  return mod;
}

std::vector<uint8_t> BuildCustomDescFixture() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  AppendWasmSection(&mod, 1, {0x02, 0x4e, 0x02, 0x4d, 0x01, 0x5f, 0x01, 0x7f,
                              0x01, 0x4c, 0x00, 0x5f, 0x00, 0x60, 0x02, 0x63,
                              0x62, 0x01, 0x63, 0x00, 0x01, 0x7f});
  AppendWasmSection(&mod, 3, {0x01, 0x02});
  AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x41, 0x00, 0x0b});
  return mod;
}

void CheckWasmMutatorCoverage(Checker* checker) {
  ScopedTunableRestore restore;
  std::string tun_err;
  if (!(restore.Set("mutators.WasmModuleEdit.custom_section_weight", 1.0,
                    &tun_err) &&
        restore.Set("mutators.WasmModuleEdit.stringref_weight", 1.0,
                    &tun_err) &&
        restore.Set("mutators.WasmModuleEdit.subtype_gap_weight", 1.0,
                    &tun_err) &&
        restore.Set("mutators.WasmModuleEdit.table_memory_start_weight", 2.0,
                    &tun_err) &&
        restore.Set("wasm.synth.inner_legacy_try_weight", 4.0, &tun_err) &&
        restore.Set("wasm.synth.void_legacy_try_weight", 4.0, &tun_err) &&
        restore.Set("wasm.synth.inner_wide_weight", 5.0, &tun_err) &&
        restore.Set("wasm.synth.void_wide_weight", 4.0, &tun_err))) {
    checker->Check("coverage wasm mut: configure tunables", false, tun_err);
    return;
  }

  auto mutators = MutatorSet::CreateDefault();
  auto generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();
  Mutator* w_edit = mutators->Find("WasmModuleEdit");
  Mutator* w_ins = mutators->Find("WasmInsert");
  if (w_edit == nullptr || w_ins == nullptr) {
    checker->Check("coverage wasm mut: locate Wasm mutators", false,
                   "missing WasmModuleEdit or WasmInsert");
    return;
  }

  const std::vector<std::vector<uint8_t>> fixtures = {
      BuildRichWasmFixture(),
      BuildStringRefFixture(),
      BuildFp16Fixture(),
      BuildCustomDescFixture(),
  };

  std::set<uint8_t> changed_sections;
  std::unordered_set<uint32_t> changed_ops;
  int invalid_fixtures = 0;

  auto run_mut = [&](Mutator* m, const std::vector<uint8_t>& base_bytes,
                     int trials, uint64_t seed_base) {
    auto base_a = wasm::AnalyzeModule(base_bytes);
    auto prog = WrapWasmBytesProgram(base_bytes);
    if (base_a == nullptr || prog == nullptr) {
      invalid_fixtures++;
      return;
    }
    const SectionMap base_secs = SnapshotSections(base_bytes, *base_a);
    std::unordered_map<uint32_t, uint64_t> base_ops;
    wasm::CountModuleOpcodes(base_bytes, &base_ops, nullptr);
    for (int i = 0; i < trials; ++i) {
      Random rng(seed_base + static_cast<uint64_t>(i));
      std::string detail;
      auto out =
          ApplyMutation(*m, *prog, nullptr, rng, env, *generators, 1, &detail);
      if (out == nullptr) {
        continue;
      }
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      if (lit == nullptr) {
        continue;
      }
      auto after_a = wasm::AnalyzeModule(lit->bytes);
      if (after_a == nullptr) {
        continue;
      }
      const SectionMap after_secs = SnapshotSections(lit->bytes, *after_a);
      for (uint8_t id = 0; id < kNumWasmSections; ++id) {
        auto bit = base_secs.find(id);
        auto ait = after_secs.find(id);
        const bool bhas = bit != base_secs.end();
        const bool ahas = ait != after_secs.end();
        if (bhas != ahas || (bhas && bit->second != ait->second)) {
          changed_sections.insert(id);
        }
      }
      std::unordered_map<uint32_t, uint64_t> after_ops;
      if (wasm::CountModuleOpcodes(lit->bytes, &after_ops, nullptr)) {
        for (const auto& [op, c] : after_ops) {
          auto bit = base_ops.find(op);
          if (bit == base_ops.end() || bit->second != c) {
            changed_ops.insert(op);
          }
        }
        for (const auto& [op, c] : base_ops) {
          if (c > 0 && !after_ops.contains(op)) {
            changed_ops.insert(op);
          }
        }
      }
    }
  };

  for (size_t fi = 0; fi < fixtures.size(); ++fi) {
    run_mut(w_edit, fixtures[fi], 160, 0x710000ull + fi * 10000);
    run_mut(w_ins, fixtures[fi], fi == 0 ? 3000 : 300,
            0x720000ull + fi * 10000);
  }
  {
    // Focus leaf replacement on `v128` so all 4 scalar-to-`v128` splat classes
    // appear quickly.
    ScopedTunableRestore v128_focus;
    if (!(v128_focus.Set("mutators.WasmInsert.void_weight", 0.0, &tun_err) &&
          v128_focus.Set("mutators.WasmInsert.transform_weight", 0.0,
                         &tun_err) &&
          v128_focus.Set("mutators.WasmInsert.wrap_weight", 0.0, &tun_err) &&
          v128_focus.Set("mutators.WasmInsert.replace_weight", 10.0,
                         &tun_err) &&
          v128_focus.Set("wasm.synth.leaf_chance", 0.0, &tun_err))) {
      checker->Check("coverage wasm mut: configure v128 tunables", false,
                     tun_err);
      return;
    }
    run_mut(w_ins, BuildV128LeafFixture(), 1500, 0x790000ull);
  }
  checker->Check("coverage wasm mut: all seed fixtures decode cleanly",
                 invalid_fixtures == 0,
                 StringPrintf("invalid=%d", invalid_fixtures));

  std::vector<std::string> miss_sec;
  std::vector<std::string> stale_sec;
  for (uint8_t id = 0; id < kNumWasmSections; ++id) {
    const bool seen = changed_sections.contains(id);
    const bool excl = HasExclusion(kExcludedMutSections, id);
    if (!seen && !excl) {
      miss_sec.push_back(StringPrintf("%u(%s)", id, wasm::SectionName(id)));
    } else if (seen && excl) {
      stale_sec.push_back(StringPrintf("%u(%s)", id, wasm::SectionName(id)));
    }
  }
  checker->Check(
      "coverage wasm mut: every section is changed or excluded",
      miss_sec.empty() && stale_sec.empty(),
      miss_sec.empty() && stale_sec.empty()
          ? StringPrintf("%zu changed + %zu excluded = %u total",
                         changed_sections.size(),
                         std::size(kExcludedMutSections), kNumWasmSections)
          : StringPrintf("missing=[%s] stale=[%s]", JoinNames(miss_sec).c_str(),
                         JoinNames(stale_sec).c_str()));

  const auto& classes = wasm::AllOpcodeClasses();
  size_t hit_classes = 0;
  std::vector<std::string> miss_classes;
  for (const auto& cls : classes) {
    bool hit = false;
    for (uint32_t op : cls.opcodes) {
      if (changed_ops.contains(op)) {
        hit = true;
        break;
      }
    }
    if (hit) {
      hit_classes++;
    } else {
      miss_classes.push_back(StringPrintf(
          "%s[%zu:%s]", FormatOpcodeClassSig(cls).c_str(), cls.opcodes.size(),
          cls.opcodes.empty() ? "" : wasm::OpcodeName(cls.opcodes[0])));
    }
  }
  checker->Check(
      "coverage wasm mut: every fixed-signature opcode class is changed",
      miss_classes.empty(),
      miss_classes.empty()
          ? StringPrintf("%zu/%zu classes (%zu distinct opcodes)", hit_classes,
                         classes.size(), changed_ops.size())
          : "missing: " + JoinNames(miss_classes, 30));

  const std::map<std::string, int> fam_totals = CountOpcodesByFamily();
  auto other_it = fam_totals.find("other");
  const int other_count = other_it == fam_totals.end() ? 0 : other_it->second;
  std::set<std::string> hit_fams;
  for (uint32_t op : changed_ops) {
    hit_fams.insert(wasm::OpcodeFamilyName(op));
  }
  size_t non_empty_fams = 0;
  std::vector<std::string> miss_fams;
  for (const char* fam : wasm::AllOpcodeFamilies()) {
    auto it = fam_totals.find(fam);
    if (it == fam_totals.end() || it->second == 0) {
      continue;
    }
    non_empty_fams++;
    if (!hit_fams.contains(fam)) {
      miss_fams.emplace_back(fam);
    }
  }
  checker->Check(
      "coverage wasm mut: every non-empty opcode family is changed",
      miss_fams.empty(),
      miss_fams.empty()
          ? StringPrintf("%zu/%zu non-empty families (other=%d)",
                         hit_fams.size(), non_empty_fams, other_count)
          : "missing: " + JoinNames(miss_fams));
}

}  // namespace

void RunCoverageChecks(Checker* checker) {
  TunableRegistry::Instance().Reset();
  std::string v8_err;
  if (!InitializeV8(FuzzConfig().v8_flags, &v8_err)) {
    checker->Check("coverage: V8 initializes", false, v8_err);
    return;
  }
  CheckWasmGeneratorCoverage(checker);
  CheckFastMutatorCoverage(checker);
  CheckWasmMutatorCoverage(checker);
  TunableRegistry::Instance().Reset();
}

}  // namespace redline
