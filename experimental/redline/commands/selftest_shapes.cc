// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_shapes.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/fast/requirements.h"
#include "experimental/redline/generators/api_generators.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/mutators/mutator.h"

namespace redline {

namespace {

constexpr uint64_t kShapeSeed = 7001;

// One program: a copy of a source text with generated statements.
struct Sample {
  std::unique_ptr<fast::Tree> tree;
  std::vector<fast::Statement*> generated;
  std::string source;  // the whole program
};

bool Has(const Sample& sample, std::string_view text) {
  return sample.source.find(text) != std::string::npos;
}

bool AnyHas(const std::vector<Sample>& samples, std::string_view text) {
  for (const Sample& sample : samples) {
    if (Has(sample, text)) {
      return true;
    }
  }
  return false;
}

// The first text of `texts` that no sample contains, or "".
std::string FirstMissing(const std::vector<Sample>& samples,
                         const std::vector<std::string_view>& texts) {
  for (std::string_view text : texts) {
    if (!AnyHas(samples, text)) {
      return "no sample contains: " + std::string(text);
    }
  }
  return "";
}

class ShapeTester {
 public:
  explicit ShapeTester(Checker* checker)
      : checker_(checker), generators_(GeneratorSet::CreateDefault()) {
    TunableRegistry::Instance().Reset();
    std::string error;
    if (InitializeV8(FuzzConfig().v8_flags, &error)) {
      syntax_ = std::make_unique<SyntaxChecker>();
    }
    checker_->Check("shapes: initialize the V8 syntax checker",
                    syntax_ != nullptr, error);
  }
  ~ShapeTester() { TunableRegistry::Instance().Reset(); }

  bool ready() const { return syntax_ != nullptr; }
  Checker* checker() { return checker_; }
  const GeneratorSet& generators() const { return *generators_; }
  const Environment& env() const { return Environment::Default(); }

  // Sets tunables to their defaults and then `values`.
  void Configure(const std::vector<std::pair<const char*, double>>& values) {
    TunableRegistry& registry = TunableRegistry::Instance();
    registry.Reset();
    for (const auto& [name, value] : values) {
      std::string error;
      if (!registry.Set(name, value, &error)) {
        checker_->Check("shapes: set a tunable", false, error);
      }
    }
  }

  bool Accepts(const std::string& source, std::string* message) const {
    return syntax_->Accepts(source, message);
  }

  // Only the generators `names` make the nested code. Without names, the
  // default weights come back.
  void UseGenerators(const std::vector<std::string_view>& names) {
    generators_ = GeneratorSet::CreateDefault();
    for (const auto& generator : generators_->all()) {
      if (!names.empty() && std::find(names.begin(), names.end(),
                                      generator->name()) == names.end()) {
        generators_->SetWeight(generator->name(), 0);
      }
    }
  }

  // Runs `make` at the end of the slot list that `slot_of` returns for a copy
  // of `source`. Writes an error if V8 rejects a program or if a node is in a
  // tree more than once.
  template <typename Make, typename SlotOf>
  std::vector<Sample> Run(std::string_view source, int count,
                          std::string* error, SlotOf slot_of, Make make) {
    std::vector<Sample> samples;
    ProgramPtr program = Program::Parse(source, Lineage{}, error);
    if (program == nullptr) {
      return samples;
    }
    for (int i = 0; i < count; i++) {
      Sample sample;
      sample.tree = program->CopyTree();
      Random rng(kShapeSeed + static_cast<uint64_t>(i));
      Builder builder(sample.tree.get(), &rng, &env());
      Builder::Slot slot = slot_of(sample.tree->root());
      GenContext ctx = MakeGenContext(builder, slot, *generators_, env());
      ctx.out = &sample.generated;
      if (!make(ctx, &sample.generated)) {
        continue;
      }
      builder.InsertAll(slot, sample.generated);
      std::set<const fast::Node*> seen;
      bool shared = false;
      fast::Walk(sample.tree->root(), [&](fast::Node* node) {
        shared = shared || !seen.insert(node).second;
        return !shared;
      });
      sample.source = fast::Print(sample.tree->root());
      if (shared) {
        *error = "shared node in: " + sample.source.substr(0, 400);
        return samples;
      }
      std::string message;
      if (!syntax_->Accepts(sample.source, &message)) {
        *error = message + " in: " + sample.source.substr(0, 400);
        return samples;
      }
      samples.push_back(std::move(sample));
    }
    return samples;
  }

  // The outputs of a generator at the end of the top level of `source`. With
  // the default `max_depth`, nested bodies are empty, so the checks see only
  // the code of this generator.
  std::vector<Sample> Generate(std::string_view name, std::string_view source,
                               int count, std::string* error, int max_depth = 0,
                               bool natives = true) {
    Generator* generator = generators_->Find(name);
    if (generator == nullptr) {
      *error = "no generator " + std::string(name);
      return {};
    }
    return Run(
        source, count, error,
        [](fast::Program* root) {
          return Builder::Slot{&root->body, root->body.size(), root};
        },
        [&](GenContext& ctx, std::vector<fast::Statement*>* out) {
          ctx.max_depth = max_depth;
          ctx.natives = natives;
          return generator->Generate(ctx, out);
        });
  }

