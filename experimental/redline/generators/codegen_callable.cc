// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/requirements.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/members.h"

// Function values that are not plain function literals: builtin functions of
// the model, and the callables that the program installs as protocol hooks.
namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

REDLINE_TUNABLE(kBuiltinValueResultChance,
                "codegen.builtin_value.result_chance", 0.8, 0, 1,
                "probability that a builtin function value for a protocol "
                "returns the type that the protocol expects");
REDLINE_TUNABLE(kBuiltinValuePrototypeChance,
                "codegen.builtin_value.prototype_chance", 0.5, 0, 1,
                "probability that a builtin function value is a prototype "
                "method (Array.prototype.at) if the global has one");

REDLINE_TUNABLE(kHookOtherCallableChance, "codegen.hook.other_callable_chance",
                0.2, 0, 1,
                "probability that a protocol hook is not a plain function or "
                "method literal but another kind of callable");
REDLINE_TUNABLE(kHookLiteralWeight, "codegen.hook.literal_weight", 3, 0, 100,
                "relative weight of the new function in a wrapper as the "
                "other callable");
REDLINE_TUNABLE(kHookVariableWeight, "codegen.hook.variable_weight", 1, 0, 100,
                "relative weight of a visible function variable as the other "
                "callable");
REDLINE_TUNABLE(kHookBuiltinWeight, "codegen.hook.builtin_weight", 1, 0, 100,
                "relative weight of a builtin function as the other callable");
REDLINE_TUNABLE(kHookMethodWeight, "codegen.hook.method_weight", 1, 0, 100,
                "relative weight of a method of another object as the other "
                "callable");
REDLINE_TUNABLE(kHookMaxWrappers, "codegen.hook.max_wrappers", 2, 1, 8,
                "most bind() calls and proxies around one hook callable");
REDLINE_TUNABLE(kHookWrapChance, "codegen.hook.wrap_chance", 0.3, 0, 1,
                "probability of each further bind() call or proxy around a "
                "hook callable");
REDLINE_TUNABLE(kHookProxyChance, "codegen.hook.proxy_chance", 0.4, 0, 1,
                "probability that a wrapper is a proxy instead of a bind() "
                "call");
REDLINE_TUNABLE(kHookApplyTrapChance, "codegen.hook.apply_trap_chance", 0.3, 0,
                1,
                "probability that such a proxy has an apply trap that "
                "forwards the call");
REDLINE_TUNABLE(kHookBoundArgumentsChance,
                "codegen.hook.bound_arguments_chance", 0.2, 0, 1,
                "probability that the bind() call also binds arguments");
REDLINE_TUNABLE(kHookMaxBoundArguments, "codegen.hook.max_bound_arguments", 2,
                1, 16, "most arguments that the bind() call of a hook binds");
REDLINE_TUNABLE(kHookPrimitiveReceiverChance,
                "codegen.hook.primitive_receiver_chance", 0.2, 0, 1,
                "probability that the bind() call binds a primitive value as "
                "this instead of an object");
REDLINE_TUNABLE(kHookVariableReceiverChance,
                "codegen.hook.variable_receiver_chance", 0.5, 0, 1,
                "probability that the bind() call binds a visible object as "
                "this instead of a new one");
REDLINE_TUNABLE(kHookMaxReceiverFields, "codegen.hook.max_receiver_fields", 2,
                0, 16,
                "most properties beside the first one in a new object that "
                "the bind() call binds as this");

CodeGen::BuiltinValue CodeGen::BuiltinFunctionValue(JsType result) {
  Random& r = rng();
  Tree* t = tree();
  struct Source {
    const BuiltinGlobal* global;
    std::vector<const BuiltinFunction*> statics;
    std::vector<const BuiltinFunction*> methods;
    bool itself;  // the global is a function: parseInt
  };
  auto collect = [&](JsType wanted) {
    std::vector<Source> sources;
    for (const BuiltinGlobal& g : env().globals()) {
      // The read of a missing nested global (`Temporal.PlainDate`) throws.
      if (ctx_.cannot_throw && g.name.find('.') != std::string_view::npos) {
        continue;
      }
      Source source{&g, {}, {}, false};
      auto matches = [&](JsType type) {
        return wanted == JsType::kUnknown || type == wanted;
      };
      for (const BuiltinFunction& f : g.static_methods) {
        if (matches(f.result)) {
          source.statics.push_back(&f);
        }
      }
      // `Proxy.prototype` does not exist.
      if (g.constructible && g.name != "Proxy") {
        if (const BuiltinType* type = env().ForType(g.instance_type)) {
          for (const BuiltinFunction& f : type->methods) {
            if (matches(f.result)) {
              source.methods.push_back(&f);
            }
          }
        }
      }
      source.itself = g.type == JsType::kFunction && !g.constructible &&
                      matches(g.instance_type);
      if (source.itself || !source.statics.empty() || !source.methods.empty()) {
        sources.push_back(std::move(source));
      }
    }
    return sources;
  };
  std::vector<Source> sources;
  if (result != JsType::kUnknown && r.Chance(kBuiltinValueResultChance())) {
    sources = collect(result);
  }
  if (sources.empty()) {
    sources = collect(JsType::kUnknown);
  }
  BuiltinValue value;
  if (sources.empty()) {
    return value;
  }
  // The global first: some types have many constructors and many methods.
  const Source& s = r.Pick(sources);
  fast::Expression* global = GlobalPath(s.global->name);
  if (!s.methods.empty() &&
      (s.statics.empty() || r.Chance(kBuiltinValuePrototypeChance()))) {
    value.function = *r.Pick(s.methods);
    value.receiver = s.global->instance_type;
    value.expression =
        mk::Member(t, mk::Member(t, global, "prototype"), value.function.name);
    return value;
  }
  if (!s.statics.empty()) {
    value.function = *r.Pick(s.statics);
    value.expression = Property(global, value.function.name);
    return value;
  }
  value.function = BuiltinFunction{s.global->name, s.global->min_args,
                                   s.global->max_args, s.global->instance_type};
  value.function.params = s.global->params;
  value.expression = global;
  return value;
}