 private:
  Checker* checker_;
  std::unique_ptr<GeneratorSet> generators_;
  std::unique_ptr<SyntaxChecker> syntax_;
};

// --- kinds of callables in protocol hooks ------------------------------------

// A function with a known text in its body.
fast::FunctionExpression* MarkedFunction(fast::Tree* t, bool uses_super) {
  std::vector<fast::Statement*> body = {
      mk::ExprStmt(t, mk::Str(t, "the hook"))};
  if (uses_super) {
    body.push_back(
        mk::Return(t, mk::Member(t, t->New<fast::Super>(), "marker")));
  }
  return mk::Function(t, "", {}, std::move(body));
}

// A position can forbid `arguments`, for example a class field. Then the code
// must not use it, also if it is the only visible variable of a type.
void CheckHasVariable(ShapeTester* tester) {
  Checker* checker = tester->checker();
  tester->Configure({{"codegen.hook.variable_receiver_chance", 1.0},
                     {"codegen.hook.primitive_receiver_chance", 0.0}});
  bool agrees = true;
  bool has_receiver = true;
  std::string error;
  tester->Run(
      "", 1, &error,
      [](fast::Program* root) {
        return Builder::Slot{&root->body, root->body.size(), root};
      },
      [&](GenContext& ctx, std::vector<fast::Statement*>*) {
        CodeGen cg(ctx);
        constexpr int kLast = static_cast<int>(JsType::kIntlLocale);
        for (int i = 0; i <= kLast; i++) {
          const JsType type = static_cast<JsType>(i);
          ctx.visible = {Variable{"arguments", type}};
          for (const bool has_arguments : {true, false}) {
            ctx.syntax.has_arguments = has_arguments;
            agrees = agrees && cg.HasVariable(type) == has_arguments &&
                     (cg.Variable(type) != nullptr) == has_arguments;
          }
        }
        ctx.visible = {Variable{"arguments", JsType::kObject}};
        auto* bind = cg.BoundFunction(mk::Id(ctx.tree(), "f"))
                         ->As<fast::CallExpression>();
        has_receiver = bind != nullptr && !bind->arguments.empty() &&
                       bind->arguments[0] != nullptr;
        return true;
      });
  checker->Check("codegen: HasVariable agrees with Variable for each type",
                 agrees && error.empty(), error);
  checker->Check("hooks: a bound function has a receiver without `arguments`",
                 has_receiver, error);
  tester->Configure({});
}

void CheckHookCallables(ShapeTester* tester) {
  Checker* checker = tester->checker();
  constexpr const char* kChance = "codegen.hook.other_callable_chance";
  // A visible function and an object with a method.
  constexpr std::string_view kSource =
      "function visible(a) { return a; }\n"
      "const holder = {method() { return 1; }};\n";
  struct Options {
    CodeGen::HookWork work = CodeGen::HookWork::kAny;
    bool uses_super = false;
    bool cannot_throw = false;
  };
  int same = 0;
  bool foreign_ok = true;
  auto hooks = [&](int count, const Options& options, std::string* error) {
    same = 0;
    foreign_ok = true;
    return tester->Run(
        kSource, count, error,
        [](fast::Program* root) {
          return Builder::Slot{&root->body, root->body.size(), root};
        },
        [&](GenContext& ctx, std::vector<fast::Statement*>* out) {
          CodeGen cg(ctx);
          fast::Tree* t = ctx.tree();
          ctx.cannot_throw = options.cannot_throw;
          fast::FunctionExpression* fn = MarkedFunction(t, options.uses_super);
          bool foreign = false;
          fast::Property* hook = cg.HookProperty("next", fn, JsType::kObject,
                                                 options.work, &foreign);
          const bool runs =
              fast::Print(hook->value).find("the hook") != std::string::npos;
          foreign_ok = foreign_ok && foreign == !runs;
          same += hook->value == fn && hook->method ? 1 : 0;
          out->push_back(mk::Const(t, "hooked", mk::Object(t, {hook})));
          return true;
        });
  };

  std::string error;
  tester->Configure({{kChance, 0.0}});
  std::vector<Sample> samples = hooks(50, {}, &error);
  checker->Check("hooks: probability 0 keeps every method",
                 error.empty() && samples.size() == 50 && same == 50, error);

  tester->Configure({{kChance, 1.0}});
  samples = hooks(400, {}, &error);
  std::string missing = FirstMissing(
      samples, {"next: function() {", "}.bind(", "new Proxy(function() {",
                "Reflect.apply(", "next: visible", "next: holder.method",
                ".prototype.", "visible.bind(", "new Proxy(visible, "});
  checker->Check("hooks: all kinds of callables appear and V8 accepts them",
                 error.empty() && missing.empty() && same == 0,
                 error.empty() ? missing : error);
  checker->Check("hooks: `foreign` tells if the new function still runs",
                 foreign_ok && samples.size() == 400);

  samples = hooks(200, {.work = CodeGen::HookWork::kKeep}, &error);
  bool kept = samples.size() == 200;
  for (const Sample& sample : samples) {
    kept = kept && Has(sample, "the hook");
  }
  checker->Check("hooks: kKeep always runs the new function",
                 error.empty() && kept && same == 0, error);

  // The function keeps its home object, so V8 accepts `super`.
  samples = hooks(200, {.uses_super = true}, &error);
  checker->Check("hooks: a function that uses super stays a method",
                 error.empty() && samples.size() == 200 &&
                     !AnyHas(samples, "function() {\n    \"the hook\""),
                 error);

  // A wrapper around a function that is not a literal can throw.
  samples = hooks(300, {.cannot_throw = true}, &error);
  bool safe = samples.size() == 300;
  for (const Sample& sample : samples) {
    safe = safe && (Has(sample, "the hook") ||
                    (!Has(sample, ".bind(") && !Has(sample, "new Proxy(") &&
                     !Has(sample, "Temporal.") && !Has(sample, "Intl.")));
  }
  checker->Check("hooks: the creation cannot throw in a cannot_throw context",
                 error.empty() && safe, error);

  // Each generator that makes hooks uses other callables for its own hooks.
  // The methods of object literals are hooks too, but only ObjectDecl keeps
  // them here. Without the other callables, the texts do not appear.
  struct HookMaker {
    const char* generator;
    std::vector<std::string_view> texts;
    // The new function of these hooks must run (HookWork::kKeep).
    std::vector<std::string_view> never = {};
    bool literal_methods = false;
  };
  const HookMaker makers[] = {
      // Without its own `next`, a loop over the iterable can run forever.
      {"IterableDecl",
       {"[Symbol.iterator]: ", "next: ", "return: "},
       {"next: visible", "next: new Proxy(visible", "next: holder.method",
        "next: Object."}},
      {"DisposableDecl", {"[Symbol.dispose]: ", "[Symbol.dispose] = "}},
      {"AsyncDisposableDecl",
       {"[Symbol.asyncDispose]: ", "[Symbol.asyncDispose] = "}},
      {"UsingDecl", {"[Symbol.dispose]: "}},
      {"ForOfUsing", {"[Symbol.dispose]: "}},
      {"SymbolHook",
       {"] = new Proxy(", "value: new Proxy(", "get: new Proxy("}},
      {"DefineProperty", {"get: new Proxy(", "set: new Proxy("}},
      // A species must be a constructor.
      {"PrototypeSet",
       {"[Symbol.species]: new Proxy(function() {", "  return [];\n}.bind("},
       {"[Symbol.species]: visible.bind(", "[Symbol.species]: holder.method"}},
      {"KeyedIc", {"get: new Proxy(", "set: new Proxy("}},
      {"ObjectDecl",
       {"valueOf: new Proxy(", "toString: new Proxy("},
       {},
       /*literal_methods=*/true},
  };
  for (const HookMaker& maker : makers) {
    std::vector<std::pair<const char*, double>> values = {{kChance, 1.0}};
    if (!maker.literal_methods) {
      values.emplace_back("codegen.object.method_chance", 0.0);
    }
    tester->Configure(values);
    error.clear();
    samples = tester->Generate(maker.generator, kSource, 600, &error);
    missing = FirstMissing(samples, maker.texts);
    for (std::string_view text : maker.never) {
      if (AnyHas(samples, text)) {
        missing = "a sample contains: " + std::string(text);
      }
    }
    values[0].second = 0.0;
    tester->Configure(values);
    std::vector<Sample> plain =
        tester->Generate(maker.generator, kSource, 600, &error);
    for (std::string_view text : maker.texts) {
      if (AnyHas(plain, text)) {
        missing = "also without other callables: " + std::string(text);
      }
    }
    const std::string check =
        std::string("hooks: ") + maker.generator + " uses other callables";
    checker->Check(check.c_str(), error.empty() && missing.empty(),
                   error.empty() ? missing : error);
  }
  tester->Configure({});
}

// The disposal of a foreign hook can fail, so the generators for `using` put
// it into a try statement.
void CheckUsingGuards(ShapeTester* tester) {
  Checker* checker = tester->checker();
  // The try statements that are not needed are off. A hook that keeps the new
  // function has a function literal. The proxies and the bind() calls of the
  // other hooks have none.
  const std::vector<std::pair<const char*, double>> values = {
      {"codegen.hook.other_callable_chance", 0.5},
      {"codegen.hook.apply_trap_chance", 0.0},
      {"codegen.hook.bound_arguments_chance", 0.0},
      {"codegen.object.method_chance", 0.0},
      {"generators.UsingDecl.guard_chance", 0.0},
      {"generators.UsingDecl.nullish_chance", 0.0},
      {"generators.UsingDecl.stack_chance", 0.0}};
  constexpr std::string_view kFunctions =
      "function visible(a) { return a; }\n"
      "const holder = {method() { return 1; }};\n";
  std::string error;
  for (const char* name : {"UsingDecl", "ForOfUsing"}) {
    tester->Configure(values);
    std::vector<Sample> samples =
        tester->Generate(name, kFunctions, 300, &error);
    int guarded = 0;
    bool ok = error.empty() && samples.size() == 300;
    for (const Sample& sample : samples) {
      bool foreign = false;
      fast::Walk(sample.generated.back(), [&](fast::Node* node) {
        auto* property = node->As<fast::Property>();
        if (property == nullptr || !property->computed ||
            fast::Print(property->key) != "Symbol.dispose") {
          return true;
        }
        bool literal = false;
        fast::Walk(property->value, [&](fast::Node* n) {
          literal = literal || n->Is<fast::FunctionExpression>();
          return !literal;
        });
        foreign = foreign || !literal;
        return false;
      });
      const bool in_try = sample.generated.back()->Is<fast::TryStatement>();
      ok = ok && in_try == foreign;
      guarded += in_try ? 1 : 0;
    }
    const std::string check =
        std::string("hooks: ") + name + " guards a disposal that can fail";
    checker->Check(check.c_str(), ok && guarded > 0 && guarded < 300, error);
  }

  // The same for a visible disposable. A class field with the symbol counts.
  auto reused = [&](std::string_view source, bool expect_try) {
    tester->Configure(values);
    TunableRegistry::Instance().Set("generators.UsingDecl.reuse_chance", 1.0,
                                    &error);
    std::vector<Sample> samples =
        tester->Generate("UsingDecl", source, 50, &error);
    bool ok = error.empty() && samples.size() == 50;
    for (const Sample& sample : samples) {
      ok = ok && Has(sample, " = held;") &&
           sample.generated.back()->Is<fast::TryStatement>() == expect_try;
    }
    return ok;
  };
  checker->Check("hooks: `using` guards a visible value with a foreign hook",
                 reused("const held = {[Symbol.dispose]: Math.max};", true) &&
                     reused("class D { [Symbol.dispose] = Math.max; }\n"
                            "const held = new D();",
                            true),
                 error);
  checker->Check("hooks: `using` does not guard a visible dispose method",
                 reused("const held = {[Symbol.dispose]() {}};", false) &&
                     reused("class D { [Symbol.dispose]() {} }\n"
                            "const held = new D();",
                            false),
                 error);
  tester->Configure({});
}

// --- calls of generated functions --------------------------------------------

// The names that stay visible at the statement `here;` of `source` after
// HideEnclosingFunctions(). `before` gets all names that are visible there.
std::set<std::string> NamesAfterHiding(ShapeTester* tester,
                                       std::string_view source,
                                       std::set<std::string>* before,
                                       std::string* error) {
  std::set<std::string> after;
  tester->Run(
      source, 1, error,
      [](fast::Program* root) {
        Builder::Slot slot;
        fast::Walk(root, [&](fast::Node* node) {
          auto* block = node->As<fast::BlockStatement>();
          for (size_t i = 0; block != nullptr && i < block->body.size(); i++) {
            if (fast::Print(block->body[i]).starts_with("here;")) {
              slot = {&block->body, i, block};
            }
          }
          return true;
        });
        return slot;
      },
      [&](GenContext& ctx, std::vector<fast::Statement*>*) {
        for (const Variable& v : ctx.visible) {
          before->emplace(v.name);
        }
        HideEnclosingFunctions(ctx);
        for (const Variable& v : ctx.visible) {
          after.emplace(v.name);
        }
        return true;
      });
  return after;
}

void CheckHiddenFunctions(ShapeTester* tester) {
  tester->Configure({});
  using Names = std::set<std::string>;
  std::string error;
  Names before;
  Names after = NamesAfterHiding(
      tester,
      // Callers before and after their callees.
      "function top() { middle(); }\nfunction middle() { work(); }\n"
      "function work() { sum(1); }\nconst start = () => work();\n"
      "class Caller { m() { start(); } }\n"
      "let assigned;\nassigned = () => { sum(2); };\n"
      // The callees `late` and `inside` are not visible in sum().
      "function early() { late(); }\nfunction outside() { inside(); }\n"
      "if (true) { function inside() { sum(3); } }\n"
      "function other(b) { return b; }\nlet value = other(1);\n"
      "let result = sum(value);\nfunction sum(a) { here; }\n"
      "const late = () => sum(4);\n",
      &before, &error);
  tester->checker()->Check(
      "HideEnclosingFunctions: hides the function and all its callers",
      error.empty() && before.size() == 13 &&
          after == Names{"a", "other", "result", "value"},
      error);
  before.clear();
  after = NamesAfterHiding(tester,
                           "class Around { m(a) { here; } }\n"
                           "function make() { return new Around(); }\n"
                           "function other() {}\n",
                           &before, &error);
  tester->checker()->Check(
      "HideEnclosingFunctions: hides the class of an enclosing method",
      error.empty() && before.size() == 4 && after == Names{"a", "other"},
      error);
}

// `generator` inserts code into a function and into a constructor. If this code
// calls the function or the constructor again, the program can take very long.
void CheckHidesEnclosingFunctions(ShapeTester* tester, const char* generator) {
  tester->Configure({});
  // The nested code consists of calls of visible functions and classes.
  tester->UseGenerators({"FunctionCall", "Construct"});
  Generator* g = tester->generators().Find(generator);
  bool hidden = g != nullptr;
  bool restored = true;
  std::string error;
  size_t count = 0;
  for (std::string_view source :
       {"function outer(a) { a; }\nfunction indirect() { outer(1); }\n"
        "function other() {}\n",
        "class Outer extends Object { constructor(a) { super(a); } }\n"
        "function indirect() { return new Outer(1); }\n"
        "function other() {}\n"}) {
    std::vector<Sample> samples = tester->Run(
        source, 300, &error,
        [](fast::Program* root) {
          fast::BlockStatement* body = nullptr;
          if (auto* fn = root->body[0]->As<fast::FunctionDeclaration>()) {
            body = fn->body;
          } else {
            body = root->body[0]
                       ->Cast<fast::ClassDeclaration>()
                       ->body->members[0]
                       ->Cast<fast::MethodDefinition>()
                       ->value->body;
          }
          return Builder::Slot{&body->body, body->body.size(), body};
        },
        [&](GenContext& ctx, std::vector<fast::Statement*>* out) {
          std::vector<std::string_view> before;
          before.reserve(ctx.visible.size());
          for (const Variable& v : ctx.visible) {
            before.push_back(v.name);
          }
          const bool done = g != nullptr && g->Generate(ctx, out);
          // The generator only added variables at the front.
          const size_t added = ctx.visible.size() - before.size();
          for (size_t i = 0; i < before.size(); i++) {
            restored = restored && ctx.visible[added + i].name == before[i];
          }
          return done;
        });
    count += samples.size();
    for (const Sample& sample : samples) {
      for (fast::Statement* statement : sample.generated) {
        fast::Walk(statement, [&](fast::Node* node) {
          auto* id = node->As<fast::Identifier>();
          hidden = hidden && (id == nullptr ||
                              (id->name != "outer" && id->name != "Outer" &&
                               id->name != "indirect"));
          return hidden;
        });
      }
    }
  }
  const std::string name =
      std::string(generator) + ": does not call the enclosing function";
  tester->checker()->Check(name.c_str(),
                           error.empty() && count == 600 && hidden, error);
  const std::string visible =
      std::string(generator) + ": keeps the visible variables";
  tester->checker()->Check(visible.c_str(), restored);
  tester->UseGenerators({});
}

// --- calls with the wrong internal method ------------------------------------

// True if no sample has a call of a native function.
bool NoNatives(const std::vector<Sample>& samples) {
  bool found = false;
  for (const Sample& sample : samples) {
    fast::Walk(sample.tree->root(), [&](fast::Node* node) {
      found = found || node->Is<fast::NativeCallExpression>();
      return !found;
    });
  }
  return !found;
}

void CheckClosureCalls(ShapeTester* tester) {
  Checker* checker = tester->checker();
  std::string error;
  tester->Configure({});
  std::vector<Sample> samples =
      tester->Generate("ClosureCalls", "const v = 1;\n", 300, &error);
  std::string missing = FirstMissing(
      samples,
      // The kinds of closures.
      {"return function(", "=> {", "return class {", "return class extends ",
       "return async function(", "return function*(", "return async function*(",
       // The forms of the calls.
       "return f0(x0", "f0?.(x0", "f0.call(", "f0.apply(", "Reflect.apply(f0, ",
       "new f0(x0", "Reflect.construct(f0, ", "], f0)",
       "%PrepareFunctionForOptimization(site0)",
       "%OptimizeFunctionOnNextCall(site0)", "%OptimizeMaglevOnNextCall(site0)",
       "for (const c"});
  checker->Check("ClosureCalls: makes all kinds of closures and calls",
                 error.empty() && missing.empty() && samples.size() == 300,
                 error.empty() ? missing : error);

  // A visible class without new and new on a visible function are guarded.
  constexpr std::string_view kSource =
      "class Klass {}\nconst arrow = () => 1;\n";
  tester->Configure({{"generators.FunctionCall.class_chance", 1.0},
                     {"generators.Construct.function_chance", 1.0}});
  auto all_guarded = [&](const char* generator) {
    error.clear();
    samples = tester->Generate(generator, kSource, 100, &error);
    bool guarded = samples.size() == 100;
    for (const Sample& sample : samples) {
      guarded = guarded && sample.generated.size() == 2 &&
                sample.generated[1]->Is<fast::TryStatement>();
    }
    return guarded && error.empty();
  };
  bool ok = all_guarded("FunctionCall");
  missing = FirstMissing(samples, {" = Klass(", "Klass.call(", "Klass.apply(",
                                   "Reflect.apply(Klass, "});
  checker->Check("FunctionCall: calls a class without new in a try statement",
                 ok && missing.empty(), error.empty() ? missing : error);
  ok = all_guarded("Construct");
  missing = FirstMissing(
      samples, {"new arrow(", "Reflect.construct(arrow, ", "], arrow)"});
  checker->Check("Construct: uses new on a function in a try statement",
                 ok && missing.empty(), error.empty() ? missing : error);

  // The natives flag of the context. The special values are natives too.
  tester->Configure({{"codegen.value.special_chance", 0.0}});
  error.clear();
  samples = tester->Generate("ClosureCalls", "const v = 1;\n", 100, &error,
                             /*max_depth=*/0, /*natives=*/false);
  checker->Check("ClosureCalls: emits no native call when natives=false",
                 error.empty() && NoNatives(samples), error);

  // An optimization needs 2 rounds. More rounds than max_rounds never appear.
  auto rounds = [&](double max_rounds) {
    tester->Configure({{"codegen.value.special_chance", 0.0},
                       {"generators.ClosureCalls.optimize_chance", 1.0},
                       {"generators.ClosureCalls.loop_chance", 0.0},
                       {"generators.ClosureCalls.max_factories", 1.0},
                       {"generators.ClosureCalls.max_closures", 1.0},
                       {"generators.ClosureCalls.max_rounds", max_rounds}});
    error.clear();
    samples = tester->Generate("ClosureCalls", "const v = 1;\n", 200, &error);
    size_t most = 0;
    for (const Sample& sample : samples) {
      // With one closure, each round is one try statement around `site0(`.
      size_t calls = 0;
      for (const fast::Statement* statement : sample.generated) {
        calls += fast::Print(statement).starts_with("try {\n  site0(") ? 1 : 0;
      }
      most = std::max(most, calls);
    }
    return most;
  };
  checker->Check("ClosureCalls: makes at most max_rounds rounds",
                 rounds(1) == 1 && NoNatives(samples) && rounds(2) == 2 &&
                     !NoNatives(samples) && rounds(4) == 4,
                 error);
  CheckHiddenFunctions(tester);
  CheckHidesEnclosingFunctions(tester, "ClosureCalls");
  tester->Configure({});
}

// --- copies of super() -------------------------------------------------------

// `super.x` is valid in each method. `super()` is valid only in a derived
// constructor and in its arrow functions.
void CheckSuperCopies(ShapeTester* tester) {
  Checker* checker = tester->checker();
  tester->Configure({});
  std::string error;
  auto needs_call = [&](std::string_view statement) {
    std::string source = "class B extends Object { constructor() { ";
    source += statement;
    source += " } }";
    ProgramPtr program = Program::Parse(source, Lineage{}, &error);
    if (program == nullptr) {
      return false;
    }
    const std::unique_ptr<fast::Tree> tree = program->CopyTree();
    auto* cls = tree->root()->body[0]->Cast<fast::ClassDeclaration>();
    auto* method = cls->body->members[0]->Cast<fast::MethodDefinition>();
    return fast::AnalyzeRequirements(method->value->body).needs_super_call;
  };
  checker->Check("requirements: super() and super.x are different",
                 needs_call("super();") && needs_call("(() => super())();") &&
                     !needs_call("super.x;") &&
                     !needs_call("class C extends Object { constructor() { "
                                 "super(); } }"),
                 error);

  // The target has methods, a base class and one derived constructor.
  ProgramPtr target = Program::Parse(
      "function f(a) { let b = a + 1; if (b) { b = 2; } return b; }\n"
      "class C { constructor(a) { this.q = f(a); } m(a) { return f(a); } }\n"
      "class D extends C { constructor(a) { super(a); this.r = a; } }\n"
      "new D(3).m(2);\n",
      Lineage{}, &error);
  ProgramPtr donor = Program::Parse(
      "class P extends Object {\n"
      "  constructor(a) {\n"
      "    if (a) { super(a); } else { super(); }\n"
      "    const again = () => super(a);\n"
      "    for (const x of [1]) { try { super(x); } catch (e) {} }\n"
      "    this.p = a;\n"
      "  }\n"
      "}\n"
      "new P(1);\n",
      Lineage{}, &error);
  const std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  Mutator* splice = mutators->Find("Splice");
  int copies = 0;
  if (target != nullptr && donor != nullptr && splice != nullptr) {
    for (int i = 0; i < 600 && error.empty(); i++) {
      Random rng(kShapeSeed + static_cast<uint64_t>(i));
      const std::unique_ptr<fast::Tree> tree =
          ApplyMutation(*splice, *target, donor, rng, tester->env(),
                        tester->generators(), 1, nullptr);
      if (tree == nullptr) {
        continue;
      }
      const std::string text = fast::Print(tree->root());
      copies += text.find("super(") != text.rfind("super(") ? 1 : 0;
      std::string message;
      if (!tester->Accepts(text, &message)) {
        error = message + " in: " + text.substr(0, 400);
      }
    }
  }
  checker->Check("Splice: copies super() only into derived constructors",
                 error.empty() && copies > 0, error);
}

// --- callees that are the result of a call
// ------------------------------------

void CheckResultCallees(ShapeTester* tester) {
  Checker* checker = tester->checker();
  std::string error;
  tester->Configure({});
  std::vector<Sample> samples = tester->Generate(
      "ResultCallee", "function visible() {}\nclass Klass {}\n", 400, &error);
  // The kinds of calls whose target is a call expression.
  bool direct = false;
  bool method = false;
  bool construct = false;
  for (const Sample& sample : samples) {
    fast::Walk(sample.tree->root(), [&](fast::Node* node) {
      if (auto* call = node->As<fast::CallExpression>()) {
        direct = direct || call->callee->Is<fast::CallExpression>();
        auto* member = call->callee->As<fast::MemberExpression>();
        method = method || (member != nullptr &&
                            member->object->Is<fast::CallExpression>());
      } else if (auto* created = node->As<fast::NewExpression>()) {
        construct = construct || created->callee->Is<fast::CallExpression>();
      }
      return true;
    });
  }
  std::string missing = FirstMissing(
      samples, {"function get0(k0)", "const get0 = (k0) =>", "const o0 = {",
                "return visible;", "return Klass;", ".prototype.", ".bind(",
                "return class", "return k0 ? ", ")?.(", "Reflect.apply(get0(",
                "Reflect.construct(get0(", "%PrepareFunctionForOptimization("});
  if (missing.empty() && !(direct && method && construct)) {
    missing = "no direct call, method call or new with a call as the target";
  }
  checker->Check("ResultCallee: calls the results of calls in all forms",
                 error.empty() && missing.empty() && samples.size() == 400,
                 error.empty() ? missing : error);
  tester->Configure({{"codegen.value.special_chance", 0.0}});
  samples = tester->Generate("ResultCallee", "", 100, &error, /*max_depth=*/0,
                             /*natives=*/false);
  checker->Check("ResultCallee: emits no native call when natives=false",
                 error.empty() && NoNatives(samples), error);
  CheckHidesEnclosingFunctions(tester, "ResultCallee");

  // The facts about functions that return functions, and their use.
  tester->Configure({{"codegen.callable.result_chance", 1.0}});
  auto callable = [&](std::string_view source) {
    bool result_call = false;
    tester->Run(
        source, 1, &error,
        [](fast::Program* root) {
          return Builder::Slot{&root->body, root->body.size(), root};
        },
        [&](GenContext& ctx, std::vector<fast::Statement*>* out) {
          CodeGen cg(ctx);
          fast::Expression* callee = cg.Callable();
          auto* call = callee->As<fast::CallExpression>();
          auto* name =
              call != nullptr ? call->callee->As<fast::Identifier>() : nullptr;
          result_call = name != nullptr && name->name == "f";
          out->push_back(cg.Stmt(mk::Call(ctx.tree(), callee, {})));
          return true;
        });
    return result_call;
  };
  // The factories of ClosureCalls return functions too.
  int makers = 0;
  tester->Run(
      "", 100, &error,
      [](fast::Program* root) {
        return Builder::Slot{&root->body, root->body.size(), root};
      },
      [&](GenContext& ctx, std::vector<fast::Statement*>* out) {
        ctx.max_depth = 0;
        tester->generators().Find("ClosureCalls")->Generate(ctx, out);
        auto* call = CodeGen(ctx).Callable()->As<fast::CallExpression>();
        auto* name =
            call != nullptr ? call->callee->As<fast::Identifier>() : nullptr;
        makers += name != nullptr && name->name.starts_with("make") ? 1 : 0;
        return true;
      });
  checker->Check("Callable: calls a factory of ClosureCalls",
                 error.empty() && makers > 0, error);
  checker->Check("Callable: calls a function that returns a function",
                 callable("function f() { return () => 1; }\n") &&
                     callable("const f = () => function() {};\n") &&
                     !callable("function f() { return 1; }\n") &&
                     !callable("function f() { return class {}; }\n") &&
                     !callable("async function f() { return () => 1; }\n") &&
                     error.empty(),
                 error);
  tester->Configure({});
}

// --- one value for several variables -----------------------------------------

void CheckSharedStores(ShapeTester* tester) {
  Checker* checker = tester->checker();
  std::string error;
  tester->Configure({});
  std::vector<Sample> samples =
      tester->Generate("SharedStore", "let top = 1;\n", 400, &error);
  bool chain = false;
  bool compound = false;
  bool sequence = false;
  auto assignment = [](const fast::Node* node) {
    auto* statement = node->As<fast::ExpressionStatement>();
    return statement != nullptr
               ? statement->expression->As<fast::AssignmentExpression>()
               : nullptr;
  };
  for (const Sample& sample : samples) {
    fast::Walk(sample.tree->root(), [&](fast::Node* node) {
      if (auto* outer = node->As<fast::AssignmentExpression>()) {
        auto* inner = outer->right->As<fast::AssignmentExpression>();
        chain = chain || inner != nullptr;
        compound = compound ||
                   (inner != nullptr && inner->op != fast::AssignOp::kAssign);
      }
      if (auto* block = node->As<fast::BlockStatement>()) {
        // `a = v; b = v;` with the same variable v.
        for (size_t i = 1; i < block->body.size(); i++) {
          auto* first = assignment(block->body[i - 1]);
          auto* second = assignment(block->body[i]);
          if (first == nullptr || second == nullptr) {
            continue;
          }
          auto* a = first->right->As<fast::Identifier>();
          auto* b = second->right->As<fast::Identifier>();
          sequence =
              sequence || (a != nullptr && b != nullptr && a->name == b->name);
        }
      }
      return true;
    });
  }
  std::string missing = FirstMissing(
      samples,
      {"let s0", "var s0", "globalThis.g0 = ", "top = ", "function put0(p0)",
       "function get0()", "for (let i0 = 0;", "if (", "let s0;", ".5", "-0",
       "NaN", "%OptimizeFunctionOnNextCall(put0)",
       "%OptimizeMaglevOnNextCall(get0)"});
  if (missing.empty() && !(chain && compound && sequence)) {
    missing = "no chained, compound or consecutive assignments";
  }
  checker->Check("SharedStore: writes one value to several variables",
                 error.empty() && missing.empty() && samples.size() == 400,
                 error.empty() ? missing : error);
  tester->Configure({{"codegen.value.special_chance", 0.0}});
  samples = tester->Generate("SharedStore", "", 100, &error, /*max_depth=*/0,
                             /*natives=*/false);
  checker->Check("SharedStore: emits no native call when natives=false",
                 error.empty() && NoNatives(samples), error);

  tester->Configure({{"generators.Assignment.chain_chance", 1.0},
                     {"generators.Assignment.plain_chance", 1.0}});
  samples =
      tester->Generate("Assignment", "let a = 1;\nlet b = 2.5;\n", 50, &error);
  bool chained = samples.size() == 50;
  for (const Sample& sample : samples) {
    auto* outer = assignment(sample.generated.back());
    chained = chained && outer != nullptr &&
              outer->right->Is<fast::AssignmentExpression>();
  }
  checker->Check("Assignment: chain_chance=1 writes two targets",
                 chained && error.empty(), error);
  CheckHidesEnclosingFunctions(tester, "SharedStore");

  // The targets in a function are visible script-scope variables and
  // properties of the global object, not local variables. The variables that
  // control a loop are no targets.
  tester->Configure({{"generators.SharedStore.visible_chance", 0.7}});
  error.clear();
  samples = tester->Run(
      "for (var i = 0; i < 3; i++) {}\n"
      "let w = 5;\nwhile (w > 0) { w--; }\n"
      "let d = 5, limit = 0;\ndo { d--; } while (d > limit);\n"
      "let free = 1;\nvar open = 2;\nfunction outer() {}\n",
      300, &error,
      [](fast::Program* root) {
        auto* fn = root->body.back()->Cast<fast::FunctionDeclaration>();
        return Builder::Slot{&fn->body->body, 0, fn->body};
      },
      [&](GenContext& ctx, std::vector<fast::Statement*>* out) {
        ctx.max_depth = 0;
        return tester->generators().Find("SharedStore")->Generate(ctx, out);
      });
  std::set<std::string_view> targets;
  bool locals = false;
  for (const Sample& sample : samples) {
    for (fast::Statement* statement : sample.generated) {
      locals = locals || statement->Is<fast::VariableDeclaration>();
      fast::Walk(statement, [&](fast::Node* node) {
        auto* assignment = node->As<fast::AssignmentExpression>();
        auto* id = assignment != nullptr
                       ? assignment->left->As<fast::Identifier>()
                       : nullptr;
        if (id != nullptr) {
          targets.insert(id->name);
        }
        return true;
      });
    }
  }
  checker->Check(
      "SharedStore: writes only script-scope variables in a function",
      error.empty() && samples.size() == 300 && !locals &&
          targets.contains("free") && targets.contains("open"),
      error);
  checker->Check("SharedStore: does not write a variable that controls a loop",
                 !targets.contains("i") && !targets.contains("w") &&
                     !targets.contains("d") && !targets.contains("limit"));
  tester->Configure({});
}

// --- source strings with early errors ----------------------------------------

// Parses the source strings of the evals in `samples`. Returns the number of
// valid strings. Adds the errors of the others without names and positions.
int ParseEvals(const ShapeTester& tester, const std::vector<Sample>& samples,
               std::vector<std::string>* errors) {
  int valid = 0;
  for (const Sample& sample : samples) {
    fast::Walk(sample.tree->root(), [&](fast::Node* node) {
      const auto* call = node->As<fast::CallExpression>();
      if (call != nullptr && (call->callee->Is<fast::Identifier>() ||
                              call->callee->Is<fast::SequenceExpression>())) {
        std::string message;
        if (tester.Accepts(
                call->arguments[0]->Cast<fast::StringLiteral>()->value,
                &message)) {
          valid++;
        } else {
          // "<line>:<column>: SyntaxError: <message>"
          message.erase(0, message.find("Error: "));
          errors->push_back(message.substr(0, message.find_first_of("'/(")));
        }
      }
      return true;
    });
  }
  return valid;
}

void CheckEarlyErrors(ShapeTester* tester) {
  Checker* checker = tester->checker();
  constexpr std::string_view kSource = "const outer = 1;\n";
  std::string error;
  tester->Configure({});
  const std::vector<Sample> samples =
      tester->Generate("EarlyErrors", kSource, 200, &error);
  // The parse entry points and the positions of a direct eval.
  const std::string missing = FirstMissing(
      samples,
      {"  eval(\"", "(0, eval)(\"", "new Function(\"",
       "new Function(\"q1\", \"", "(async function() {}.constructor(\"",
       "(function*() {}.constructor(\"", "(async function*() {}.constructor(\"",
       "import(\"data:text/javascript,", "() => eval(\"", "(q = eval(\"",
       "static {\n", "constructor() {\n", " q = eval(\"", "let outer"});
  checker->Check("EarlyErrors: uses all parse entry points",
                 error.empty() && missing.empty(),
                 error.empty() ? missing : error);
  std::vector<std::string> errors;
  const int valid = ParseEvals(*tester, samples, &errors);
  const size_t kinds =
      std::set<std::string>(errors.begin(), errors.end()).size();
  checker->Check("EarlyErrors: most strings have one of many early errors",
                 valid > 0 && errors.size() > 2 * static_cast<size_t>(valid) &&
                     kinds >= 60,
                 std::to_string(errors.size()) + " errors, " +
                     std::to_string(kinds) + " kinds, " +
                     std::to_string(valid) + " valid strings");

  // Without a planned error, the grammar writes only valid scripts. A new name
  // that is a keyword or a constant of the program can add an error. A new
  // context permits code that is not a valid script.
  tester->Configure({{"generators.EarlyErrors.valid_chance", 1.0},
                     {"generators.EarlyErrors.contextual_name_chance", 0.0},
                     {"generators.EarlyErrors.outer_name_chance", 0.0},
                     {"generators.EarlyErrors.eval_context_chance", 0.0}});
  errors.clear();
  ParseEvals(*tester, tester->Generate("EarlyErrors", kSource, 50, &error),
             &errors);
  checker->Check("EarlyErrors: the other alternatives are valid",
                 error.empty() && errors.empty(),
                 errors.empty() ? error : errors[0]);
  tester->Configure({});
}

// --- numbers that change -----------------------------------------------------

// NumberFlow with helper functions whose type feedback has other types.
void CheckWideFeedback(ShapeTester* tester) {
  Checker* checker = tester->checker();
  std::string error;
  tester->Configure({{"generators.NumberFlow.helper_chance", 1.0},
                     {"generators.NumberFlow.helper_plain_use_chance", 1.0},
                     {"codegen.number_flow.helper_keep_chance", 0.5}});
  std::vector<Sample> samples =
      tester->Generate("NumberFlow", "", 800, &error, /*max_depth=*/0);
  const std::string missing = FirstMissing(
      samples, {"function h1(x, y)", "return h0(", "x + ", "x < ", "(x | 0)",
                "Number(x)", "n0 = h0(", "if (h0(", "undefined", "valueOf() {",
                "n]", "h0(w, w)", "%PrepareFunctionForOptimization(h0)"});
  // Each helper function gets values of other kinds in the first round, and the
  // literals in the changes of the numbers are small.
  bool warm = samples.size() == 800;
  bool narrow = true;
  for (const Sample& sample : samples) {
    for (std::string_view helper : {"h0(", "h1("}) {
      const size_t declared = sample.source.find(helper);
      const size_t used = sample.source.find("forEach");
      warm = warm && (declared == std::string::npos ||
                      sample.source.find(helper, used) != std::string::npos);
    }
    fast::Walk(sample.tree->root(), [&](fast::Node* node) {
      if (auto* loop = node->As<fast::ForStatement>()) {
        fast::Walk(loop->body, [&](fast::Node* part) {
          auto* number = part->As<fast::NumericLiteral>();
          narrow = narrow && (number == nullptr || number->value < 4096);
          return true;
        });
      }
      return true;
    });
  }
  checker->Check("NumberFlow: uses helper functions with wide type feedback",
                 error.empty() && missing.empty() && warm && narrow,
                 error.empty() ? missing : error);
  tester->Configure({{"generators.NumberFlow.helper_chance", 1.0},
                     {"generators.NumberFlow.helper_plain_use_chance", 0.0}});
  samples = tester->Generate("NumberFlow", "", 200, &error);
  checker->Check("NumberFlow: allocates no memory for the result of a helper",
                 error.empty() && AnyHas(samples, ".lastIndex = n0") &&
                     !AnyHas(samples, ".resize(") && !AnyHas(samples, ".grow("),
                 error);
  tester->Configure({{"generators.NumberFlow.helper_chance", 0.0}});
  samples = tester->Generate("NumberFlow", "", 100, &error);
  checker->Check("NumberFlow: helper_chance=0 makes no helper function",
                 error.empty() && !AnyHas(samples, "function h0("), error);
  tester->Configure({});
}

// The numbers from outside of the function, the copies and the operations that
// keep a value.
void CheckNumberForms(ShapeTester* tester) {
  Checker* checker = tester->checker();
  std::string error;
  auto passes_literals = [&](double double_chance) {
    tester->Configure({{"codegen.number_flow.double_chance", double_chance},
                       {"generators.NumberFlow.large_chance", 0.0}});
    const std::vector<Sample> samples =
        tester->Generate("NumberFlow", "", 200, &error, /*max_depth=*/0);
    return AnyHas(samples, "  f0(1") || AnyHas(samples, "  f0(~");
  };
  checker->Check("NumberFlow: passes integers as heap numbers",
                 !passes_literals(1) && passes_literals(0.5) && error.empty(),
                 error);

  // The forms and the exits of the loops. A `continue` before `i0++` does not
  // end.
  tester->Configure({{"codegen.number_flow.exit_chance", 1.0},
                     {"codegen.number_flow.nest_weight", 0.0}});
  std::vector<Sample> samples =
      tester->Generate("NumberFlow", "", 600, &error, /*max_depth=*/0);
  std::string missing = FirstMissing(
      samples, {"} while (++i0 < ", "while (i0 < ", "i0 = 0;; i0++) {",
                "break;", "continue;", "return n"});
  for (const Sample& sample : samples) {
    const size_t loop = sample.source.find("while (i0 < ");
    if (loop != std::string::npos && sample.source.find("continue", loop) <
                                         sample.source.find("i0++", loop)) {
      missing = "endless loop: " + sample.source;
    }
  }
  checker->Check("NumberFlow: makes bounded loops of all forms",
                 error.empty() && missing.empty(),
                 error.empty() ? missing : error);
  tester->Configure({});
  // The third text is a copy at the start of an inner loop.
  missing = FirstMissing(
      tester->Generate("NumberFlow", "", 600, &error, /*max_depth=*/0),
      {"f0(new Float64Array([", "let d0 = [", "i1++) {\n      n1 = n0",
       "n0 = n1, n1 = n2;", "[n0, n1] = [n1, n0]", "n0 | 0;", "~~n", "- -n",
       " * 1;", "Number(n", "Math.round(n", "n0 >>> 0", ", n0 = d0",
       "const c0 = [", " = c0;", "break L0;", "continue L0;"});
  checker->Check("NumberFlow: copies numbers and changes only their form",
                 error.empty() && missing.empty(),
                 error.empty() ? missing : error);
}

void CheckNumberFlow(ShapeTester* tester) {
  Checker* checker = tester->checker();
  std::string error;
  tester->Configure({});
  std::vector<Sample> samples = tester->Generate("NumberFlow", "", 600, &error);
  std::string missing = FirstMissing(
      samples,
      {".lastIndex = n", ".length = n", ".resize(n", ".grow(n", ".setTime(n",
       ".take(n", ".stackTraceLimit = n", ".message = n", "{value: n",
       "new DataView(o0.buffer", ".value = n", "Array.prototype.", "NaN",
       "4294967295", "2147483648", "= -n0", "%OptimizeFunctionOnNextCall(f0)",
       "%OptimizeMaglevOnNextCall(f0)"});
  checker->Check("NumberFlow: writes numbers into the state of objects",
                 error.empty() && missing.empty() && samples.size() == 600,
                 error.empty() ? missing : error);
  tester->Configure({{"codegen.value.special_chance", 0.0}});
  samples = tester->Generate("NumberFlow", "", 100, &error, /*max_depth=*/0,
                             /*natives=*/false);
  checker->Check("NumberFlow: emits no native call when natives=false",
                 error.empty() && NoNatives(samples), error);
  CheckHidesEnclosingFunctions(tester, "NumberFlow");
  CheckNumberForms(tester);

  // The plain uses. A function without helpers has 1 builtin state or more.
  tester->Configure({{"generators.NumberFlow.plain_use_chance", 1.0},
                     {"generators.NumberFlow.helper_chance", 0.0}});
  samples = tester->Generate("NumberFlow", "", 400, &error, /*max_depth=*/0);
  missing = FirstMissing(
      samples, {"'' + n", ".p = n", "[0] += n", "Object.is(n", " | 0;",
                ".5 + n", "n1 = o0.p = n", "n0 = o0.p = n", ".lastIndex = n"});
  tester->Configure({{"generators.NumberFlow.plain_use_chance", 1.0},
                     {"generators.NumberFlow.helper_chance", 0.0},
                     {"generators.NumberFlow.max_objects", 1}});
  samples = tester->Generate("NumberFlow", "", 200, &error, /*max_depth=*/0);
  checker->Check("NumberFlow: has plain uses next to a builtin state",
                 error.empty() && missing.empty() &&
                     !AnyHas(samples, "'' + n") && !AnyHas(samples, "{p: n"),
                 error.empty() ? missing : error);

  // All statements of one use have the same number.
  tester->Configure({{"generators.NumberFlow.shared_number_chance", 1.0},
                     {"generators.NumberFlow.guard_chance", 0.0}});
  samples = tester->Generate("NumberFlow", "", 200, &error, /*max_depth=*/0);
  int pairs = 0;
  bool same = true;
  for (const Sample& sample : samples) {
    // Two lines in a loop that write to o0 and o1.
    const std::string& source = sample.source;
    const size_t second = source.find("\n    o1");
    const size_t first = source.rfind("\n    o0", second);
    if (second == std::string::npos || first == std::string::npos ||
        source.find('\n', first + 1) != second) {
      continue;
    }
    const std::string line0 = source.substr(first, second - first);
    const std::string line1 =
        source.substr(second, source.find('\n', second + 1) - second);
    bool common = false;
    for (const char* number : {"n0", "n1", "n2", "n3"}) {
      common = common || (line0.find(number) != std::string::npos &&
                          line1.find(number) != std::string::npos);
    }
    pairs++;
    same = same && common;
  }
  checker->Check("NumberFlow: one use writes one number to all objects",
                 error.empty() && pairs > 10 && same, error);

  // The largest number in a change.
  auto largest = [&](double large_chance) {
    tester->Configure({{"generators.NumberFlow.large_chance", large_chance}});
    samples = tester->Generate("NumberFlow", "", 200, &error, /*max_depth=*/0);
    double result = 0;
    for (const Sample& sample : samples) {
      fast::Walk(sample.tree->root(), [&](fast::Node* node) {
        auto* change = node->As<fast::AssignmentExpression>();
        if (change != nullptr && fast::Print(change)[0] == 'n') {
          fast::Walk(change, [&](fast::Node* part) {
            auto* number = part->As<fast::NumericLiteral>();
            result = std::max(result, number != nullptr ? number->value : 0);
            return true;
          });
        }
        return true;
      });
    }
    return result;
  };
  bool only_small = largest(0) < 4096;
  for (const Sample& sample : samples) {
    if (!Has(sample, ".resize(")) continue;
    // These operations make a large number from a negative one.
    only_small = only_small && !Has(sample, "new Uint32Array([");
    fast::Walk(sample.tree->root(), [&](fast::Node* node) {
      auto* change = node->As<fast::AssignmentExpression>();
      if (change != nullptr) {
        const std::string text = fast::Print(change);
        only_small = only_small && (text[0] != 'n' ||
                                    text.find(">>> 0") == std::string::npos);
      }
      return true;
    });
  }
  checker->Check("NumberFlow: large_chance=0 makes only small numbers",
                 only_small && error.empty(), error);
  checker->Check("NumberFlow: allocates no memory for a large number",
                 largest(1) > 4294967296.0 && error.empty() &&
                     !AnyHas(samples, ".resize(") && !AnyHas(samples, ".grow("),
                 error);

  tester->Configure({{"codegen.number_flow.change_weight", 0},
                     {"codegen.number_flow.copy_weight", 0},
                     {"codegen.number_flow.keep_weight", 0},
                     {"codegen.number_flow.use_weight", 0},
                     {"codegen.number_flow.nest_weight", 0},
                     {"codegen.number_flow.max_depth", 1},
                     {"codegen.number_flow.max_steps", 16}});
  samples = tester->Generate("NumberFlow", "", 50, &error, /*max_depth=*/0);
  checker->Check("NumberFlow: zero step weights stay within max_depth",
                 error.empty() && samples.size() == 50, error);

  // A write in a loop, in a branch and in straight code. A read is after it.
  tester->Configure({{"generators.NumberFlow.guard_chance", 0.0},
                     {"generators.NumberFlow.max_objects", 1}});
  samples = tester->Generate("NumberFlow", "", 600, &error, /*max_depth=*/0);
  missing =
      FirstMissing(samples, {"i0++) {\n    o0", "} else {\n    o0", "\n  o0"});
  for (const Sample& sample : samples) {
    const size_t end =
        sample.source.find("\n  return ", sample.source.find("function f0("));
    const size_t write = sample.source.rfind("\n  o0", end);
    if (write != std::string::npos &&
        sample.source.rfind("o0", end) < write + 5) {
      missing = "no read in: " + sample.source;
    }
  }
  checker->Check("NumberFlow: writes on several paths and then reads",
                 error.empty() && missing.empty(),
                 error.empty() ? missing : error);
  CheckWideFeedback(tester);
}

}  // namespace

void RunShapeChecks(Checker* checker) {
  ShapeTester tester(checker);
  if (!tester.ready()) {
    return;
  }
  CheckHasVariable(&tester);
  CheckHookCallables(&tester);
  CheckUsingGuards(&tester);
  CheckClosureCalls(&tester);
  CheckSuperCopies(&tester);
  CheckResultCallees(&tester);
  CheckSharedStores(&tester);
  CheckEarlyErrors(&tester);
  CheckNumberFlow(&tester);
}

}  // namespace redline