fast::Expression* CodeGen::BuiltinConstructor() {
  auto suitable = [](const BuiltinGlobal& g) {
    // `Proxy` has no prototype for a subclass. The read of a missing nested
    // global throws.
    return g.constructible && g.min_args == 0 && g.name != "Proxy" &&
           g.name.find('.') == std::string_view::npos;
  };
  // The type first: some types have many constructors.
  std::vector<JsType> types;
  for (const BuiltinGlobal& g : env().globals()) {
    if (suitable(g) &&
        std::find(types.begin(), types.end(), g.instance_type) == types.end()) {
      types.push_back(g.instance_type);
    }
  }
  if (types.empty()) {
    return mk::Id(tree(), "Object");
  }
  const JsType type = rng().Pick(types);
  std::vector<std::string_view> names;
  for (const BuiltinGlobal& g : env().globals()) {
    if (suitable(g) && g.instance_type == type) {
      names.push_back(g.name);
    }
  }
  return mk::Id(tree(), rng().Pick(names));
}

fast::Expression* CodeGen::VisibleMethod() {
  std::vector<std::string_view> objects;
  for (const redline::Variable& v : ctx_.visible) {
    const BindingInfo* info = ctx_.InfoOf(v.name);
    if (info == nullptr || v.name == "arguments") {
      continue;
    }
    for (const KnownKey& key : info->keys) {
      if (key.arity >= 0) {
        objects.push_back(v.name);
        break;
      }
    }
  }
  if (objects.empty()) {
    return nullptr;
  }
  fast::Expression* object = mk::Id(tree(), rng().Pick(objects));
  std::optional<KnownKey> method =
      RandomKnownKey(ctx_, object, /*methods_only=*/true);
  return method.has_value() ? Property(object, method->name) : nullptr;
}

fast::Expression* CodeGen::BoundFunction(fast::Expression* callable,
                                         const BuiltinValue* builtin) {
  Random& r = rng();
  // A prototype method gets a receiver of its type.
  fast::Expression* receiver = nullptr;
  if (builtin != nullptr && builtin->receiver != JsType::kUnknown) {
    receiver = Instance(builtin->receiver);
  }
  if (receiver == nullptr) {
    if (r.Chance(kHookPrimitiveReceiverChance())) {
      receiver = Literal(r.Pick({JsType::kNumber, JsType::kString,
                                 JsType::kBoolean, JsType::kNullish}));
    } else if (HasVariable(JsType::kObject) &&
               r.Chance(kHookVariableReceiverChance())) {
      receiver = Variable(JsType::kObject);
    } else {
      std::string_view key = RandomMemberPropertyName(r);
      receiver = ObjectAround(Integer(), IsIdentifierName(key) ? key : "a",
                              r.SmallCount(kHookMaxReceiverFields.AsInt()));
    }
  }
  std::vector<fast::Expression*> args = {receiver};
  if (r.Chance(kHookBoundArgumentsChance())) {
    std::vector<fast::Expression*> bound =
        builtin != nullptr ? Arguments(builtin->function)
                           : Arguments(1, kHookMaxBoundArguments.AsInt());
    args.insert(args.end(), bound.begin(), bound.end());
  }
  return mk::CallMethod(tree(), callable, "bind", std::move(args));
}

fast::Expression* CodeGen::FunctionProxy(fast::Expression* callable) {
  Tree* t = tree();
  std::vector<Node*> handler;
  if (rng().Chance(kHookApplyTrapChance())) {
    std::vector<std::string_view> params = {ctx_.builder.FreshName("target"),
                                            ctx_.builder.FreshName("self"),
                                            ctx_.builder.FreshName("args")};
    fast::Expression* forward = mk::CallMethod(
        t, mk::Id(t, "Reflect"), "apply",
        {mk::Id(t, params[0]), mk::Id(t, params[1]), mk::Id(t, params[2])});
    handler.push_back(mk::Method(
        t, "apply", mk::Function(t, "", params, {mk::Return(t, forward)})));
  }
  return mk::New(t, mk::Id(t, "Proxy"),
                 {callable, mk::Object(t, std::move(handler))});
}

namespace {

// True if `function` has a `super` outside of the methods that it contains.
// Such a function must stay a method.
bool UsesSuper(FunctionExpression* function) {
  bool found = AnalyzeRequirements(function->body).needs_super;
  for (fast::Expression* param : function->params) {
    found = found || AnalyzeRequirements(param).needs_super;
  }
  return found;
}

}  // namespace

fast::Expression* CodeGen::HookCallable(fast::Expression* function,
                                        JsType result, HookWork work,
                                        bool* foreign) {
  Random& r = rng();
  Tree* t = tree();
  if (foreign != nullptr) {
    *foreign = false;
  }
  if (!r.Chance(kHookOtherCallableChance())) {
    return function;
  }
  enum Kind { kLiteral, kVariable, kBuiltin, kMethod };
  Kind kind = kLiteral;
  if (work == HookWork::kAny) {
    kind = static_cast<Kind>(
        r.Weighted({kHookLiteralWeight(), kHookVariableWeight(),
                    kHookBuiltinWeight(), kHookMethodWeight()}));
  }
  fast::Expression* callable = nullptr;
  BuiltinValue builtin;
  switch (kind) {
    case kLiteral:
      break;
    case kVariable:
      // Without a function variable, Variable() returns a value of unknown
      // type.
      if (HasVariable(JsType::kFunction)) {
        callable = Variable(JsType::kFunction);
      }
      break;
    case kBuiltin:
      builtin = BuiltinFunctionValue(result);
      callable = builtin.expression;
      break;
    case kMethod:
      // The read can run a getter.
      if (!ctx_.cannot_throw) {
        callable = VisibleMethod();
      }
      break;
  }
  int wrappers = r.SmallCount(kHookMaxWrappers.AsInt(), kHookWrapChance());
  if (callable != nullptr) {
    if (foreign != nullptr) {
      *foreign = true;
    }
    if (ctx_.cannot_throw) {
      // The type of a variable is a guess, and a target can lack a builtin.
      // The read of the function is safe, but bind() can throw.
      wrappers = 0;
    }
  } else {
    callable = function;
    auto* fn = function->As<FunctionExpression>();
    if (fn != nullptr && (kind == kMethod || UsesSuper(fn))) {
      // The function as a method of a new object: `({m() {...}}).m`.
      std::string_view name = RandomMemberMethodName(r);
      bool computed = false;
      fast::Expression* key = LiteralKey(t, name, &computed);
      fast::Property* method = mk::Prop(t, key, fn, computed);
      method->method = true;
      callable = Property(mk::Object(t, {method}), name);
    } else if (wrappers == 0) {
      wrappers = 1;
    }
  }
  for (int i = 0; i < wrappers; i++) {
    if (r.Chance(kHookProxyChance())) {
      callable = FunctionProxy(callable);
    } else {
      callable = BoundFunction(callable, i == 0 && builtin.expression != nullptr
                                             ? &builtin
                                             : nullptr);
    }
  }
  return callable;
}

fast::Property* CodeGen::HookProperty(fast::Expression* key, bool computed,
                                      fast::FunctionExpression* function,
                                      JsType result, HookWork work,
                                      bool* foreign) {
  fast::Expression* callable = HookCallable(function, result, work, foreign);
  fast::Property* property = mk::Prop(tree(), key, callable, computed);
  property->method = callable == function;
  return property;
}

fast::Property* CodeGen::HookProperty(std::string_view name,
                                      fast::FunctionExpression* function,
                                      JsType result, HookWork work,
                                      bool* foreign) {
  return HookProperty(mk::Id(tree(), name), /*computed=*/false, function,
                      result, work, foreign);
}

// static
JsType CodeGen::HookResult(std::string_view name) {
  if (name.starts_with("Symbol.")) {
    name.remove_prefix(7);
  }
  if (name == "iterator" || name == "asyncIterator") {
    return JsType::kIterator;
  }
  if (name == "next" || name == "return" || name == "throw") {
    return JsType::kObject;
  }
  if (name == "toPrimitive" || name == "valueOf") {
    return JsType::kNumber;
  }
  if (name == "toString") {
    return JsType::kString;
  }
  if (name == "hasInstance") {
    return JsType::kBoolean;
  }
  return JsType::kUnknown;
}

}  // namespace redline
