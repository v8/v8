// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/shapes_generators.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/generators/typing_generators.h"

namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

namespace {

using Statements = std::vector<Statement*>;

// Generators share one signature. Not every generator needs every argument.
#define GEN(name)                                  \
  bool Gen##name([[maybe_unused]] GenContext& ctx, \
                 [[maybe_unused]] CodeGen& cg, Statements* out)

Tree* T(GenContext& ctx) { return ctx.tree(); }

Statement* Push(Statements* out, Statement* s) {
  out->push_back(s);
  return s;
}

// The name that the last cg.Declare() or ctx.Declare() registered.
std::string_view LastDeclared(GenContext& ctx) {
  return ctx.visible.front().name;
}

// `try { statement } catch (e) {}` with a fresh name for the exception.
Statement* Guarded(GenContext& ctx, Statement* statement) {
  return mk::Try(ctx.tree(), {statement}, ctx.builder.FreshName("e"), {});
}

// The type guess of the visible variable `name`.
JsType TypeOf(GenContext& ctx, std::string_view name) {
  for (const Variable& v : ctx.visible) {
    if (v.name == name) {
      return v.type;
    }
  }
  return JsType::kUnknown;
}

// The context of the body of an object-literal method at this position.
GenContext MethodContext(const GenContext& ctx) {
  GenContext nested = ctx.Nested(true, false, false, false);
  nested.syntax.in_method = true;
  return nested;
}

// The context of a class field initializer at this position: strict code
// with `this`, but without `arguments`.
GenContext FieldContext(const GenContext& ctx) {
  GenContext nested = ctx.Nested(true, true, false, false);
  nested.syntax.strict = true;
  nested.syntax.in_class_field = true;
  nested.syntax.has_arguments = false;
  nested.syntax.in_method = true;
  nested.syntax.has_super_class = true;
  return nested;
}

// A property name that is an identifier and not __proto__.
std::string_view PlainName(CodeGen& cg) {
  std::string_view name = cg.PropertyName();
  return (name == "__proto__" || !IsIdentifierName(name)) ? "x" : name;
}

// --- Imitation -----------------------------------------------------------

REDLINE_TUNABLE(kImitationMaxStatements, "generators.Imitation.max_statements",
                3, 0, 16,
                "most generated statements in the body of an imitation hook "
                "or class");
REDLINE_TUNABLE(kImitationToPrimitiveChance,
                "generators.Imitation.to_primitive_chance", 0.5, 0, 1,
                "probability that a primitive imitation uses "
                "Symbol.toPrimitive instead of valueOf or toString");
REDLINE_TUNABLE(kImitationSubclassChance,
                "generators.Imitation.subclass_chance", 0.5, 0, 1,
                "probability that an object imitation is an instance of a "
                "class that extends the constructor of the original");
REDLINE_TUNABLE(kImitationClassExpressionChance,
                "generators.Imitation.class_expression_chance", 0.3, 0, 1,
                "probability that the subclass is a class expression");
REDLINE_TUNABLE(kImitationMaxMembers, "generators.Imitation.max_members", 2, 0,
                16,
                "most members of the subclass or properties of the literal "
                "beside __proto__");
REDLINE_TUNABLE(kImitationTrapChance, "generators.Imitation.trap_chance", 0.3,
                0, 1,
                "probability that a function imitation proxy gets a "
                "forwarding trap instead of an empty handler");
REDLINE_TUNABLE(kImitationUseChance, "generators.Imitation.use_chance", 0.5, 0,
                1,
                "probability that the imitation replaces the original in one "
                "operation right away");

// The kind of stand-in that ImitationGenerator builds for a value.
enum class ImitationKind { kPrimitive, kFunction, kObject };

ImitationKind KindOf(JsType type, Random& r) {
  switch (type) {
    case JsType::kNumber:
    case JsType::kString:
    case JsType::kBoolean:
    case JsType::kBigInt:
    case JsType::kSymbol:
    case JsType::kNullish:
      return ImitationKind::kPrimitive;
    case JsType::kFunction:
    case JsType::kClass:
      return ImitationKind::kFunction;
    case JsType::kUnknown:
      return r.Pick({ImitationKind::kPrimitive, ImitationKind::kFunction,
                     ImitationKind::kObject});
    default:
      return ImitationKind::kObject;
  }
}

// `{valueOf() {...}}`, `{toString() {...}}`, or `[Symbol.toPrimitive](hint)`.
Expression* PrimitiveImitation(GenContext& ctx, CodeGen& cg,
                               std::string_view orig, JsType type) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  GenContext nested = MethodContext(ctx);
  const bool to_primitive = r.Chance(kImitationToPrimitiveChance());
  std::vector<std::string_view> params;
  if (to_primitive) {
    params.push_back(ctx.builder.FreshName("hint"));
    nested.Declare(params.back(), JsType::kString);
  }
  CodeGen inner(nested);
  Statements body =
      inner.Body(nested, r.SmallCount(kImitationMaxStatements.AsInt()));
  body.push_back(mk::Return(t, mk::Id(t, orig)));
  FunctionExpression* fn = mk::Function(t, "", params, std::move(body));
  if (!to_primitive) {
    const char* name = type == JsType::kString ? "toString" : "valueOf";
    return mk::Object(t,
                      {cg.HookProperty(name, fn, CodeGen::HookResult(name))});
  }
  return mk::Object(
      t, {cg.HookProperty(mk::Member(t, mk::Id(t, "Symbol"), "toPrimitive"),
                          /*computed=*/true, fn,
                          CodeGen::HookResult("toPrimitive"))});
}

// A handler trap that runs generated code and then forwards to Reflect.
Property* ForwardingTrap(GenContext& ctx) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  struct Trap {
    const char* name;
    int params;
  };
  static const Trap kTraps[] = {{"apply", 3}, {"construct", 3}, {"get", 3},
                                {"has", 2},   {"set", 4},       {"ownKeys", 1}};
  const Trap& trap = kTraps[r.Index(sizeof(kTraps) / sizeof(kTraps[0]))];
  GenContext nested = MethodContext(ctx);
  std::vector<std::string_view> params;
  for (int i = 0; i < trap.params; i++) {
    params.push_back(ctx.builder.FreshName(i == 0 ? "target" : "a"));
    nested.Declare(params.back(),
                   i == 0 ? JsType::kFunction : JsType::kUnknown);
  }
  CodeGen inner(nested);
  Statements body =
      inner.Body(nested, r.SmallCount(kImitationMaxStatements.AsInt()));
  std::vector<Expression*> args;
  args.reserve(params.size());
  for (std::string_view p : params) {
    args.push_back(mk::Id(t, p));
  }
  body.push_back(mk::Return(
      t, mk::CallMethod(t, mk::Id(t, "Reflect"), trap.name, std::move(args))));
  return mk::Method(t, trap.name, mk::Function(t, "", params, std::move(body)));
}

// Members of a class that extends the constructor of the original. They are
// fields, methods and getters with shared names. Thus they can shadow the
// members of the original.
std::vector<Node*> SubclassMembers(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  std::vector<Node*> members;
  const int n = r.SmallCount(kImitationMaxMembers.AsInt());
  for (int i = 0; i < n; i++) {
    std::string_view name = PlainName(cg);
    if (name == "constructor") {
      // A class element with this name is the constructor or an error.
      name = "x";
    }
    GenContext nested = MethodContext(ctx);
    nested.syntax.strict = true;
    nested.syntax.has_super_class = true;
    CodeGen inner(nested);
    switch (r.Index(3)) {
      case 0: {
        GenContext field = FieldContext(ctx);
        CodeGen fcg(field);
        members.push_back(
            mk::ClassField(t, name, fcg.Value(JsType::kUnknown, 1), false));
        break;
      }
      case 1: {
        Statements body =
            inner.Body(nested, r.SmallCount(kImitationMaxStatements.AsInt()));
        body.push_back(mk::Return(t, inner.Value(JsType::kUnknown, 1)));
        members.push_back(
            mk::ClassMethod(t, name, mk::Function(t, "", {}, std::move(body)),
                            MethodKind::kGet, false));
        break;
      }
      default: {
        std::vector<Expression*> params = cg.Parameters(nested, 1);
        Statements body =
            inner.Body(nested, r.SmallCount(kImitationMaxStatements.AsInt()));
        body.push_back(mk::Return(t, inner.Value(JsType::kUnknown, 1)));
        FunctionExpression* fn = mk::Function(t, "", {}, std::move(body));
        fn->params = std::move(params);
        members.push_back(mk::ClassMethod(t, name, fn));
        break;
      }
    }
  }
  return members;
}

// Fuzzilli's ImitationGenerator (CodeGenerators.swift:3396). It builds a
// stand-in for a value. A primitive gets an object with a `valueOf`,
// `toString`, or `Symbol.toPrimitive` hook. A function gets a proxy. An object
// gets a subclass instance, or an object with the original as prototype.
GEN(Imitation) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  std::string_view orig;
  if (Identifier* id = cg.Variable()) {
    orig = id->name;
  } else {
    // Missing data is normal: imitate a new value.
    Expression* value = cg.Value();
    Push(out, cg.Declare(value, ctx.builder.GuessExpressionType(value)));
    orig = LastDeclared(ctx);
  }
  const JsType type = TypeOf(ctx, orig);
  switch (KindOf(type, r)) {
    case ImitationKind::kPrimitive: {
      Push(out, cg.Declare(PrimitiveImitation(ctx, cg, orig, type),
                           JsType::kObject, "w"));
      break;
    }
    case ImitationKind::kFunction: {
      std::vector<Node*> handler;
      if (r.Chance(kImitationTrapChance())) {
        handler.push_back(ForwardingTrap(ctx));
      }
      Expression* proxy = mk::New(t, mk::Id(t, "Proxy"),
                                  {mk::Id(t, orig), mk::Object(t, handler)});
      // A proxy of a primitive throws, and the type of a variable is a guess.
      cg.DeclareMaybeGuarded(out, proxy, JsType::kFunction, "w",
                             type == JsType::kUnknown ? 1.0 : 0.0);
      break;
    }
    case ImitationKind::kObject: {
      if (r.Chance(kImitationSubclassChance())) {
        // class extends orig.constructor {...}, then new. The constructor can
        // be missing or reject the arguments, so both steps are guarded.
        Expression* super_class = mk::Member(t, mk::Id(t, orig), "constructor");
        std::vector<Node*> members = SubclassMembers(ctx, cg);
        Expression* cls = nullptr;
        if (r.Chance(kImitationClassExpressionChance())) {
          cls = mk::Class(t, "", super_class, std::move(members));
        } else {
          std::string_view name = ctx.builder.FreshName("C");
          Statements guarded = {
              mk::ClassDecl(t, name, super_class, std::move(members))};
          std::string_view holder = ctx.builder.FreshName("C");
          Push(out, mk::Let(t, holder, nullptr));
          guarded.push_back(
              cg.Stmt(mk::Assign(t, mk::Id(t, holder), mk::Id(t, name))));
          Push(out, mk::Try(t, std::move(guarded), "", {}));
          ctx.Declare(holder, JsType::kClass);
          cls = mk::Id(t, holder);
        }
        cg.DeclareMaybeGuarded(out, mk::New(t, cls, cg.Arguments(0, 2)),
                               JsType::kObject, "w", 1.0);
      } else {
        std::vector<Node*> properties = {
            mk::Prop(t, "__proto__", mk::Id(t, orig))};
        const int n = r.SmallCount(kImitationMaxMembers.AsInt());
        for (int i = 0; i < n; i++) {
          properties.push_back(
              mk::Prop(t, PlainName(cg), cg.Value(JsType::kUnknown, 1)));
        }
        Push(out, cg.Declare(mk::Object(t, std::move(properties)),
                             JsType::kObject, "w"));
      }
      break;
    }
  }
  if (r.Chance(kImitationUseChance())) {
    // Use the imitation where the original fits: a conversion, a property
    // load, a comparison or a call.
    Expression* w = mk::Id(t, LastDeclared(ctx));
    Expression* use = nullptr;
    switch (r.Index(4)) {
      case 0:
        use = mk::Binary(t, CodeGen::RandomArithmeticOp(r), w,
                         cg.Value(JsType::kNumber, 1));
        break;
      case 1:
        use = mk::Template(t, {"", ""}, {w});
        break;
      case 2:
        use = cg.Property(w);
        break;
      default:
        use = mk::Binary(t, CodeGen::RandomComparisonOp(r), w, mk::Id(t, orig));
        break;
    }
    cg.DeclareMaybeGuarded(out, use, JsType::kUnknown, "v", 1.0);
  }
  return true;
}

// --- LiteralFactory ------------------------------------------------------

REDLINE_TUNABLE(kLiteralFactoryMaxParams,
                "generators.LiteralFactory.max_params", 3, 0, 8,
                "most parameters of the factory function");
REDLINE_TUNABLE(kLiteralFactoryMaxStatements,
                "generators.LiteralFactory.max_statements", 3, 0, 16,
                "most generated statements before the returned literal");
REDLINE_TUNABLE(kLiteralFactoryMinCalls, "generators.LiteralFactory.min_calls",
                5, 1, 100, "fewest calls of the factory");
REDLINE_TUNABLE(kLiteralFactoryMaxCalls, "generators.LiteralFactory.max_calls",
                10, 1, 100, "most calls of the factory");
REDLINE_TUNABLE(kLiteralFactoryArrayChance,
                "generators.LiteralFactory.array_chance", 0.25, 0, 1,
                "probability that the factory returns an array literal "
                "instead of an object literal");
REDLINE_TUNABLE(kLiteralFactoryParamValueChance,
                "generators.LiteralFactory.param_value_chance", 0.6, 0, 1,
                "probability that a value of the literal is a parameter");
REDLINE_TUNABLE(kLiteralFactoryMaxFields,
                "generators.LiteralFactory.max_fields", 5, 1, 32,
                "most fields or elements of the returned literal");
REDLINE_TUNABLE(kLiteralFactoryCollectChance,
                "generators.LiteralFactory.collect_chance", 0.7, 0, 1,
                "probability that the loop collects the results in an array");

// Fuzzilli's ObjectBuilderFunctionGenerator (CodeGenerators.swift:629). A
// function returns a literal and runs 5-10 times, so that the literal's
// allocation site and boilerplate get feedback from many calls.
GEN(LiteralFactory) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  std::string_view name = ctx.builder.FreshName("mk");
  GenContext nested = ctx.Nested(true, false, false, false);
  std::vector<std::string_view> params;
  const int np = static_cast<int>(r.Range(0, kLiteralFactoryMaxParams.AsInt()));
  for (int i = 0; i < np; i++) {
    params.push_back(ctx.builder.FreshName("a"));
    nested.Declare(params.back(), JsType::kUnknown);
  }
  CodeGen inner(nested);
  Statements body =
      inner.Body(nested, r.SmallCount(kLiteralFactoryMaxStatements.AsInt()));
  // The values of the literal: mostly the parameters, so that each call
  // makes the same shape with other values.
  auto value = [&]() -> Expression* {
    if (!params.empty() && r.Chance(kLiteralFactoryParamValueChance())) {
      return mk::Id(t, r.Pick(params));
    }
    return inner.Value(JsType::kUnknown, 1);
  };
  const int fields = 1 + r.SmallCount(kLiteralFactoryMaxFields.AsInt() - 1);
  Expression* literal = nullptr;
  if (r.Chance(kLiteralFactoryArrayChance())) {
    std::vector<Expression*> elements;
    for (int i = 0; i < fields; i++) {
      elements.push_back(value());
    }
    literal = mk::Array(t, std::move(elements));
  } else {
    std::vector<Node*> properties;
    std::vector<std::string_view> used;
    for (int i = 0; i < fields; i++) {
      std::string_view key = PlainName(cg);
      if (std::find(used.begin(), used.end(), key) != used.end()) {
        continue;
      }
      used.push_back(key);
      properties.push_back(mk::Prop(t, key, value()));
    }
    literal = mk::Object(t, std::move(properties));
  }
  body.push_back(mk::Return(t, literal));
  Push(out, mk::FunctionDecl(t, name, params, std::move(body)));
  ctx.Declare(name, JsType::kFunction);
  // The calls: a loop whose counter and the visible values are the
  // arguments.
  const int min_calls = kLiteralFactoryMinCalls.AsInt();
  const int calls = static_cast<int>(
      r.Range(min_calls, std::max(min_calls, kLiteralFactoryMaxCalls.AsInt())));
  std::string_view counter = ctx.builder.FreshName("i");
  GenContext loop = ctx.Inner(true, false);
  loop.Declare(counter, JsType::kNumber, /*is_constant=*/true);
  CodeGen lcg(loop);
  std::vector<Expression*> args;
  for (int i = 0; i < np; i++) {
    args.push_back(r.Coin() ? static_cast<Expression*>(mk::Id(t, counter))
                            : lcg.Value(JsType::kUnknown, 1));
  }
  Expression* call = mk::Call(t, mk::Id(t, name), std::move(args));
  Statement* loop_body = nullptr;
  if (r.Chance(kLiteralFactoryCollectChance())) {
    std::string_view results = ctx.builder.FreshName("objs");
    Push(out, mk::Const(t, results, mk::Array(t, {})));
    loop_body = lcg.Stmt(mk::CallMethod(t, mk::Id(t, results), "push", {call}));
    ctx.Declare(results, JsType::kArray, true);
  } else {
    loop_body = lcg.Stmt(call);
  }
  Push(out, mk::CountedLoop(t, counter, mk::Num(t, calls),
                            mk::Block(t, {loop_body})));
  return true;
}

// --- ObjectFlow ----------------------------------------------------------

REDLINE_TUNABLE(kObjectFlowMaxNames, "generators.ObjectFlow.max_names", 4, 1,
                16, "most field names that the objects of one program share");
REDLINE_TUNABLE(kObjectFlowMaxFields, "generators.ObjectFlow.max_fields", 6, 1,
                32, "most fields of a new object");
REDLINE_TUNABLE(kObjectFlowSharedNameChance,
                "generators.ObjectFlow.shared_name_chance", 0.75, 0, 1,
                "probability that a field of a new object has a shared name "
                "instead of a name of its own");
REDLINE_TUNABLE(kObjectFlowMaxMakers, "generators.ObjectFlow.max_makers", 2, 1,
                8,
                "most makers: functions, constructors and classes that make "
                "an object");
REDLINE_TUNABLE(kObjectFlowMaxMakerParams,
                "generators.ObjectFlow.max_maker_params", 2, 0, 8,
                "most parameters of a maker");
REDLINE_TUNABLE(kObjectFlowMakerMaxStatements,
                "generators.ObjectFlow.maker_max_statements", 2, 0, 16,
                "most computations in a maker before it makes the object");
REDLINE_TUNABLE(kObjectFlowConstructorChance,
                "generators.ObjectFlow.constructor_chance", 0.3, 0, 1,
                "probability that a maker is a constructor function or a "
                "class instead of a function that returns an object literal");
REDLINE_TUNABLE(kObjectFlowLocalMakerChance,
                "generators.ObjectFlow.local_maker_chance", 0.25, 0, 1,
                "probability that a literal maker is a closure in the "
                "function, where it can use the values of the function");
REDLINE_TUNABLE(kObjectFlowOutlineChance,
                "generators.ObjectFlow.outline_chance", 0.25, 0, 1,
                "probability that a maker or an accessor gets "
                "%DisableEagerInlining or %NeverOptimizeFunction");
REDLINE_TUNABLE(kObjectFlowMaxOuterObjects,
                "generators.ObjectFlow.max_outer_objects", 2, 0, 8,
                "most objects that exist before the calls of the function");
REDLINE_TUNABLE(kObjectFlowVisibleObjectChance,
                "generators.ObjectFlow.visible_object_chance", 0.3, 0, 1,
                "probability that such an object is a visible variable "
                "instead of a new object");
REDLINE_TUNABLE(kObjectFlowMaxAccessors, "generators.ObjectFlow.max_accessors",
                2, 0, 8,
                "most accessor functions: each one stores or loads one field "
                "of its parameter");
REDLINE_TUNABLE(kObjectFlowMaxParams, "generators.ObjectFlow.max_params", 3, 1,
                8, "most parameters of the function");
REDLINE_TUNABLE(kObjectFlowObjectParamChance,
                "generators.ObjectFlow.object_param_chance", 0.3, 0, 1,
                "probability that a parameter of the function is an object "
                "instead of a number");
REDLINE_TUNABLE(kObjectFlowMaxObjects, "generators.ObjectFlow.max_objects", 2,
                1, 8, "most object variables that the function declares");
REDLINE_TUNABLE(kObjectFlowMinSteps, "generators.ObjectFlow.min_steps", 3, 1,
                64, "fewest steps in the function");
REDLINE_TUNABLE(kObjectFlowMaxSteps, "generators.ObjectFlow.max_steps", 10, 1,
                64, "most steps in the function");
REDLINE_TUNABLE(kObjectFlowMaxBlockSteps,
                "generators.ObjectFlow.max_block_steps", 2, 1, 16,
                "most steps in the block of an if statement or a loop");
REDLINE_TUNABLE(kObjectFlowMaxLoopCount, "generators.ObjectFlow.max_loop_count",
                4, 1, 1000, "most iterations of a loop in the function");
REDLINE_TUNABLE(kObjectFlowStoreWeight, "generators.ObjectFlow.store_weight", 4,
                0, 100, "weight of the step `o.x = v`");
REDLINE_TUNABLE(kObjectFlowLoadWeight, "generators.ObjectFlow.load_weight", 3,
                0, 100, "weight of the step `let v = o.x`");
REDLINE_TUNABLE(kObjectFlowUpdateWeight, "generators.ObjectFlow.update_weight",
                2, 0, 100,
                "weight of a step that loads a field and stores it again");
REDLINE_TUNABLE(kObjectFlowRebindWeight, "generators.ObjectFlow.rebind_weight",
                2, 0, 100,
                "weight of a step that gives an object variable another "
                "object");
REDLINE_TUNABLE(kObjectFlowAccessorWeight,
                "generators.ObjectFlow.accessor_weight", 2, 0, 100,
                "weight of a step that calls an accessor function");
REDLINE_TUNABLE(kObjectFlowEscapeWeight, "generators.ObjectFlow.escape_weight",
                1, 0, 100,
                "weight of a step that stores an object of the function in a "
                "field of another object");
REDLINE_TUNABLE(kObjectFlowBranchWeight, "generators.ObjectFlow.branch_weight",
                2, 0, 100, "weight of an if statement with steps");
REDLINE_TUNABLE(kObjectFlowLoopWeight, "generators.ObjectFlow.loop_weight", 1,
                0, 100, "weight of a short loop with steps");
REDLINE_TUNABLE(kObjectFlowAllocationChance,
                "generators.ObjectFlow.allocation_chance", 0.6, 0, 1,
                "probability that an object comes from a maker or a literal "
                "instead of an object that exists");
REDLINE_TUNABLE(kObjectFlowNumberValueChance,
                "generators.ObjectFlow.number_value_chance", 0.7, 0, 1,
                "probability that a value is a number instead of an object, "
                "a string, a boolean, null or undefined");
REDLINE_TUNABLE(kObjectFlowDynamicValueChance,
                "generators.ObjectFlow.dynamic_value_chance", 0.5, 0, 1,
                "probability that a number is a parameter, a loaded field or "
                "a computation with them instead of a literal");
REDLINE_TUNABLE(kObjectFlowDoubleChance, "generators.ObjectFlow.double_chance",
                0.5, 0, 1,
                "probability that a number literal or a number argument is a "
                "double instead of an integer");
REDLINE_TUNABLE(kObjectFlowMaxWarmupCalls,
                "generators.ObjectFlow.max_warmup_calls", 4, 1, 64,
                "most calls of the function before the optimization request");
REDLINE_TUNABLE(kObjectFlowLoopWarmupChance,
                "generators.ObjectFlow.loop_warmup_chance", 0.3, 0, 1,
                "probability that a loop makes the calls before the "
                "optimization request");
REDLINE_TUNABLE(kObjectFlowLoopCount, "generators.ObjectFlow.loop_count", 100,
                1, 10000, "iterations of the loop that calls the function");
REDLINE_TUNABLE(kObjectFlowMaxArgumentLists,
                "generators.ObjectFlow.max_argument_lists", 2, 1, 8,
                "most different argument lists among the calls of the "
                "function");
REDLINE_TUNABLE(kObjectFlowWarmupReuseChance,
                "generators.ObjectFlow.warmup_reuse_chance", 0.9, 0, 1,
                "probability that a call before the optimization request "
                "reuses an earlier argument list");
REDLINE_TUNABLE(kObjectFlowOptimizedReuseChance,
                "generators.ObjectFlow.optimized_reuse_chance", 0.5, 0, 1,
                "probability that a call of the optimized function reuses an "
                "earlier argument list");
REDLINE_TUNABLE(kObjectFlowTurbofanChance,
                "generators.ObjectFlow.turbofan_chance", 0.6, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");
REDLINE_TUNABLE(kObjectFlowExtraCallChance,
                "generators.ObjectFlow.extra_call_chance", 0.3, 0, 1,
                "probability of a second call of the optimized function");
REDLINE_TUNABLE(kObjectFlowOtherTypesChance,
                "generators.ObjectFlow.other_types_chance", 0.15, 0, 1,
                "probability of a last call with objects of other shapes and "
                "values of other types, to force a deoptimization");

REDLINE_TUNABLE(kObjectFlowIdentityChance,
                "generators.ObjectFlow.identity_chance", 0.4, 0, 1,
                "probability that the program also tests the identity of its "
                "objects and gives them more than one name");
REDLINE_TUNABLE(kObjectFlowIdentityStepChance,
                "generators.ObjectFlow.identity_step_chance", 0.5, 0, 1,
                "probability that a step of such a program is an identity "
                "step");
REDLINE_TUNABLE(kObjectFlowLateInlineChance,
                "generators.ObjectFlow.late_inline_chance", 0.3, 0, 1,
                "probability that such a program calls %DisableEagerInlining "
                "for a maker or a helper");
REDLINE_TUNABLE(kObjectFlowStoredTestChance,
                "generators.ObjectFlow.stored_test_chance", 0.25, 0, 1,
                "probability that a variable holds the result of a test before "
                "the program uses it");
REDLINE_TUNABLE(kObjectFlowMaxCases, "generators.ObjectFlow.max_cases", 2, 1, 8,
                "most cases beside the default case in a switch on an object");
REDLINE_TUNABLE(kObjectFlowMaxTestDepth, "generators.ObjectFlow.max_test_depth",
                2, 1, 8, "most nested blocks around the code of a test");
REDLINE_TUNABLE(kObjectFlowElseChance, "generators.ObjectFlow.else_chance", 0.8,
                0, 1, "probability that a test has an else block");
REDLINE_TUNABLE(kObjectFlowExitChance, "generators.ObjectFlow.exit_chance", 0.3,
                0, 1,
                "probability that one path of a test ends with break, "
                "continue, return or throw");
REDLINE_TUNABLE(kObjectFlowNullChance, "generators.ObjectFlow.null_chance", 0.2,
                0, 1,
                "probability that an object variable gets null or undefined");
REDLINE_TUNABLE(kObjectFlowMaxHelpers, "generators.ObjectFlow.max_helpers", 2,
                0, 8, "most helper functions with 2 object parameters");
REDLINE_TUNABLE(kObjectFlowMaxHelperSteps,
                "generators.ObjectFlow.max_helper_steps", 2, 1, 16,
                "most steps in a helper");
REDLINE_TUNABLE(kObjectFlowMaxHelperCalls,
                "generators.ObjectFlow.max_helper_calls", 2, 0, 16,
                "most calls of a helper before the calls of the function");
REDLINE_TUNABLE(kObjectFlowMaxSelector, "generators.ObjectFlow.max_selector", 3,
                1, 64, "largest value of the parameter that selects paths");
REDLINE_TUNABLE(kObjectFlowMaxWarmSelector,
                "generators.ObjectFlow.max_warm_selector", 1, 0, 64,
                "largest value of this parameter before the optimization "
                "request, so that some paths have no feedback");

// A number literal that is not an integer. V8 keeps such a number as a
// double.
Expression* DoubleLiteral(CodeGen& cg) {
  NumericLiteral* literal = cg.Number()->Cast<NumericLiteral>();
  if (std::trunc(literal->value) == literal->value) {
    // cg.Number() also makes integers.
    literal->value += 0.5;
  }
  return literal;
}

// True if a store to `o.name` only changes a data property of a plain
// object. The other names can change the prototype of the object or its
// conversion to a primitive, or they are not valid as a class field.
bool IsPlainFieldName(std::string_view name) {
  return IsIdentifierName(name) && name != "__proto__" &&
         name != "constructor" && name != "valueOf" && name != "toString";
}

// Makes one ObjectFlow program. The objects of the program have a few
// shapes that share field names. Makers make the objects, and accessor
// functions store or load one field. One function moves the objects between
// its variables, and it stores and loads their fields with values of
// different representations. The program calls the function, requests its
// optimization and calls it again. The compiler can then inline the makers,
// remove allocations and specialize each field access for the shapes.
//
// An identity program also compares its objects, and gives them more names by
// stores, calls, paths and iterations. A selector parameter chooses the paths,
// and the warm-up calls run only some of them. A path can let an object escape
// or deoptimize the function.
//
// MapTransitionFocus (template_generators.cc) makes such steps at the top
// level of a program.
class ObjectFlow {
 public:
  ObjectFlow(GenContext& ctx, CodeGen& cg, Statements* out)
      : ctx_(ctx), cg_(cg), r_(ctx.rng()), t_(ctx.tree()), out_(out) {}

  void Build() {
    identity_ = r_.Chance(kObjectFlowIdentityChance());
    const int names =
        static_cast<int>(r_.Range(1, kObjectFlowMaxNames.AsInt()));
    while (static_cast<int>(names_.size()) < names) {
      std::string_view name = cg_.PropertyName();
      if (!IsPlainFieldName(name) || Contains(names_, name)) {
        name = ctx_.builder.FreshName("p");
      }
      names_.push_back(name);
    }
    // Literal makers can be closures in the function. The function declares
    // them.
    int local_makers = 0;
    const int makers = 1 + r_.SmallCount(kObjectFlowMaxMakers.AsInt() - 1);
    for (int i = 0; i < makers; i++) {
      if (r_.Chance(kObjectFlowConstructorChance())) {
        DeclareOuterMaker(r_.Coin() ? MakerKind::kConstructor
                                    : MakerKind::kClass);
      } else if (r_.Chance(kObjectFlowLocalMakerChance())) {
        local_makers++;
      } else {
        DeclareOuterMaker(MakerKind::kLiteral);
      }
    }
    DeclareOuterObjects();
    DeclareAccessors();
    function_ = ctx_.builder.FreshName("f");
    if (identity_) {
      shared_ = ctx_.builder.FreshName("g");
      Push(out_, mk::Let(t_, shared_, Allocation()));
      ctx_.Declare(shared_, JsType::kObject);
      // `function get(k) { return k ? g : null; }`
      outside_ = ctx_.builder.FreshName("get");
      selector_ = ctx_.builder.FreshName("k");
      Push(out_, mk::FunctionDecl(
                     t_, outside_, {selector_},
                     {mk::Return(t_, mk::Cond(t_, Id(selector_), Id(shared_),
                                              cg_.Nullish()))}));
      ctx_.Declare(outside_, JsType::kFunction);
      PushNative("NeverOptimizeFunction", outside_);
      // A path can throw, and a store to an alias can remove an object.
      guard_ = true;
      const int64_t helpers = r_.Range(0, kObjectFlowMaxHelpers.AsInt());
      for (int64_t i = 0; i < helpers; i++) {
        DeclareHelper();
      }
    }
    DeclareFunction(local_makers);
    CallFunction();
  }

 private:
  enum class MakerKind { kLiteral, kConstructor, kClass };
  // A function that returns an object literal, a constructor function or a
  // class.
  struct Maker {
    std::string_view name;
    int arity;
    bool construct;  // a call needs `new`
    bool local;      // a closure in the function
  };
  // `function put(o, v) { o.x = v; }` or `function get(o) { return o.x; }`.
  struct Accessor {
    std::string_view name;
    bool is_store;
  };
  // A parameter of the function. A number parameter gets doubles or
  // integers in the calls before the optimization request.
  struct Parameter {
    std::string_view name;
    bool is_object;
    bool is_double;
  };
  // A field, an element or a captured variable that holds an object.
  struct Place {
    Expression* load;
    Expression* target;
    bool is_object;  // false if the place can hold another value
  };

  static bool Contains(const std::vector<std::string_view>& list,
                       std::string_view name) {
    return std::find(list.begin(), list.end(), name) != list.end();
  }
  Expression* Id(std::string_view name) { return mk::Id(t_, name); }
  Statement* Stmt(Expression* e) { return mk::ExprStmt(t_, e); }
  void PushNative(std::string_view native, std::string_view function) {
    Push(out_, Stmt(mk::Native(t_, native, {Id(function)})));
  }

  // --- values ----------------------------------------------------------------

  Expression* Number(bool is_double) {
    return is_double ? DoubleLiteral(cg_) : cg_.Integer();
  }

  // A number: a literal, a variable of values_ or an operation with such a
  // variable. A variable of values_ holds a number in most calls.
  Expression* NumberValue() {
    if (values_.empty() || !r_.Chance(kObjectFlowDynamicValueChance())) {
      return Number(r_.Chance(kObjectFlowDoubleChance()));
    }
    Expression* variable = Id(r_.Pick(values_));
    if (r_.Coin()) {
      return variable;
    }
    return mk::Binary(t_, CodeGen::RandomArithmeticOp(r_), variable,
                      Number(r_.Chance(kObjectFlowDoubleChance())));
  }

  // A value for a field or an argument. Only with `allocate`, an object
  // value can be a new object.
  Expression* Value(bool allocate) {
    if (r_.Chance(kObjectFlowNumberValueChance())) {
      return NumberValue();
    }
    if (r_.Coin()) {
      if (Expression* object = Source(allocate)) {
        return object;
      }
    }
    switch (r_.Index(3)) {
      case 0:
        return cg_.String();
      case 1:
        return cg_.Boolean();
      default:
        return cg_.Nullish();
    }
  }

  // --- objects ---------------------------------------------------------------

  // The field names of a new object, in the order of the fields. Shared
  // names are at different offsets in different shapes.
  std::vector<std::string_view> FieldNames() {
    const int count =
        static_cast<int>(r_.Range(1, kObjectFlowMaxFields.AsInt()));
    std::vector<std::string_view> unused = names_;
    std::vector<std::string_view> fields;
    for (int i = 0; i < count; i++) {
      if (!unused.empty() && r_.Chance(kObjectFlowSharedNameChance())) {
        const size_t pick = r_.Index(unused.size());
        fields.push_back(unused[pick]);
        unused.erase(unused.begin() + static_cast<ptrdiff_t>(pick));
      } else {
        fields.push_back(ctx_.builder.FreshName("p"));
      }
    }
    return fields;
  }

  Expression* Literal(const std::vector<std::string_view>& fields) {
    std::vector<Node*> properties;
    for (std::string_view field : fields) {
      properties.push_back(mk::Prop(t_, field, Value(false)));
    }
    return mk::Object(t_, std::move(properties));
  }

  // A new object: a call of a maker that is in scope, or a literal.
  Expression* Allocation() {
    std::vector<const Maker*> in_scope;
    for (const Maker& maker : makers_) {
      if (in_function_ || !maker.local) {
        in_scope.push_back(&maker);
      }
    }
    const size_t pick = r_.Index(in_scope.size() + 1);
    if (pick == in_scope.size()) {
      return Literal(FieldNames());
    }
    return MakerCall(*in_scope[pick]);
  }

  Expression* MakerCall(const Maker& maker) {
    std::vector<Expression*> args;
    for (int i = 0; i < maker.arity; i++) {
      args.push_back(Value(false));
    }
    if (maker.construct) {
      return mk::New(t_, Id(maker.name), std::move(args));
    }
    return mk::Call(t_, Id(maker.name), std::move(args));
  }

  // An object: a new object, or an object that a variable in scope holds.
  // Without `allocate`, the result is nullptr if no such variable exists.
  Expression* Source(bool allocate) {
    std::vector<std::string_view> existing = objects_;
    existing.insert(existing.end(), outers_.begin(), outers_.end());
    if (allocate &&
        (existing.empty() || r_.Chance(kObjectFlowAllocationChance()))) {
      return Allocation();
    }
    return existing.empty() ? nullptr : Id(r_.Pick(existing));
  }

  // `o.x` for an object in scope and a shared name.
  Expression* Field() { return mk::Member(t_, Source(false), r_.Pick(names_)); }

  // --- declarations before the function --------------------------------------

  // Declares a maker and adds it to makers_. The body of the maker can use
  // the variables of values_ and its parameters.
  Statement* DeclareMaker(MakerKind kind, bool local) {
    const bool construct = kind != MakerKind::kLiteral;
    std::string_view name = ctx_.builder.FreshName(construct ? "C" : "mk");
    std::vector<std::string_view> fields = FieldNames();
    std::vector<Node*> members;
    if (kind == MakerKind::kClass) {
      // Some fields are class fields. A class field cannot use the
      // parameters of the constructor.
      const size_t class_fields = r_.Index(fields.size() + 1);
      for (size_t i = 0; i < class_fields; i++) {
        members.push_back(mk::ClassField(t_, fields[i], Value(false)));
      }
      fields.erase(fields.begin(),
                   fields.begin() + static_cast<ptrdiff_t>(class_fields));
    }
    const size_t outer_values = values_.size();
    std::vector<std::string_view> params;
    const int arity =
        static_cast<int>(r_.Range(0, kObjectFlowMaxMakerParams.AsInt()));
    for (int i = 0; i < arity; i++) {
      params.push_back(ctx_.builder.FreshName("a"));
      values_.push_back(params.back());
    }
    Statements body;
    const int computations =
        r_.SmallCount(kObjectFlowMakerMaxStatements.AsInt());
    for (int i = 0; i < computations; i++) {
      std::string_view value = ctx_.builder.FreshName("v");
      body.push_back(mk::Let(t_, value, NumberValue()));
      values_.push_back(value);
    }
    if (construct) {
      for (std::string_view field : fields) {
        body.push_back(Stmt(
            mk::Assign(t_, mk::Member(t_, mk::This(t_), field), Value(false))));
      }
    } else {
      body.push_back(mk::Return(t_, Literal(fields)));
    }
    values_.resize(outer_values);
    makers_.push_back({name, arity, construct, local});
    if (kind != MakerKind::kClass) {
      return mk::FunctionDecl(t_, name, params, std::move(body));
    }
    members.push_back(mk::ClassMethod(
        t_, "constructor", mk::Function(t_, "", params, std::move(body)),
        MethodKind::kConstructor));
    return mk::ClassDecl(t_, name, nullptr, std::move(members));
  }

  void DeclareOuterMaker(MakerKind kind) {
    Push(out_, DeclareMaker(kind, /*local=*/false));
    const Maker& maker = makers_.back();
    ctx_.Declare(maker.name,
                 maker.construct ? JsType::kClass : JsType::kFunction,
                 kind == MakerKind::kClass);
    ctx_.builder.RecordInfo(maker.name)
        .parameters.assign(static_cast<size_t>(maker.arity), JsType::kNumber);
    PrepareCallee(maker.name);
  }

  // Gives `callee` feedback, so that the function can inline it. Some
  // callees get %DisableEagerInlining or %NeverOptimizeFunction. The
  // function then inlines the callee late, or it calls the callee.
  void PrepareCallee(std::string_view callee) {
    const bool outline = r_.Chance(kObjectFlowOutlineChance());
    if (outline && r_.Coin()) {
      PushNative("NeverOptimizeFunction", callee);
      return;
    }
    PushNative("PrepareFunctionForOptimization", callee);
    if (outline || (identity_ && r_.Chance(kObjectFlowLateInlineChance()))) {
      PushNative("DisableEagerInlining", callee);
    }
  }

  // Objects that exist before the calls of the function. Each call of the
  // function sees the fields that the earlier calls stored. Some objects
  // are visible variables. The type of a visible variable is a guess, so
  // the initializers of the new objects do not use them.
  void DeclareOuterObjects() {
    const int count = r_.SmallCount(kObjectFlowMaxOuterObjects.AsInt());
    // Select the visible variables before the declarations of the new
    // objects. A new object replaces a variable that is not applicable.
    std::vector<std::string_view> visible;
    int fresh = 0;
    for (int i = 0; i < count; i++) {
      Identifier* object = r_.Chance(kObjectFlowVisibleObjectChance())
                               ? cg_.Variable(JsType::kObject)
                               : nullptr;
      // In the function, `arguments` is the arguments object of the
      // function.
      if (object == nullptr || object->name == "arguments" ||
          Contains(visible, object->name)) {
        fresh++;
        continue;
      }
      visible.push_back(object->name);
    }
    for (int i = 0; i < fresh; i++) {
      std::string_view name = ctx_.builder.FreshName("o");
      Push(out_, mk::Const(t_, name, Allocation()));
      ctx_.Declare(name, JsType::kObject, /*is_constant=*/true);
      outers_.push_back(name);
    }
    if (!visible.empty()) {
      outers_.insert(outers_.end(), visible.begin(), visible.end());
      // A store to a visible variable can throw.
      guard_ = true;
    }
  }

  void DeclareAccessors() {
    const int count = r_.SmallCount(kObjectFlowMaxAccessors.AsInt());
    for (int i = 0; i < count; i++) {
      const bool is_store = r_.Coin();
      std::string_view name = ctx_.builder.FreshName(is_store ? "put" : "get");
      std::string_view object = ctx_.builder.FreshName("o");
      Expression* field = mk::Member(t_, Id(object), r_.Pick(names_));
      std::vector<JsType>& signature = ctx_.builder.RecordInfo(name).parameters;
      if (is_store) {
        std::string_view value = ctx_.builder.FreshName("v");
        Push(out_, mk::FunctionDecl(t_, name, {object, value},
                                    {Stmt(mk::Assign(t_, field, Id(value)))}));
        signature = {JsType::kObject, JsType::kUnknown};
      } else {
        Push(out_,
             mk::FunctionDecl(t_, name, {object}, {mk::Return(t_, field)}));
        signature = {JsType::kObject};
      }
      ctx_.Declare(name, JsType::kFunction);
      PrepareCallee(name);
      accessors_.push_back({name, is_store});
    }
  }

  // --- the function ----------------------------------------------------------

  void DeclareFunction(int local_makers) {
    std::vector<std::string_view> names;
    std::vector<JsType> signature;
    const int count =
        static_cast<int>(r_.Range(1, kObjectFlowMaxParams.AsInt()));
    for (int i = 0; i < count; i++) {
      Parameter param = {ctx_.builder.FreshName("a"),
                         r_.Chance(kObjectFlowObjectParamChance()),
                         r_.Chance(kObjectFlowDoubleChance())};
      (param.is_object ? objects_ : values_).push_back(param.name);
      names.push_back(param.name);
      signature.push_back(param.is_object ? JsType::kObject : JsType::kNumber);
      params_.push_back(param);
    }
    parameters_ = objects_;
    if (identity_) {
      selector_ = ctx_.builder.FreshName("k");
      values_.push_back(selector_);
      names.push_back(selector_);
      signature.push_back(JsType::kNumber);
    }
    in_function_ = true;
    Statements body;
    for (int i = 0; i < local_makers; i++) {
      body.push_back(DeclareMaker(MakerKind::kLiteral, /*local=*/true));
    }
    const int variables =
        (identity_ ? 2 : 1) + r_.SmallCount(kObjectFlowMaxObjects.AsInt() - 1);
    for (int i = 0; i < variables; i++) {
      std::string_view name = ctx_.builder.FreshName("o");
      body.push_back(mk::Let(t_, name, Source(true)));
      objects_.push_back(name);
    }
    const int min_steps = kObjectFlowMinSteps.AsInt();
    AddSteps(&body, r_.Range(min_steps,
                             std::max(min_steps, kObjectFlowMaxSteps.AsInt())));
    body.push_back(mk::Return(t_, Result()));
    in_function_ = false;
    objects_.clear();
    values_.clear();
    Push(out_, mk::FunctionDecl(t_, function_, names, std::move(body)));
    ctx_.Declare(function_, JsType::kFunction);
    ctx_.builder.RecordInfo(function_).parameters = std::move(signature);
  }

  // One statement of the function. A block has no nested blocks.
  Statement* Step(bool in_block) {
    const std::vector<double> weights = {
        kObjectFlowStoreWeight(),
        kObjectFlowLoadWeight(),
        kObjectFlowUpdateWeight(),
        kObjectFlowRebindWeight(),
        accessors_.empty() ? 0 : kObjectFlowAccessorWeight(),
        kObjectFlowEscapeWeight(),
        in_block ? 0 : kObjectFlowBranchWeight(),
        in_block ? 0 : kObjectFlowLoopWeight()};
    switch (r_.Weighted(weights)) {
      case 0:
        return Stmt(mk::Assign(t_, Field(), Value(true)));
      case 1:
        return Load(Field());
      case 2:
        return Update();
      case 3:
        return Rebind();
      case 4:
        if (!accessors_.empty()) {
          return AccessorCall();
        }
        return Load(Field());
      case 5:
        // An object of the function becomes reachable from another object.
        return Stmt(mk::Assign(t_, Field(), Id(r_.Pick(objects_))));
      case 6:
        // Random::Weighted can select a step of weight 0 if all weights
        // are 0. A block then gets a load instead of a nested block.
        if (!in_block) {
          return Branch();
        }
        return Load(Field());
      default:
        if (!in_block) {
          return Loop();
        }
        return Load(Field());
    }
  }

  // `o = source;`. The variable can get an object of another shape. The
  // next field accesses on the variable then see more than one shape.
  Statement* Rebind() {
    std::string_view variable = r_.Pick(objects_);
    return Stmt(mk::Assign(t_, Id(variable), Another(variable)));
  }

  // An object for a variable that holds an object.
  Expression* Another(std::string_view variable) {
    Expression* source = Source(true);
    if (auto* same = source->As<Identifier>();
        same != nullptr && same->name == variable) {
      // The variable holds this object already.
      source = Allocation();
    }
    return source;
  }

  // `let v = value;`. The next steps can use v as a value.
  Statement* Load(Expression* value) {
    std::string_view name = ctx_.builder.FreshName("v");
    Statement* load = mk::Let(t_, name, value);
    values_.push_back(name);
    return load;
  }

  // `o.x += n`, `o.x++` or `o.x = o.y * n`.
  Statement* Update() {
    switch (r_.Index(3)) {
      case 0:
        return Stmt(mk::Assign(t_, Field(), NumberValue(),
                               CodeGen::RandomCompoundAssignOp(r_)));
      case 1:
        return Stmt(mk::Update(
            t_, r_.Coin() ? UpdateOp::kIncrement : UpdateOp::kDecrement,
            r_.Coin(), Field()));
      default:
        return Stmt(mk::Assign(t_, Field(),
                               mk::Binary(t_, CodeGen::RandomArithmeticOp(r_),
                                          Field(), NumberValue())));
    }
  }

  // A call of an accessor function. The accessor sees the shapes of all
  // objects that the calls give to it.
  Statement* AccessorCall() {
    const Accessor& accessor = r_.Pick(accessors_);
    if (accessor.is_store) {
      return Stmt(
          mk::Call(t_, Id(accessor.name), {Source(false), Value(true)}));
    }
    return Load(mk::Call(t_, Id(accessor.name), {Source(false)}));
  }

  // The steps of an if statement or a loop. A variable that a step
  // declares in the block is not in scope after the block.
  Statement* Block() {
    return Nested([&](Statements* steps) { AddSteps(steps, BlockSteps()); });
  }

  // `if (v < n) {...} else {...}`. An object variable can hold objects of
  // different shapes after the statement.
  Statement* Branch() {
    Expression* test = Condition();
    Statement* consequent = Block();
    return mk::If(t_, test, consequent, r_.Coin() ? Block() : nullptr);
  }

  Statement* Loop() {
    std::string_view counter = ctx_.builder.FreshName("i");
    const int count =
        static_cast<int>(r_.Range(1, kObjectFlowMaxLoopCount.AsInt()));
    values_.push_back(counter);
    Statement* body = Block();
    values_.pop_back();
    return mk::CountedLoop(t_, counter, mk::Num(t_, count), body);
  }

  // The result of the function: an object, the sum of two fields or a
  // number.
  Expression* Result() {
    if (identity_ && r_.Coin()) {
      return mk::Array(
          t_, {ObjectTest().condition, Field(), OptionalLoad(Subject())});
    }
    switch (r_.Index(3)) {
      case 0:
        return Id(r_.Pick(objects_));
      case 1:
        return mk::Binary(t_, BinaryOp::kAdd, Field(), Field());
      default:
        return NumberValue();
    }
  }

  // --- identity --------------------------------------------------------------

  Expression* Num(int64_t value) {
    return mk::Num(t_, static_cast<double>(value));
  }
  Expression* Binary(BinaryOp op, Expression* left, Expression* right) {
    return mk::Binary(t_, op, left, right);
  }
  Statement* Assign(Expression* target, Expression* value) {
    return Stmt(mk::Assign(t_, target, value));
  }

  // `let o = value;`. A variable that can hold null is not in objects_.
  Statement* Bind(std::string_view name, Expression* value, bool is_object) {
    (is_object ? objects_ : maybes_).push_back(name);
    return mk::Let(t_, name, value);
  }

  // Runs `make` for a nested block. The variables of the block are not in
  // scope after it.
  template <typename Make>
  BlockStatement* Nested(Make make) {
    const size_t sizes[] = {values_.size(), objects_.size(), maybes_.size(),
                            places_.size()};
    Statements steps;
    depth_++;
    make(&steps);
    depth_--;
    values_.resize(sizes[0]);
    objects_.resize(sizes[1]);
    maybes_.resize(sizes[2]);
    places_.resize(sizes[3]);
    return mk::Block(t_, std::move(steps));
  }

  // `function h(k, p, q) {...}` with a few steps on the objects p and q. The
  // first calls run some of the paths only.
  void DeclareHelper() {
    const std::string_view name = ctx_.builder.FreshName("h");
    selector_ = ctx_.builder.FreshName("k");
    parameters_ = {ctx_.builder.FreshName("p"), ctx_.builder.FreshName("q")};
    BlockStatement* body = Nested([&](Statements* steps) {
      values_.push_back(selector_);
      objects_ = parameters_;
      AddSteps(steps, r_.Range(1, kObjectFlowMaxHelperSteps.AsInt()));
      steps->push_back(mk::Return(t_, Result()));
    });
    helpers_.push_back(name);
    Push(out_,
         mk::FunctionDecl(t_, name, {selector_, parameters_[0], parameters_[1]},
                          std::move(body->body)));
    ctx_.Declare(name, JsType::kFunction);
    ctx_.builder.RecordInfo(name).parameters = {
        JsType::kNumber, JsType::kObject, JsType::kObject};
    PrepareCallee(name);
    const bool same = r_.Coin();
    int64_t calls = r_.Range(0, kObjectFlowMaxHelperCalls.AsInt());
    for (; calls > 0; calls--) {
      Expression* first = mk::Assign(t_, Id(shared_), Allocation());
      Expression* second = same ? Id(shared_) : Allocation();
      Push(out_,
           Guarded(ctx_, Stmt(mk::Call(t_, Id(name),
                                       {SelectorValue(), first, second}))));
    }
  }

  // A value of the parameter that selects paths. Before the optimization
  // request, it has only some of its values.
  Expression* SelectorValue(std::string_view counter = {}) {
    const int most = optimized_ ? kObjectFlowMaxSelector.AsInt()
                                : kObjectFlowMaxWarmSelector.AsInt();
    return counter.empty() || r_.Coin()
               ? Num(r_.Range(0, most))
               : Binary(BinaryOp::kMod, Id(counter), Num(most + 1));
  }

  // A condition that does not use the identity of an object.
  Expression* Condition() {
    if (!selector_.empty() && r_.Coin()) {
      const BinaryOp op = r_.Pick(
          {BinaryOp::kStrictEq, BinaryOp::kGreaterThanEq, BinaryOp::kBitAnd});
      return Binary(op, Id(selector_),
                    Num(r_.Range(1, kObjectFlowMaxSelector.AsInt())));
    }
    Expression* left = values_.empty() ? Field() : Id(r_.Pick(values_));
    return Binary(CodeGen::RandomComparisonOp(r_), left, NumberValue());
  }

  // Any object variable, also one that can hold null.
  std::string_view Subject() {
    std::vector<std::string_view> names = objects_;
    names.insert(names.end(), maybes_.begin(), maybes_.end());
    return r_.Pick(names);
  }

  // A value for one side of a test. Each kind of source that this position has
  // is equally likely.
  Expression* Operand() {
    while (true) {
      switch (r_.Index(9)) {
        case 0:
          return Id(r_.Pick(objects_));
        case 1:
          return Id(shared_);
        case 2:
          return cg_.Nullish();
        case 3:
          return Literal(FieldNames());
        case 4:
          return CallResult();
        case 5:
          return OptionalLoad(Subject());
        case 6:
          if (!maybes_.empty()) {
            return Id(r_.Pick(maybes_));
          }
          break;
        case 7:
          if (!parameters_.empty()) {
            return Id(r_.Pick(parameters_));
          }
          break;
        default:
          if (!places_.empty()) {
            return t_->Clone(r_.Pick(places_).load);
          }
          break;
      }
    }
  }

  // A call of a maker, of a helper or of the function outside_.
  Expression* CallResult() {
    const size_t pick = r_.Index(makers_.size() + helpers_.size() + 1);
    if (pick < makers_.size()) {
      return MakerCall(makers_[pick]);
    }
    return pick == makers_.size() + helpers_.size()
               ? OutsideCall()
               : HelperCall(helpers_[pick - makers_.size()]);
  }

  // A call that returns the shared object or null.
  Expression* OutsideCall() {
    return mk::Call(t_, Id(outside_), {Id(selector_)});
  }

  // `h(k, a, b)`. The helper often gets one object 2 times.
  Expression* HelperCall(std::string_view helper) {
    const std::string_view first = r_.Pick(objects_);
    const std::string_view second = r_.Coin() ? first : r_.Pick(objects_);
    return mk::Call(
        t_, Id(helper),
        {r_.Coin() ? Id(selector_) : SelectorValue(), Id(first), Id(second)});
  }

  // `x?.a`
  Expression* OptionalLoad(std::string_view x) {
    MemberExpression* load = mk::Member(t_, Id(x), r_.Pick(names_));
    load->optional = true;
    return mk::Chain(t_, load);
  }

  // A condition and the variables that it tests. In the path where the
  // condition is `when`, `proves` tells that these variables hold objects.
  struct Test {
    Expression* condition = nullptr;
    std::string_view x = {};
    std::string_view y = {};
    bool proves = false;
    bool when = true;
  };

  // The names and the facts for a test that is true if x and y are equal.
  Test Equal(Expression* x, Expression* y) {
    Test test;
    for (auto [name, value] : {std::pair{&test.x, x}, std::pair{&test.y, y}}) {
      auto* id = value->As<Identifier>();
      if (id != nullptr &&
          (Contains(objects_, id->name) || Contains(maybes_, id->name))) {
        *name = id->name;
      }
    }
    test.proves = Contains(objects_, test.x) || Contains(objects_, test.y);
    return test;
  }

  // For some objects the result of a test is a constant. For others it depends
  // on the path, the iteration or the arguments.
  Test ObjectTest() {
    const size_t kind = r_.Index(7);
    const BinaryOp op = r_.Pick({BinaryOp::kStrictEq, BinaryOp::kStrictNotEq,
                                 BinaryOp::kEq, BinaryOp::kNotEq});
    if (kind < 2) {
      Expression* x = Operand();
      Expression* y = Operand();
      Test test = Equal(x, y);
      if (kind == 0) {
        test.when = op == BinaryOp::kStrictEq || op == BinaryOp::kEq;
        test.condition = Binary(op, x, y);
      } else {
        test.condition = mk::CallMethod(t_, Id("Object"), "is", {x, y});
      }
      return test;
    }
    Test test = {nullptr, Subject()};
    Expression* x = Id(test.x);
    switch (kind) {
      case 2:
        x = Binary(op, mk::Unary(t_, UnaryOp::kTypeof, x),
                   mk::Str(t_, r_.Pick({"object", "undefined", "function"})));
        break;
      case 3:
        // An object of a literal maker is not an instance of the maker.
        test.proves = true;
        x = Binary(BinaryOp::kInstanceof, x,
                   Id(makers_.empty() || r_.Coin() ? "Object"
                                                   : r_.Pick(makers_).name));
        break;
      case 4:
        if (!Contains(objects_, test.x)) {
          x = Source(false);
        }
        x = Binary(BinaryOp::kIn, mk::Str(t_, r_.Pick(names_)), x);
        break;
      case 5:
        test.proves = true;
        test.when = r_.Coin();
        x = test.when ? x : mk::Unary(t_, UnaryOp::kNot, x);
        break;
      default:
        x = mk::Logical(t_, LogicalOp::kNullish, x, Operand());
        x = Binary(op, x, Operand());
        break;
    }
    test.condition = x;
    return test;
  }

  Expression* AnyTest() {
    return r_.Coin() ? ObjectTest().condition : Condition();
  }

  // The steps for one outcome of a test.
  Statement* Path(const Test& test, bool outcome, bool exits) {
    return Nested([&](Statements* steps) {
      for (std::string_view name : {test.x, test.y}) {
        if (test.proves && outcome == test.when && !name.empty() &&
            !Contains(objects_, name)) {
          objects_.push_back(name);
        }
      }
      AddSteps(steps, BlockSteps());
      if (exits) {
        Statement* const all[] = {mk::Return(t_, Result()),
                                  mk::Throw(t_, Id(r_.Pick(objects_))),
                                  mk::Break(t_), mk::Continue(t_)};
        steps->push_back(all[r_.Index(in_loop_ ? 4 : 2)]);
      }
    });
  }

  int64_t BlockSteps() {
    return 1 + r_.SmallCount(kObjectFlowMaxBlockSteps.AsInt() - 1);
  }

  void AddSteps(Statements* steps, int64_t count) {
    for (int64_t i = 0; i < count; i++) {
      if (identity_ && r_.Chance(kObjectFlowIdentityStepChance())) {
        AddIdentityStep(steps);
      } else {
        steps->push_back(Step(/*in_block=*/depth_ > 0));
      }
    }
  }

  void AddIdentityStep(Statements* steps) {
    switch (r_.Index(8)) {
      case 0:
        return AddHold(steps);
      case 1:
        return AddReload(steps);
      case 2:
        return AddSelect(steps);
      case 3:
        // The result of a call can be any value.
        steps->push_back(
            Bind(ctx_.builder.FreshName("o"), CallResult(), false));
        return;
      case 4:
        return AddFate(steps);
      case 5:
        // Only the top level of the function has loops.
        return depth_ == 0 ? AddLoop(steps) : AddReload(steps);
      default:
        return AddTest(steps);
    }
  }

  // A test with an effect for its outcomes. At most one outcome leaves.
  void AddTest(Statements* steps) {
    const bool blocks = depth_ < kObjectFlowMaxTestDepth.AsInt();
    const size_t form = r_.Index(blocks ? 6 : 2);
    const bool exits = r_.Chance(kObjectFlowExitChance());
    const bool first = r_.Coin();
    if (form == 2) {
      // `switch (x) { case y: {...} case null: {...} default: {...} }`
      Expression* x = Operand();
      std::vector<SwitchCase*> cases;
      const int count = 1 + r_.SmallCount(kObjectFlowMaxCases.AsInt() - 1);
      for (int i = 0; i < count; i++) {
        Expression* y = Operand();
        Statement* path = Path(Equal(x, y), true, exits && first);
        cases.push_back(mk::Case(t_, y, {path, mk::Break(t_)}));
      }
      cases.push_back(
          mk::Case(t_, nullptr, {Path(Test(), false, exits && !first)}));
      steps->push_back(mk::Switch(t_, x, std::move(cases)));
      return;
    }
    Test test = ObjectTest();
    if (r_.Chance(kObjectFlowStoredTestChance())) {
      // `let v = x === y; ...; if (v) {...}`
      steps->push_back(Load(test.condition));
      test.condition = Id(values_.back());
      AddSteps(steps, r_.Coin() ? 1 : 0);
    }
    if (form == 0) {
      // `let v = x === y ? a.p : 1;`
      Expression* consequent = Field();
      steps->push_back(
          Load(mk::Cond(t_, test.condition, consequent, NumberValue())));
    } else if (form == 1) {
      // `x === y && (a.p = v);`
      Expression* field = Field();
      Expression* store = mk::Assign(t_, field, Value(true));
      steps->push_back(
          Stmt(mk::Logical(t_, first ? LogicalOp::kAnd : LogicalOp::kOr,
                           test.condition, store)));
    } else {
      Statement* consequent = Path(test, true, exits && first);
      Statement* alternate = r_.Chance(kObjectFlowElseChance())
                                 ? Path(test, false, exits && !first)
                                 : nullptr;
      steps->push_back(mk::If(t_, test.condition, consequent, alternate));
    }
  }

  // An object of the function, a new object, or null. `*is_object` becomes
  // false for null.
  Expression* Candidate(bool* is_object) {
    if (r_.Chance(kObjectFlowNullChance())) {
      *is_object = false;
      return cg_.Nullish();
    }
    return r_.Coin() ? Id(r_.Pick(objects_)) : Source(true);
  }

  // Stores objects in a field, a captured variable, a new array or a new
  // object. A reload step can give them a new name.
  void AddHold(Statements* steps) {
    const std::string_view name = ctx_.builder.FreshName("h");
    const size_t kind = r_.Index(4);
    if (kind == 0) {
      // Other steps also store to this field.
      Expression* field = Field();
      steps->push_back(Assign(t_->Clone(field), Id(r_.Pick(objects_))));
      places_.push_back({field, field, false});
      return;
    }
    if (kind == 1) {
      const std::string_view reader = ctx_.builder.FreshName("get");
      steps->push_back(mk::Let(t_, name, Id(r_.Pick(objects_))));
      steps->push_back(mk::Const(t_, reader, mk::ArrowExpr(t_, {}, Id(name))));
      places_.push_back({mk::Call(t_, Id(reader), {}), Id(name), true});
      return;
    }
    // Only one of the lists goes into the program.
    std::vector<Expression*> elements;
    std::vector<Node*> properties;
    const int count = 1 + r_.SmallCount(kObjectFlowMaxFields.AsInt() - 1);
    for (int i = 0; i < count; i++) {
      bool is_object = true;
      elements.push_back(Candidate(&is_object));
      const std::string_view key = ctx_.builder.FreshName("p");
      properties.push_back(mk::Prop(t_, key, elements.back()));
      Expression* place = kind == 2 ? mk::Index(t_, Id(name), Num(i))
                                    : mk::Member(t_, Id(name), key);
      places_.push_back({place, place, is_object});
    }
    Expression* holder =
        kind == 2 ? static_cast<Expression*>(mk::Array(t_, std::move(elements)))
                  : mk::Object(t_, std::move(properties));
    steps->push_back(mk::Const(t_, name, holder));
  }

  // `let o = h.p;`: a new name for an object in a place. The place can then
  // get a number, null or another object, also without a load before it.
  void AddReload(Statements* steps) {
    if (places_.empty()) {
      AddHold(steps);
    }
    // The store and the load can have another step between them.
    AddSteps(steps, r_.Coin() ? 1 : 0);
    Place& place = r_.Pick(places_);
    const size_t order = r_.Index(4);
    if (order != 0) {
      steps->push_back(Bind(ctx_.builder.FreshName("o"), t_->Clone(place.load),
                            place.is_object));
    }
    if (order < 2) {
      const size_t kind = r_.Index(3);
      Expression* value = kind == 0   ? Source(true)
                          : kind == 1 ? NumberValue()
                                      : cg_.Nullish();
      place.is_object = place.is_object && kind == 0;
      steps->push_back(Assign(t_->Clone(place.target), value));
    }
  }

  // A variable that gets one of several objects, or null.
  void AddSelect(Statements* steps) {
    const std::string_view name = ctx_.builder.FreshName("o");
    bool is_object = true;
    auto assign = [&]() { return Assign(Id(name), Candidate(&is_object)); };
    Expression* test = AnyTest();
    Expression* value = Candidate(&is_object);
    Statement* change = nullptr;
    switch (r_.Index(4)) {
      case 0:
        value = mk::Cond(t_, test, value, Candidate(&is_object));
        break;
      case 1: {
        const LogicalOp op = CodeGen::RandomLogicalOp(r_);
        const std::string_view x = Subject();
        is_object =
            is_object && (op != LogicalOp::kAnd || Contains(objects_, x));
        value = mk::Logical(t_, op, Id(x), value);
        break;
      }
      case 2: {
        Statement* consequent = assign();
        change = mk::If(t_, test, consequent, r_.Coin() ? assign() : nullptr);
        break;
      }
      default: {
        std::vector<SwitchCase*> cases;
        const int64_t most = kObjectFlowMaxSelector.AsInt();
        for (int64_t i = r_.Range(0, most); i <= most; i++) {
          cases.push_back(mk::Case(t_, Num(i), {assign(), mk::Break(t_)}));
        }
        change = mk::Switch(t_, Id(selector_), std::move(cases));
        break;
      }
    }
    steps->push_back(Bind(name, value, is_object));
    if (change != nullptr) {
      steps->push_back(change);
    }
  }

  // An object escapes, or the function deoptimizes and must create its
  // objects again. Often this is on one path only. The next steps then use the
  // identity of the objects.
  void AddFate(Statements* steps) {
    Expression* object = Id(r_.Pick(objects_));
    Expression* const fates[] = {
        mk::Assign(t_, Id(shared_), object),
        mk::Assign(t_, Id(shared_), mk::ArrowExpr(t_, {}, object)),
        mk::CallMethod(t_, Id("Object"), r_.Pick({"keys", "freeze"}), {object}),
        mk::Native(t_, "DeoptimizeFunction", {Id(function_)})};
    Statement* fate = Stmt(fates[r_.Index(std::size(fates))]);
    steps->push_back(r_.Coin() ? mk::If(t_, AnyTest(), mk::Block(t_, {fate}))
                               : fate);
  }

  // A loop that gives a variable another object, or null, at the end of each
  // iteration.
  void AddLoop(Statements* steps) {
    const std::string_view name = ctx_.builder.FreshName("o");
    const std::string_view counter = ctx_.builder.FreshName("i");
    const bool gets_null = r_.Chance(kObjectFlowNullChance());
    bool is_object = !gets_null;
    Expression* start = Candidate(&is_object);
    steps->push_back(Bind(name, start, is_object));
    in_loop_ = true;
    Statement* body = Nested([&](Statements* inner) {
      values_.push_back(counter);
      AddSteps(inner, BlockSteps());
      Expression* next = Another(name);
      if (gets_null) {
        Expression* test = AnyTest();
        next = mk::Cond(t_, test, next, cg_.Nullish());
      }
      inner->push_back(Assign(Id(name), next));
    });
    in_loop_ = false;
    const int64_t count = r_.Range(1, kObjectFlowMaxLoopCount.AsInt());
    steps->push_back(mk::CountedLoop(t_, counter, Num(count), body));
  }

  // --- the calls -------------------------------------------------------------

  // Arguments for the function. A number argument has the representation
  // of its parameter. With `counter`, some number arguments follow this
  // loop counter.
  std::vector<Expression*> Arguments(std::string_view counter = {}) {
    std::vector<Expression*> args;
    for (const Parameter& param : params_) {
      if (param.is_object) {
        args.push_back(Source(true));
      } else if (counter.empty() || r_.Coin()) {
        args.push_back(Number(param.is_double));
      } else if (param.is_double) {
        args.push_back(
            mk::Binary(t_, BinaryOp::kAdd, Id(counter), DoubleLiteral(cg_)));
      } else {
        args.push_back(Id(counter));
      }
    }
    return args;
  }

  // Arguments that the optimized function did not see: objects of new
  // shapes, and numbers of the other representation or other values.
  std::vector<Expression*> OtherArguments() {
    std::vector<Expression*> args;
    for (const Parameter& param : params_) {
      if (param.is_object) {
        args.push_back(Literal(FieldNames()));
        continue;
      }
      switch (r_.Index(4)) {
        case 0:
          args.push_back(Number(!param.is_double));
          break;
        case 1:
          args.push_back(cg_.String());
          break;
        case 2:
          args.push_back(cg_.Nullish());
          break;
        default:
          args.push_back(Source(true));
          break;
      }
    }
    return args;
  }

  // A call of the function. In an identity program, each call selects paths.
  Expression* FunctionCall(std::vector<Expression*> args,
                           std::string_view counter = {}) {
    if (identity_) {
      args.push_back(SelectorValue(counter));
    }
    return mk::Call(t_, Id(function_), std::move(args));
  }

  // The same as a statement. If the call can throw, it is in a try
  // statement. In a loop, the handler ends the loop: a call that throws
  // once usually throws in each iteration.
  Statement* Call(std::vector<Expression*> args,
                  std::string_view counter = {}) {
    Statement* call = Stmt(FunctionCall(std::move(args), counter));
    if (!guard_) {
      return call;
    }
    Statements handler;
    if (!counter.empty()) {
      handler.push_back(mk::Break(t_));
    }
    return mk::Try(t_, {call}, ctx_.builder.FreshName("e"), std::move(handler));
  }

  void CallFunction() {
    PushNative("PrepareFunctionForOptimization", function_);
    ArgumentLists lists(
        cg_, [&]() { return Arguments(); },
        kObjectFlowMaxArgumentLists.AsInt());
    // A long loop in a loop of the program costs too much time.
    if (!ctx_.syntax.in_loop && r_.Chance(kObjectFlowLoopWarmupChance())) {
      std::string_view counter = ctx_.builder.FreshName("i");
      Statement* call = Call(Arguments(counter), counter);
      Push(out_, mk::CountedLoop(t_, counter,
                                 mk::Num(t_, kObjectFlowLoopCount.AsInt()),
                                 mk::Block(t_, {call})));
    } else {
      const int warmup =
          1 + r_.SmallCount(kObjectFlowMaxWarmupCalls.AsInt() - 1);
      for (int i = 0; i < warmup; i++) {
        Push(out_,
             Call(lists.Next(i == 0 ? 1.0 : kObjectFlowWarmupReuseChance())));
      }
    }
    PushNative(r_.Chance(kObjectFlowTurbofanChance())
                   ? "OptimizeFunctionOnNextCall"
                   : "OptimizeMaglevOnNextCall",
               function_);
    optimized_ = true;
    cg_.DeclareMaybeGuarded(
        out_, FunctionCall(lists.Next(kObjectFlowOptimizedReuseChance())),
        JsType::kUnknown, "r", guard_ ? 1.0 : 0.0);
    if (r_.Chance(kObjectFlowExtraCallChance())) {
      Push(out_, Call(lists.Next(kObjectFlowOptimizedReuseChance())));
    }
    if (r_.Chance(kObjectFlowOtherTypesChance())) {
      Push(out_, Call(OtherArguments()));
    }
  }

  GenContext& ctx_;
  CodeGen& cg_;
  Random& r_;
  Tree* t_;
  Statements* out_;
  // The field names that the objects share.
  std::vector<std::string_view> names_;
  std::vector<Maker> makers_;
  std::vector<Accessor> accessors_;
  // Variables with an object that exists before the calls of the function.
  std::vector<std::string_view> outers_;
  std::vector<Parameter> params_;
  std::string_view function_;
  // True while the builder makes the body of the function.
  bool in_function_ = false;
  // True if a call of the function can throw. The calls are then in a try
  // statement.
  bool guard_ = false;
  // The object variables and the value variables in scope at the current
  // position.
  std::vector<std::string_view> objects_;
  std::vector<std::string_view> values_;

  // The rest is for identity programs.
  bool identity_ = false;
  // Functions with a selector and 2 objects as parameters.
  std::vector<std::string_view> helpers_;
  // Object variables in scope that can also hold null or another value.
  std::vector<std::string_view> maybes_;
  std::vector<Place> places_;
  // The object parameters of the current function.
  std::vector<std::string_view> parameters_;
  std::string_view shared_;    // a variable outside of the function
  std::string_view outside_;   // a function that returns it, never inlined
  std::string_view selector_;  // the parameter that selects paths
  int depth_ = 0;              // blocks around the current position
  bool in_loop_ = false;
  bool optimized_ = false;  // after the optimization request
};

GEN(ObjectFlow) {
  ObjectFlow(ctx, cg, out).Build();
  return true;
}

// --- NumberChain ---------------------------------------------------------

REDLINE_TUNABLE(kNumberChainMinSteps, "generators.NumberChain.min_steps", 3, 1,
                32, "fewest dependent computations");
REDLINE_TUNABLE(kNumberChainMaxSteps, "generators.NumberChain.max_steps", 7, 1,
                32, "most dependent computations");
REDLINE_TUNABLE(kNumberChainMaxVariables,
                "generators.NumberChain.max_variables", 3, 0, 8,
                "most visible variables taken as inputs");
REDLINE_TUNABLE(kNumberChainUnknownInputChance,
                "generators.NumberChain.unknown_input_chance", 0.2, 0, 1,
                "probability that an input variable can have any type, not "
                "only the number type");
REDLINE_TUNABLE(kNumberChainSpecialChance,
                "generators.NumberChain.special_chance", 0.15, 0, 1,
                "probability that a literal operand is -0, NaN or an infinity");
REDLINE_TUNABLE(kNumberChainLiteralOperandChance,
                "generators.NumberChain.literal_operand_chance", 0.25, 0, 1,
                "probability that an operand is a new literal instead of an "
                "earlier value of the chain");
REDLINE_TUNABLE(kNumberChainLogicalChance,
                "generators.NumberChain.logical_chance", 0.05, 0, 1,
                "probability that a binary step uses &&, || or ??");
REDLINE_TUNABLE(kNumberChainUpdateChance,
                "generators.NumberChain.update_chance", 0.15, 0, 1,
                "probability that a unary step is ++ or -- on an earlier step");
REDLINE_TUNABLE(kNumberChainFunctionChance,
                "generators.NumberChain.function_chance", 0.3, 0, 1,
                "probability that the chain is the body of a function whose "
                "parameters are inputs, warmed up and optimized");
REDLINE_TUNABLE(kNumberChainWarmupCalls, "generators.NumberChain.warmup_calls",
                2, 1, 16, "calls of the chain function before optimization");

// The Math functions with their arity. Math.random is left out because its
// results change between runs.
struct MathFunction {
  const char* name;
  int min_args;
  int max_args;
};
constexpr MathFunction kMathFunctions[] = {
    {"abs", 1, 1},   {"acos", 1, 1},   {"acosh", 1, 1},
    {"asin", 1, 1},  {"asinh", 1, 1},  {"atan", 1, 1},
    {"atanh", 1, 1}, {"atan2", 2, 2},  {"cbrt", 1, 1},
    {"ceil", 1, 1},  {"clz32", 1, 1},  {"cos", 1, 1},
    {"cosh", 1, 1},  {"exp", 1, 1},    {"expm1", 1, 1},
    {"floor", 1, 1}, {"fround", 1, 1}, {"f16round", 1, 1},
    {"hypot", 0, 4}, {"imul", 2, 2},   {"log", 1, 1},
    {"log1p", 1, 1}, {"log10", 1, 1},  {"log2", 1, 1},
    {"max", 0, 4},   {"min", 0, 4},    {"pow", 2, 2},
    {"round", 1, 1}, {"sign", 1, 1},   {"sin", 1, 1},
    {"sinh", 1, 1},  {"sqrt", 1, 1},   {"tan", 1, 1},
    {"tanh", 1, 1},  {"trunc", 1, 1},  {"sumPrecise", 1, 1}};

// A number literal: an interesting integer or double of the environment, a
// small random one, or -0, NaN or an infinity.
Expression* NumberLiteral(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  if (r.Chance(kNumberChainSpecialChance())) {
    switch (r.Index(4)) {
      case 0:
        return mk::Unary(t, UnaryOp::kMinus, mk::Num(t, 0));
      case 1:
        return mk::Id(t, "NaN");
      case 2:
        return mk::Id(t, "Infinity");
      default:
        return mk::Unary(t, UnaryOp::kMinus, mk::Id(t, "Infinity"));
    }
  }
  return r.Coin() ? cg.Integer() : cg.Number();
}

// Fuzzilli's NumberComputationGenerator (CodeGenerators.swift:3349). It
// makes 3-7 dependent `let` statements. Each one applies an operator or a
// Math function to the inputs and to the earlier results.
GEN(NumberChain) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const bool in_function = r.Chance(kNumberChainFunctionChance());
  GenContext fctx = ctx.Nested(true, false, false, false);
  GenContext& chain_ctx = in_function ? fctx : ctx;
  CodeGen ccg(chain_ctx);
  // The inputs: visible variables, or parameters of the function.
  std::vector<std::string_view> inputs;
  std::vector<std::string_view> params;
  const int max_variables = kNumberChainMaxVariables.AsInt();
  const int variables =
      max_variables > 0
          ? 1 + static_cast<int>(r.Index(static_cast<size_t>(max_variables)))
          : 0;
  for (int i = 0; i < variables; i++) {
    if (in_function) {
      params.push_back(ctx.builder.FreshName("a"));
      fctx.Declare(params.back(), JsType::kNumber);
      inputs.push_back(params.back());
      continue;
    }
    Identifier* id = cg.Variable(r.Chance(kNumberChainUnknownInputChance())
                                     ? JsType::kUnknown
                                     : JsType::kNumber);
    if (id != nullptr &&
        std::find(inputs.begin(), inputs.end(), id->name) == inputs.end()) {
      inputs.push_back(id->name);
    }
  }
  Statements steps;
  // The results of the chain. Only these are mutable by ++ and --.
  std::vector<std::string_view> results;
  auto operand = [&]() -> Expression* {
    const size_t known = inputs.size() + results.size();
    if (known == 0 || r.Chance(kNumberChainLiteralOperandChance())) {
      return NumberLiteral(chain_ctx, ccg);
    }
    const size_t index = r.Index(known);
    return mk::Id(t, index < inputs.size() ? inputs[index]
                                           : results[index - inputs.size()]);
  };
  const int min_steps = kNumberChainMinSteps.AsInt();
  const int count = static_cast<int>(
      r.Range(min_steps, std::max(min_steps, kNumberChainMaxSteps.AsInt())));
  for (int i = 0; i < count; i++) {
    Expression* value = nullptr;
    switch (r.Index(3)) {
      case 0: {
        Expression* left = operand();
        Expression* right = operand();
        if (r.Chance(kNumberChainLogicalChance())) {
          value = mk::Logical(t, CodeGen::RandomLogicalOp(r), left, right);
          break;
        }
        BinaryOp op = CodeGen::RandomArithmeticOp(r);
        if (op == BinaryOp::kExp && left->Is<UnaryExpression>()) {
          // `-a ** b` is a syntax error.
          op = BinaryOp::kMul;
        }
        value = mk::Binary(t, op, left, right);
        break;
      }
      case 1: {
        if (!results.empty() && r.Chance(kNumberChainUpdateChance())) {
          value = mk::Update(
              t, r.Coin() ? UpdateOp::kIncrement : UpdateOp::kDecrement,
              r.Coin(), mk::Id(t, r.Pick(results)));
          break;
        }
        value = mk::Unary(t,
                          r.Pick({UnaryOp::kMinus, UnaryOp::kPlus,
                                  UnaryOp::kBitNot, UnaryOp::kNot}),
                          operand());
        break;
      }
      default: {
        const MathFunction& f = kMathFunctions[r.Index(
            sizeof(kMathFunctions) / sizeof(kMathFunctions[0]))];
        const int n = static_cast<int>(r.Range(f.min_args, f.max_args));
        std::vector<Expression*> args;
        for (int k = 0; k < n; k++) {
          args.push_back(operand());
        }
        if (std::string_view(f.name) == "sumPrecise") {
          // Math.sumPrecise takes an iterable of numbers.
          std::vector<Expression*> elements = {operand(), operand()};
          args = {mk::Array(t, std::move(elements))};
        }
        value = mk::CallMethod(t, mk::Id(t, "Math"), f.name, std::move(args));
        break;
      }
    }
    std::string_view name = ctx.builder.FreshName("t");
    steps.push_back(mk::Let(t, name, value));
    chain_ctx.Declare(name, JsType::kNumber);
    results.push_back(name);
  }
  if (!in_function) {
    for (Statement* s : steps) {
      Push(out, s);
    }
    return true;
  }
  // A function with the chain as body returns the last result. It is warmed
  // up, optimized and called with other inputs.
  steps.push_back(mk::Return(t, mk::Id(t, results.back())));
  std::string_view fn = ctx.builder.FreshName("f");
  Push(out, mk::FunctionDecl(t, fn, params, std::move(steps)));
  ctx.Declare(fn, JsType::kFunction);
  auto call = [&]() -> Expression* {
    std::vector<Expression*> args;
    for (size_t i = 0; i < params.size(); i++) {
      Identifier* id = cg.Variable(JsType::kNumber);
      args.push_back(id != nullptr && r.Coin() ? static_cast<Expression*>(id)
                                               : NumberLiteral(ctx, cg));
    }
    return mk::Call(t, mk::Id(t, fn), std::move(args));
  };
  Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                               {mk::Id(t, fn)})));
  for (int i = 0; i < kNumberChainWarmupCalls.AsInt(); i++) {
    Push(out, cg.Stmt(call()));
  }
  Push(out, cg.Stmt(mk::Native(t,
                               r.Coin() ? "OptimizeFunctionOnNextCall"
                                        : "OptimizeMaglevOnNextCall",
                               {mk::Id(t, fn)})));
  Push(out, cg.Declare(call(), JsType::kNumber));
  return true;
}

// --- Control flow --------------------------------------------------------

REDLINE_TUNABLE(kTryFinallyMaxStatements,
                "generators.TryFinally.max_statements", 3, 1, 16,
                "most generated statements in a try or finally block");
REDLINE_TUNABLE(kTryFinallyThrowChance, "generators.TryFinally.throw_chance",
                0.4, 0, 1,
                "probability that the try block throws when a runtime "
                "condition holds");
REDLINE_TUNABLE(kTryFinallyNestedChance, "generators.TryFinally.nested_chance",
                0.25, 0, 1,
                "probability of a second catch-less try/finally around the "
                "first one");
REDLINE_TUNABLE(kTryFinallyAfterChance, "generators.TryFinally.after_chance",
                0.5, 0, 1,
                "probability of statements after the try/finally that run "
                "only on normal completion");
REDLINE_TUNABLE(kTryFinallyHandlerChance,
                "generators.TryFinally.handler_chance", 0.3, 0, 1,
                "probability that the guarding catch block gets statements");
REDLINE_TUNABLE(kTryFinallyRuntimeConditionChance,
                "generators.TryFinally.runtime_condition_chance", 0.7, 0, 1,
                "probability that the throw condition is a runtime value "
                "rather than true");

// A condition whose value is known only at run time: a boolean variable or
// a condition expression, negated half of the time.
Expression* RuntimeCondition(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Expression* condition = cg.Variable(JsType::kBoolean);
  if (condition == nullptr) {
    condition = cg.Condition(1);
  }
  if (r.Coin()) {
    condition = mk::Unary(T(ctx), UnaryOp::kNot, condition);
  }
  return condition;
}

// `try {...} finally {...}` without a catch clause.
TryStatement* TryFinallyStatement(Tree* t, Statements block,
                                  Statements finalizer) {
  TryStatement* s = t->New<TryStatement>();
  s->block = mk::Block(t, std::move(block));
  s->finalizer = mk::Block(t, std::move(finalizer));
  return s;
}

// Fuzzilli's TryFinallyGenerator (CodeGenerators.swift:3094) and
// ConditionalThrowGenerator (:3123). An exception of the try block runs the
// finally block and then propagates, so an outer try/catch guards it. Code
// after the try/finally runs only on normal completion. The generated code
// in both blocks can also contain break, continue and return.
GEN(TryFinally) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const int max_statements = kTryFinallyMaxStatements.AsInt();
  auto make_body = [&](GenContext& block_ctx) {
    CodeGen bcg(block_ctx);
    return bcg.Body(block_ctx, 1 + r.SmallCount(max_statements - 1));
  };
  GenContext try_ctx = ctx.Inner(false, false);
  CodeGen tcg(try_ctx);
  // The throw comes before the body: its condition must not use the
  // variables that the body declares.
  Statement* thrower = nullptr;
  if (r.Chance(kTryFinallyThrowChance())) {
    Expression* condition = r.Chance(kTryFinallyRuntimeConditionChance())
                                ? RuntimeCondition(try_ctx, tcg)
                                : static_cast<Expression*>(mk::Bool(t, true));
    thrower =
        mk::If(t, condition, mk::Throw(t, tcg.Value(JsType::kUnknown, 1)));
  }
  Statements block = make_body(try_ctx);
  if (thrower != nullptr) {
    block.insert(
        block.begin() + static_cast<std::ptrdiff_t>(r.Index(block.size() + 1)),
        thrower);
  }
  GenContext fin_ctx = ctx.Inner(false, false);
  Statements finalizer = make_body(fin_ctx);
  Statement* statement =
      TryFinallyStatement(t, std::move(block), std::move(finalizer));
  if (r.Chance(kTryFinallyNestedChance())) {
    GenContext outer_fin_ctx = ctx.Inner(false, false);
    Statements outer_finalizer = make_body(outer_fin_ctx);
    statement = TryFinallyStatement(t, {statement}, std::move(outer_finalizer));
  }
  Statements guarded = {statement};
  if (r.Chance(kTryFinallyAfterChance())) {
    GenContext after_ctx = ctx.Inner(false, false);
    Statements after = make_body(after_ctx);
    guarded.insert(guarded.end(), after.begin(), after.end());
  }
  std::string_view param = ctx.builder.FreshName("e");
  Statements handler;
  if (r.Chance(kTryFinallyHandlerChance())) {
    GenContext catch_ctx = ctx.Inner(false, false);
    catch_ctx.Declare(param, JsType::kUnknown);
    CodeGen ccg(catch_ctx);
    handler = ccg.Body(catch_ctx, 1 + r.SmallCount(max_statements - 1));
  }
  Push(out, mk::Try(t, std::move(guarded), param, std::move(handler)));
  return true;
}

REDLINE_TUNABLE(kComplexForLoopMaxStatements,
                "generators.ComplexForLoop.max_statements", 4, 1, 16,
                "most generated statements in the loop body");
REDLINE_TUNABLE(kComplexForLoopMaxVariables,
                "generators.ComplexForLoop.max_variables", 3, 2, 8,
                "most loop variables in a header with several variables");
REDLINE_TUNABLE(kComplexForLoopNoVariableChance,
                "generators.ComplexForLoop.no_variable_chance", 0.4, 0, 1,
                "probability of a loop without loop variables, counted down "
                "by its test or its update");
REDLINE_TUNABLE(kComplexForLoopEmptyTestChance,
                "generators.ComplexForLoop.empty_test_chance", 0.3, 0, 1,
                "probability that the test is empty and an if/break at the "
                "start of the body ends the loop");
REDLINE_TUNABLE(kComplexForLoopEmptyUpdateChance,
                "generators.ComplexForLoop.empty_update_chance", 0.2, 0, 1,
                "probability that the update is empty and the body ends with "
                "the update");
REDLINE_TUNABLE(kComplexForLoopVarChance,
                "generators.ComplexForLoop.var_chance", 0.2, 0, 1,
                "probability that the loop variables are var instead of let");
REDLINE_TUNABLE(kComplexForLoopMaxIterations,
                "generators.ComplexForLoop.max_iterations", 10, 1, 1000,
                "most iterations of the loop");

// Fuzzilli's ComplexForLoopGenerator (CodeGenerators.swift:2872): `for`
// headers with several variables, or with an empty init, test or update.
// The loop variables are constant for the generated body, so that the loop
// always ends.
GEN(ComplexForLoop) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const int iterations = 1 + static_cast<int>(r.Index(static_cast<size_t>(
                                 kComplexForLoopMaxIterations.AsInt())));
  GenContext inner = ctx.Inner(true, false);
  Node* init = nullptr;
  Expression* test = nullptr;
  Expression* update = nullptr;
  Statements prologue;  // statements at the start of the body
  Statements epilogue;  // statements at the end of the body
  if (r.Chance(kComplexForLoopNoVariableChance())) {
    // A counter before the loop, and `n--` as the test or the update.
    std::string_view counter = ctx.builder.FreshName("n");
    Push(out, mk::Let(t, counter, mk::Num(t, iterations)));
    Expression* dec =
        mk::Update(t, UpdateOp::kDecrement, false, mk::Id(t, counter));
    if (r.Coin()) {
      test = dec;
    } else {
      test = mk::Binary(t, BinaryOp::kGreaterThan, mk::Id(t, counter),
                        mk::Num(t, 0));
      update = dec;
    }
    inner.Declare(counter, JsType::kNumber, /*is_constant=*/true);
  } else {
    // Several variables: `i` counts up to the bound `j`, and the update
    // changes all of them.
    const int max_vars = std::max(2, kComplexForLoopMaxVariables.AsInt());
    const int nvars = static_cast<int>(r.Range(2, max_vars));
    VariableDeclaration* decl =
        mk::Declare(t,
                    r.Chance(kComplexForLoopVarChance()) ? VariableKind::kVar
                                                         : VariableKind::kLet,
                    ctx.builder.FreshName("i"), mk::Num(t, 0));
    std::vector<std::string_view> vars = {
        decl->declarations[0]->target->Cast<Identifier>()->name};
    for (int i = 1; i < nvars; i++) {
      VariableDeclarator* d = t->New<VariableDeclarator>();
      std::string_view name = ctx.builder.FreshName(i == 1 ? "j" : "k");
      d->target = mk::Id(t, name);
      // The second variable is the bound, the others are values that the
      // update changes too.
      d->init = i == 1 ? static_cast<Expression*>(mk::Num(t, iterations))
                       : cg.Value(JsType::kNumber, 1);
      decl->declarations.push_back(d);
      vars.push_back(name);
    }
    init = decl;
    test = mk::Binary(t, BinaryOp::kLessThan, mk::Id(t, vars[0]),
                      mk::Id(t, vars[1]));
    std::vector<Expression*> updates = {
        mk::Update(t, UpdateOp::kIncrement, false, mk::Id(t, vars[0]))};
    if (r.Coin()) {
      updates.push_back(
          mk::Update(t, UpdateOp::kDecrement, false, mk::Id(t, vars[1])));
    }
    for (size_t i = 2; i < vars.size(); i++) {
      updates.push_back(mk::Assign(t, mk::Id(t, vars[i]),
                                   cg.Value(JsType::kNumber, 1),
                                   CodeGen::RandomCompoundAssignOp(r)));
    }
    update = updates.size() == 1 ? updates[0] : mk::Seq(t, updates);
    for (std::string_view v : vars) {
      inner.Declare(v, JsType::kNumber, /*is_constant=*/true);
    }
  }
  if (r.Chance(kComplexForLoopEmptyTestChance()) && test != nullptr) {
    // An empty test: an if/break at the start of the body ends the loop.
    prologue.push_back(
        mk::If(t, mk::Unary(t, UnaryOp::kNot, test), mk::Break(t)));
    test = nullptr;
  }
  if (r.Chance(kComplexForLoopEmptyUpdateChance()) && update != nullptr) {
    // The update moves to the end of the body. A continue in the body skips
    // it, so the loop also counts its iterations in its test.
    epilogue.push_back(cg.Stmt(update));
    update = nullptr;
    std::string_view guard = ctx.builder.FreshName("g");
    Push(out, mk::Let(t, guard, mk::Num(t, 0)));
    prologue.insert(prologue.begin(),
                    mk::If(t,
                           mk::Binary(t, BinaryOp::kGreaterThan,
                                      mk::Update(t, UpdateOp::kIncrement, false,
                                                 mk::Id(t, guard)),
                                      mk::Num(t, iterations)),
                           mk::Break(t)));
  }
  CodeGen icg(inner);
  Statements body = icg.Body(
      inner, 1 + r.SmallCount(kComplexForLoopMaxStatements.AsInt() - 1));
  body.insert(body.begin(), prologue.begin(), prologue.end());
  body.insert(body.end(), epilogue.begin(), epilogue.end());
  Push(out, mk::For(t, init, test, update, mk::Block(t, std::move(body))));
  return true;
}

REDLINE_TUNABLE(kLabeledLoopsMaxStatements,
                "generators.LabeledLoops.max_statements", 3, 1, 16,
                "most generated statements in each loop body");
REDLINE_TUNABLE(kLabeledLoopsMaxJumps, "generators.LabeledLoops.max_jumps", 3,
                1, 8, "most labeled break and continue statements");
REDLINE_TUNABLE(kLabeledLoopsMaxIterations,
                "generators.LabeledLoops.max_iterations", 8, 1, 1000,
                "most iterations of each loop");
REDLINE_TUNABLE(kLabeledLoopsBlockChance,
                "generators.LabeledLoops.block_chance", 0.3, 0, 1,
                "probability of a labeled block left by break from nested "
                "if, switch and loop statements, instead of labeled loops");
REDLINE_TUNABLE(kLabeledLoopsDepth3Chance,
                "generators.LabeledLoops.depth3_chance", 0.25, 0, 1,
                "probability of a third nested labeled loop");
REDLINE_TUNABLE(kLabeledLoopsTryChance, "generators.LabeledLoops.try_chance",
                0.3, 0, 1,
                "probability that a try/catch encloses the labeled statement, "
                "so that the jumps also leave a try block");

// A loop of `iterations` iterations with an empty body. It is a counted for
// loop, a while loop with a counter declared in `out`, or a for-of loop over
// an array of values. `inner` gets the counter as a constant.
Statement* BoundedLoop(GenContext& ctx, CodeGen& cg, Statements* out,
                       GenContext& inner, int iterations) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  switch (r.Index(3)) {
    case 0: {
      std::string_view counter = ctx.builder.FreshName("i");
      inner.Declare(counter, JsType::kNumber, /*is_constant=*/true);
      return mk::CountedLoop(t, counter, mk::Num(t, iterations),
                             mk::Block(t, {}));
    }
    case 1: {
      std::string_view counter = ctx.builder.FreshName("n");
      Push(out, mk::Let(t, counter, mk::Num(t, 0)));
      inner.Declare(counter, JsType::kNumber, /*is_constant=*/true);
      Expression* test = mk::Binary(
          t, BinaryOp::kLessThan,
          mk::Update(t, UpdateOp::kIncrement, false, mk::Id(t, counter)),
          mk::Num(t, iterations));
      return mk::While(t, test, mk::Block(t, {}));
    }
    default: {
      std::vector<Expression*> elements;
      for (int i = 0; i < iterations; i++) {
        elements.push_back(cg.Value(JsType::kUnknown, 1));
      }
      std::string_view element = ctx.builder.FreshName("e");
      inner.Declare(element, JsType::kUnknown, /*is_constant=*/true);
      return mk::ForOf(t, VariableKind::kConst, element,
                       mk::Array(t, std::move(elements)), mk::Block(t, {}));
    }
  }
}

// The block of a loop made by BoundedLoop().
BlockStatement* LoopBlock(Statement* loop) {
  if (auto* s = loop->As<ForStatement>()) {
    return s->body->Cast<BlockStatement>();
  }
  if (auto* s = loop->As<WhileStatement>()) {
    return s->body->Cast<BlockStatement>();
  }
  return loop->Cast<ForOfStatement>()->body->Cast<BlockStatement>();
}

// `jump` directly, in an if block or in a switch case. Call this before the
// generation of the body that gets the jump: the condition must not use the
// variables that the body declares.
Statement* WrapJump(GenContext& ctx, CodeGen& cg, Statement* jump) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  switch (r.Index(3)) {
    case 0:
      return mk::If(t, RuntimeCondition(ctx, cg), mk::Block(t, {jump}));
    case 1: {
      Statements consequent = {cg.Stmt(cg.Value(JsType::kUnknown, 1)), jump};
      return mk::If(t, RuntimeCondition(ctx, cg),
                    mk::Block(t, std::move(consequent)), mk::Block(t, {}));
    }
    default: {
      std::vector<SwitchCase*> cases = {mk::Case(t, cg.Integer(), {jump}),
                                        mk::Case(t, nullptr, {})};
      return mk::Switch(t, cg.Value(JsType::kNumber, 1), std::move(cases));
    }
  }
}

// Inserts `statements` together at a random position of `body`.
void InsertAtRandom(Random& r, Statements* body, const Statements& statements) {
  body->insert(
      body->begin() + static_cast<std::ptrdiff_t>(r.Index(body->size() + 1)),
      statements.begin(), statements.end());
}

// Fuzzilli's labeled LoopBreakGenerator and ContinueGenerator
// (CodeGenerators.swift:3026, :3031) and BlockBreakGenerator (:3345).
// Nested labeled loops with `break L` and `continue L` that leave the inner
// loops, also from if and switch blocks, or a labeled block left by `break`
// from nested statements. The generated bodies can use the labels too.
GEN(LabeledLoops) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const int max_statements = kLabeledLoopsMaxStatements.AsInt();
  const int max_iterations = kLabeledLoopsMaxIterations.AsInt();
  if (r.Chance(kLabeledLoopsBlockChance())) {
    // A labeled block. Nested if, switch and loop statements leave it with
    // `break L`.
    std::string_view label = ctx.builder.FreshName("L");
    GenContext inner = ctx.Inner(false, false);
    inner.syntax.labels.push_back(label);
    CodeGen icg(inner);
    // The jumps come first, and the body after them.
    std::vector<Statements> units;
    const int jumps = 1 + r.SmallCount(kLabeledLoopsMaxJumps.AsInt() - 1);
    for (int i = 0; i < jumps; i++) {
      if (r.Coin()) {
        units.push_back({WrapJump(inner, icg, mk::Break(t, label))});
        continue;
      }
      // A break of the block from a loop inside it.
      Statements unit;
      GenContext loop_ctx = inner.Inner(true, false);
      Statement* loop = BoundedLoop(
          inner, icg, &unit, loop_ctx,
          1 + static_cast<int>(r.Index(static_cast<size_t>(max_iterations))));
      CodeGen lcg(loop_ctx);
      Statement* jump = WrapJump(loop_ctx, lcg, mk::Break(t, label));
      Statements statements = lcg.Body(loop_ctx, r.SmallCount(max_statements));
      InsertAtRandom(r, &statements, {jump});
      LoopBlock(loop)->body = std::move(statements);
      unit.push_back(loop);
      units.push_back(std::move(unit));
    }
    Statements body = icg.Body(inner, 1 + r.SmallCount(max_statements - 1));
    for (const Statements& unit : units) {
      InsertAtRandom(r, &body, unit);
    }
    Statement* labeled = mk::Labeled(t, label, mk::Block(t, std::move(body)));
    Push(out, r.Chance(kLabeledLoopsTryChance())
                  ? mk::Try(t, {labeled}, ctx.builder.FreshName("e"), {})
                  : labeled);
    return true;
  }
  // Nested labeled loops. The innermost loop has `break` and `continue`
  // statements with the labels of all loops.
  const int depth = r.Chance(kLabeledLoopsDepth3Chance()) ? 3 : 2;
  std::vector<std::string_view> labels;
  std::vector<Statement*> loops;
  std::vector<GenContext> contexts;
  contexts.reserve(static_cast<size_t>(depth));
  GenContext* parent = &ctx;
  Statements prelude;  // counters of while loops, before the outer loop
  for (int level = 0; level < depth; level++) {
    std::string_view label = ctx.builder.FreshName("L");
    contexts.push_back(parent->Inner(true, false));
    GenContext& loop_ctx = contexts.back();
    loop_ctx.syntax.labels.push_back(label);
    loop_ctx.syntax.loop_labels.push_back(label);
    Statements resets;
    Statement* loop = BoundedLoop(
        *parent, cg, level == 0 ? &prelude : &resets, loop_ctx,
        1 + static_cast<int>(r.Index(static_cast<size_t>(max_iterations))));
    if (level > 0 && !resets.empty()) {
      // The counter of an inner while loop restarts with each iteration of
      // the outer loop.
      Statements& outer_body = LoopBlock(loops.back())->body;
      outer_body.insert(outer_body.end(), resets.begin(), resets.end());
    }
    labels.push_back(label);
    loops.push_back(loop);
    parent = &loop_ctx;
  }
  // Bodies from the innermost loop outwards: each one ends with or contains
  // the next inner loop.
  for (int level = depth - 1; level >= 0; level--) {
    GenContext& loop_ctx = contexts[static_cast<size_t>(level)];
    CodeGen lcg(loop_ctx);
    // The jumps of the innermost loop go to any label. They come before the
    // body, which can declare variables.
    Statements jumps;
    if (level == depth - 1) {
      const int n = 1 + r.SmallCount(kLabeledLoopsMaxJumps.AsInt() - 1);
      for (int i = 0; i < n; i++) {
        std::string_view label = r.Pick(labels);
        jumps.push_back(
            WrapJump(loop_ctx, lcg,
                     r.Coin() ? static_cast<Statement*>(mk::Break(t, label))
                              : mk::Continue(t, label)));
      }
    }
    Statements body = lcg.Body(loop_ctx, r.SmallCount(max_statements));
    for (Statement* jump : jumps) {
      InsertAtRandom(r, &body, {jump});
    }
    if (level + 1 < depth) {
      Statement* inner_loop =
          mk::Labeled(t, labels[static_cast<size_t>(level + 1)],
                      loops[static_cast<size_t>(level + 1)]);
      body.insert(
          body.begin() + static_cast<std::ptrdiff_t>(r.Index(body.size() + 1)),
          inner_loop);
    }
    Statements& block = LoopBlock(loops[static_cast<size_t>(level)])->body;
    // Keep the counter resets that the loop setup put first.
    block.insert(block.end(), body.begin(), body.end());
  }
  Statement* labeled = mk::Labeled(t, labels[0], loops[0]);
  if (r.Chance(kLabeledLoopsTryChance())) {
    prelude.push_back(labeled);
    Push(out, mk::Try(t, std::move(prelude), ctx.builder.FreshName("e"), {}));
    return true;
  }
  for (Statement* s : prelude) {
    Push(out, s);
  }
  Push(out, labeled);
  return true;
}

// --- LoopCarriedValues -----------------------------------------------------

REDLINE_TUNABLE(kLoopCarriedMaxParams,
                "generators.LoopCarriedValues.max_params", 3, 1, 8,
                "most parameters of the function. The conditions of the paths "
                "read them");
REDLINE_TUNABLE(kLoopCarriedMaxLocals,
                "generators.LoopCarriedValues.max_locals", 4, 1, 12,
                "most local variables that start before the loops");
REDLINE_TUNABLE(kLoopCarriedVarChance,
                "generators.LoopCarriedValues.var_chance", 0.2, 0, 1,
                "probability that a local variable is var instead of let");
REDLINE_TUNABLE(kLoopCarriedMaxDepth, "generators.LoopCarriedValues.max_depth",
                3, 1, 6, "most nested loops");
REDLINE_TUNABLE(kLoopCarriedMaxIterations,
                "generators.LoopCarriedValues.max_iterations", 6, 1, 100,
                "most iterations of each loop. A low bound keeps the nested "
                "loops and the warm-up calls fast");
REDLINE_TUNABLE(kLoopCarriedZeroIterationChance,
                "generators.LoopCarriedValues.zero_iteration_chance", 0.05, 0,
                1,
                "probability that a for or for-of loop has no iteration, so "
                "that its body has no feedback (as "
                "generators.CountedLoop.zero_chance). A do-while loop runs "
                "at least 1 time.");
REDLINE_TUNABLE(kLoopCarriedMaxProperties,
                "generators.LoopCarriedValues.max_properties", 2, 0, 16,
                "most properties of a new object value");
REDLINE_TUNABLE(kLoopCarriedMaxElements,
                "generators.LoopCarriedValues.max_elements", 3, 0, 64,
                "most elements of a new array value");
REDLINE_TUNABLE(kLoopCarriedDoWhileChance,
                "generators.LoopCarriedValues.do_while_chance", 0.25, 0, 1,
                "probability of a do-while loop instead of a loop of "
                "BoundedLoop() (as generators.WhileLoop.do_while_chance)");
REDLINE_TUNABLE(kLoopCarriedLabelChance,
                "generators.LoopCarriedValues.label_chance", 0.5, 0, 1,
                "probability that a loop has a label, so that the jumps of "
                "inner loops can leave or continue it");
REDLINE_TUNABLE(kLoopCarriedMaxPaths, "generators.LoopCarriedValues.max_paths",
                3, 1, 12, "most path statements in the body of each loop");
REDLINE_TUNABLE(kLoopCarriedExitWeight,
                "generators.LoopCarriedValues.exit_weight", 3, 0, 100,
                "weight of a path that leaves the loop or the iteration");
REDLINE_TUNABLE(kLoopCarriedAssignWeight,
                "generators.LoopCarriedValues.assign_weight", 4, 0, 100,
                "weight of a path that assigns a local variable");
REDLINE_TUNABLE(kLoopCarriedTestWeight,
                "generators.LoopCarriedValues.test_weight", 1, 0, 100,
                "weight of a path whose condition is a use of a local "
                "variable");
REDLINE_TUNABLE(kLoopCarriedGeneratedWeight,
                "generators.LoopCarriedValues.generated_weight", 1, 0, 100,
                "weight of a path with generated statements");
REDLINE_TUNABLE(kLoopCarriedUnconditionalChance,
                "generators.LoopCarriedValues.unconditional_chance", 0.15, 0, 1,
                "probability that an assignment has no condition");
REDLINE_TUNABLE(kLoopCarriedSwitchChance,
                "generators.LoopCarriedValues.switch_chance", 0.2, 0, 1,
                "probability that a switch on a parameter selects a path "
                "instead of an if statement");
REDLINE_TUNABLE(kLoopCarriedCounterChance,
                "generators.LoopCarriedValues.counter_chance", 0.25, 0, 1,
                "probability that the condition of a path also reads a loop "
                "variable");
REDLINE_TUNABLE(kLoopCarriedLabeledJumpChance,
                "generators.LoopCarriedValues.labeled_jump_chance", 0.5, 0, 1,
                "probability that break or continue has the label of a loop, "
                "if a loop has a label");
REDLINE_TUNABLE(kLoopCarriedReturnChance,
                "generators.LoopCarriedValues.return_chance", 0.15, 0, 1,
                "probability that an exit is return instead of break or "
                "continue");
REDLINE_TUNABLE(kLoopCarriedSameValueWeight,
                "generators.LoopCarriedValues.same_value_weight", 2, 0, 100,
                "weight of an assignment of the start value of the variable");
REDLINE_TUNABLE(kLoopCarriedSameKindWeight,
                "generators.LoopCarriedValues.same_kind_weight", 2, 0, 100,
                "weight of an assignment of another value of the same kind");
REDLINE_TUNABLE(kLoopCarriedOtherKindWeight,
                "generators.LoopCarriedValues.other_kind_weight", 2, 0, 100,
                "weight of an assignment of a value of another kind");
REDLINE_TUNABLE(kLoopCarriedOtherVariableWeight,
                "generators.LoopCarriedValues.other_variable_weight", 1, 0, 100,
                "weight of an assignment of another local variable or a loop "
                "variable");
REDLINE_TUNABLE(kLoopCarriedOuterValueChance,
                "generators.LoopCarriedValues.outer_value_chance", 0.5, 0, 1,
                "probability that an object, an array or a function is a "
                "constant before the function, so that two places can hold "
                "the same object");
REDLINE_TUNABLE(kLoopCarriedStoreChance,
                "generators.LoopCarriedValues.store_chance", 0.7, 0, 1,
                "probability that a local variable goes to a place after the "
                "loops");
REDLINE_TUNABLE(kLoopCarriedScriptWeight,
                "generators.LoopCarriedValues.script_weight", 1, 0, 100,
                "weight of a place that is a variable before the function");
REDLINE_TUNABLE(kLoopCarriedGlobalWeight,
                "generators.LoopCarriedValues.global_weight", 1, 0, 100,
                "weight of a place that is a property of the global object");
REDLINE_TUNABLE(kLoopCarriedFieldWeight,
                "generators.LoopCarriedValues.field_weight", 1, 0, 100,
                "weight of a place that is a field of an object before the "
                "function");
REDLINE_TUNABLE(kLoopCarriedCapturedWeight,
                "generators.LoopCarriedValues.captured_weight", 1, 0, 100,
                "weight of a place that is a variable of the function that a "
                "closure reads");
REDLINE_TUNABLE(kLoopCarriedPlaceSameChance,
                "generators.LoopCarriedValues.place_same_chance", 0.5, 0, 1,
                "probability that a place holds the start value of its "
                "variable before the calls, instead of another value");
REDLINE_TUNABLE(kLoopCarriedGlobalAbsentChance,
                "generators.LoopCarriedValues.global_absent_chance", 0.25, 0, 1,
                "probability that a global property does not exist before its "
                "first store");
REDLINE_TUNABLE(kLoopCarriedBareGlobalChance,
                "generators.LoopCarriedValues.bare_global_chance", 0.5, 0, 1,
                "probability that a store into an existing global property "
                "uses the bare name instead of globalThis.name");
REDLINE_TUNABLE(kLoopCarriedMaxUses, "generators.LoopCarriedValues.max_uses", 3,
                0, 8, "most uses of each local variable after the loops");
REDLINE_TUNABLE(kLoopCarriedSmallIntMax,
                "generators.LoopCarriedValues.small_int_max", 3, 0, 100,
                "largest small integer of the arguments and the conditions. "
                "They share the range, so a condition is true for some calls "
                "and false for others");
REDLINE_TUNABLE(kLoopCarriedMaxWarmupCalls,
                "generators.LoopCarriedValues.max_warmup_calls", 3, 1, 64,
                "most calls of the function before the optimization request");
REDLINE_TUNABLE(kLoopCarriedMaxArgumentLists,
                "generators.LoopCarriedValues.max_argument_lists", 2, 1, 8,
                "most different argument lists among the warm-up calls");
REDLINE_TUNABLE(kLoopCarriedWarmupReuseChance,
                "generators.LoopCarriedValues.warmup_reuse_chance", 0.8, 0, 1,
                "probability that a warm-up call reuses an earlier argument "
                "list, so that the warm-up runs only a part of the paths");
REDLINE_TUNABLE(kLoopCarriedTurbofanChance,
                "generators.LoopCarriedValues.turbofan_chance", 0.5, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall. Both tiers make loop phis");
REDLINE_TUNABLE(kLoopCarriedMaxLaterCalls,
                "generators.LoopCarriedValues.max_later_calls", 2, 0, 8,
                "most calls after the first call of the optimized function");
REDLINE_TUNABLE(kLoopCarriedNewArgumentsChance,
                "generators.LoopCarriedValues.new_arguments_chance", 0.5, 0, 1,
                "probability that a call of the optimized function gets new "
                "arguments, which can select paths that the warm-up did not "
                "take");

// Makes one LoopCarriedValues program. The compilers make a phi at the
// header of a loop for each local variable that the loop can assign. They
// give the phi a type, a representation and constant facts before they know
// the whole loop. See the loop headers of `maglev-graph-builder.cc` and the
// loop phis of Turbofan. In this program, local variables of different
// kinds start before nested loops of different forms. Paths in the loops
// keep the variables, assign the same value, or assign another value of the
// same or of another kind. Conditions on the parameters select the paths
// and the exits, so the warm-up calls run only a part of the paths. After
// the loops, the variables go to places with facts of their own and to uses
// that depend on the type. The places are script variables, global
// properties, object fields and captured variables. Global properties have
// property cell types (`src/objects/property-details.h`). The loop forms
// come from BoundedLoop() and Fuzzilli's DoWhileLoopGenerator. The exits
// come from Fuzzilli's LoopBreakGenerator and ContinueGenerator.
class LoopCarry {
 public:
  LoopCarry(GenContext& ctx, CodeGen& cg, Statements* out)
      : ctx_(ctx),
        cg_(cg),
        r_(ctx.rng()),
        t_(ctx.tree()),
        out_(out),
        fctx_(ctx.Nested(true, false, false, false)) {}

  void Build() {
    function_ = ctx_.builder.FreshName("f");
    const int params =
        static_cast<int>(r_.Range(1, kLoopCarriedMaxParams.AsInt()));
    for (int i = 0; i < params; i++) {
      params_.push_back(ctx_.builder.FreshName("a"));
      fctx_.Declare(params_.back(), JsType::kUnknown);
    }
    Statements body;
    const int locals =
        static_cast<int>(r_.Range(1, kLoopCarriedMaxLocals.AsInt()));
    for (int i = 0; i < locals; i++) {
      Local local = {ctx_.builder.FreshName("w"), RandomKind(), nullptr};
      local.start = Value(local.kind);
      body.push_back(mk::Declare(t_,
                                 r_.Chance(kLoopCarriedVarChance())
                                     ? VariableKind::kVar
                                     : VariableKind::kLet,
                                 local.name, t_->Clone(local.start)));
      locals_.push_back(local);
    }
    // The generated statements see the start of the function.
    for (const Local& local : locals_) {
      fctx_.Declare(local.name, JsType::kUnknown);
    }
    for (const Local& local : locals_) {
      if (r_.Chance(kLoopCarriedStoreChance())) {
        AddPlace(local, &body);
      }
    }
    Loops(&body);
    After(&body);
    Push(out_, mk::FunctionDecl(t_, function_, params_, std::move(body)));
    ctx_.Declare(function_, JsType::kFunction);
    Calls();
  }

 private:
  // The kinds of the values of the local variables. The first kinds are
  // constants.
  enum class Kind {
    kInteger,
    kDouble,
    kString,
    kBoolean,
    kNull,
    kUndefined,
    kBigInt,
    kObject,
    kArray,
    kFunction,
    kCount
  };
  struct Local {
    std::string_view name;
    Kind kind;
    Expression* start;  // the start value, cloned for each use
  };
  enum class PlaceKind { kScript, kGlobal, kField, kCaptured };
  // A place that gets a local variable after the loops.
  struct Place {
    PlaceKind kind;
    std::string_view local;
    std::string_view name;    // the variable, the property or the object
    std::string_view field;   // the field of an object
    std::string_view reader;  // the closure that reads a captured variable
    bool absent;              // a global property without a first value
  };
  // A loop of the nest, from the outermost loop inwards.
  struct Loop {
    Statement* statement;
    std::string_view label;     // empty without a label
    std::string_view variable;  // the counter or the element
    Statements setup;           // statements before the loop
  };

  Expression* Id(std::string_view name) { return mk::Id(t_, name); }
  Statement* Stmt(Expression* e) { return mk::ExprStmt(t_, e); }

  Kind RandomKind() {
    return static_cast<Kind>(r_.Index(static_cast<size_t>(Kind::kCount)));
  }

  Kind OtherKind(Kind kind) {
    const size_t count = static_cast<size_t>(Kind::kCount);
    return static_cast<Kind>(
        (static_cast<size_t>(kind) + 1 + r_.Index(count - 1)) % count);
  }

  // A small integer of the range that the arguments also use.
  Expression* SmallInteger() {
    return mk::Num(
        t_, static_cast<double>(r_.Range(0, kLoopCarriedSmallIntMax.AsInt())));
  }

  // A primitive constant of `kind`.
  Expression* Constant(Kind kind) {
    switch (kind) {
      case Kind::kInteger:
        return r_.Coin() ? SmallInteger() : cg_.Integer();
      case Kind::kDouble:
        return DoubleLiteral(cg_);
      case Kind::kString:
        return cg_.String();
      case Kind::kBoolean:
        return cg_.Boolean();
      case Kind::kNull:
        return mk::Null(t_);
      case Kind::kUndefined:
        return mk::Undefined(t_);
      case Kind::kBigInt:
        return cg_.BigInt();
      default:
        return SmallInteger();
    }
  }

  // A new object, array or function of `kind`.
  Expression* NewObject(Kind kind) {
    switch (kind) {
      case Kind::kObject: {
        std::vector<Node*> properties;
        const int count = static_cast<int>(r_.Index(
            static_cast<size_t>(kLoopCarriedMaxProperties.AsInt()) + 1));
        std::vector<std::string_view> names;
        for (int i = 0; i < count; i++) {
          // `valueOf` or `toString` as a data property changes the
          // conversion of the object to a primitive.
          std::string_view name = PlainName(cg_);
          if (!IsPlainFieldName(name) ||
              std::find(names.begin(), names.end(), name) != names.end()) {
            continue;
          }
          names.push_back(name);
          properties.push_back(mk::Prop(t_, name, Constant(RandomKind())));
        }
        return mk::Object(t_, std::move(properties));
      }
      case Kind::kArray: {
        std::vector<Expression*> elements;
        const int count = static_cast<int>(
            r_.Index(static_cast<size_t>(kLoopCarriedMaxElements.AsInt()) + 1));
        const Kind element = r_.Coin() ? Kind::kInteger : Kind::kDouble;
        for (int i = 0; i < count; i++) {
          elements.push_back(Constant(element));
        }
        return mk::Array(t_, std::move(elements));
      }
      default:
        return mk::ArrowExpr(t_, {}, Constant(RandomKind()));
    }
  }

  // A value of `kind`. An object can be a constant before the function:
  // then each clone of the value is the same object.
  Expression* Value(Kind kind) {
    if (kind != Kind::kObject && kind != Kind::kArray &&
        kind != Kind::kFunction) {
      return Constant(kind);
    }
    if (!r_.Chance(kLoopCarriedOuterValueChance())) {
      return NewObject(kind);
    }
    std::string_view name = ctx_.builder.FreshName("k");
    Push(out_, mk::Const(t_, name, NewObject(kind)));
    return Id(name);
  }

  // --- places ----------------------------------------------------------------

  // The first value of a place: the start value of its variable, or
  // another value.
  Expression* PlaceValue(const Local& local) {
    return r_.Chance(kLoopCarriedPlaceSameChance()) ? t_->Clone(local.start)
                                                    : Value(RandomKind());
  }

  void AddPlace(const Local& local, Statements* body) {
    const std::vector<double> weights = {
        kLoopCarriedScriptWeight(), kLoopCarriedGlobalWeight(),
        kLoopCarriedFieldWeight(), kLoopCarriedCapturedWeight()};
    Place place = {static_cast<PlaceKind>(r_.Weighted(weights)),
                   local.name,
                   ctx_.builder.FreshName("s"),
                   {},
                   {},
                   false};
    switch (place.kind) {
      case PlaceKind::kScript:
        Push(out_, mk::Let(t_, place.name, PlaceValue(local)));
        break;
      case PlaceKind::kGlobal:
        place.absent = r_.Chance(kLoopCarriedGlobalAbsentChance());
        if (!place.absent) {
          Push(out_,
               Stmt(mk::Assign(t_, mk::Member(t_, Id("globalThis"), place.name),
                               PlaceValue(local))));
        }
        break;
      case PlaceKind::kField:
        place.field = PlainName(cg_);
        Push(out_, mk::Const(t_, place.name,
                             mk::Object(t_, {mk::Prop(t_, place.field,
                                                      PlaceValue(local))})));
        break;
      case PlaceKind::kCaptured:
        place.reader = ctx_.builder.FreshName("g");
        body->push_back(mk::Let(t_, place.name, PlaceValue(local)));
        body->push_back(
            mk::Const(t_, place.reader, mk::ArrowExpr(t_, {}, Id(place.name))));
        break;
    }
    places_.push_back(place);
  }

  // The place as an expression. A bare global name needs a property that
  // exists, or sloppy code.
  Expression* PlaceTarget(const Place& place) {
    switch (place.kind) {
      case PlaceKind::kGlobal:
        if ((!place.absent || !ctx_.syntax.strict) &&
            r_.Chance(kLoopCarriedBareGlobalChance())) {
          return Id(place.name);
        }
        return mk::Member(t_, Id("globalThis"), place.name);
      case PlaceKind::kField:
        return mk::Member(t_, Id(place.name), place.field);
      default:
        return Id(place.name);
    }
  }

  // --- conditions and paths --------------------------------------------------

  // A condition on a parameter, sometimes together with a loop variable.
  Expression* Condition(const std::vector<std::string_view>& variables) {
    Expression* parameter = Id(r_.Pick(params_));
    Expression* test = nullptr;
    switch (r_.Index(4)) {
      case 0:
        test = parameter;
        break;
      case 1:
        test = mk::Unary(t_, UnaryOp::kNot, parameter);
        break;
      case 2: {
        Expression* value = nullptr;
        switch (r_.Index(3)) {
          case 0:
            value = cg_.Boolean();
            break;
          case 1:
            value = cg_.Nullish();
            break;
          default:
            value = SmallInteger();
            break;
        }
        test =
            mk::Binary(t_, CodeGen::RandomComparisonOp(r_), parameter, value);
        break;
      }
      default:
        test = mk::Binary(t_, CodeGen::RandomComparisonOp(r_), parameter,
                          SmallInteger());
        break;
    }
    if (!variables.empty() && r_.Chance(kLoopCarriedCounterChance())) {
      Expression* counter = mk::Binary(
          t_, CodeGen::RandomComparisonOp(r_), Id(r_.Pick(variables)),
          mk::Num(t_, static_cast<double>(
                          r_.Range(0, kLoopCarriedMaxIterations.AsInt()))));
      test = mk::Logical(t_, r_.Coin() ? LogicalOp::kAnd : LogicalOp::kOr, test,
                         counter);
    }
    return test;
  }

  // `statement` in an if statement or in a case of a switch on a
  // parameter. A break in a case leaves only the switch.
  Statement* Select(Statement* statement,
                    const std::vector<std::string_view>& variables) {
    if (r_.Chance(kLoopCarriedSwitchChance())) {
      std::vector<SwitchCase*> cases = {
          mk::Case(t_, SmallInteger(), {statement})};
      if (r_.Coin()) {
        cases.push_back(mk::Case(t_, nullptr, {}));
      }
      return mk::Switch(t_, Id(r_.Pick(params_)), std::move(cases));
    }
    Statement* consequent = r_.Coin() ? statement : mk::Block(t_, {statement});
    return mk::If(t_, Condition(variables), consequent, nullptr);
  }

  // break, continue or return. Break and continue can have the label of
  // any loop of `loops`, the loops that enclose the jump.
  Statement* Jump(const std::vector<Loop>& loops, size_t level) {
    if (r_.Chance(kLoopCarriedReturnChance())) {
      return mk::Return(t_, r_.Coin() ? Id(r_.Pick(locals_).name) : nullptr);
    }
    std::vector<std::string_view> labels;
    for (size_t i = 0; i <= level; i++) {
      if (!loops[i].label.empty()) {
        labels.push_back(loops[i].label);
      }
    }
    std::string_view label;
    if (!labels.empty() && r_.Chance(kLoopCarriedLabeledJumpChance())) {
      label = r_.Pick(labels);
    }
    return r_.Coin() ? static_cast<Statement*>(mk::Break(t_, label))
                     : mk::Continue(t_, label);
  }

  // A new value for a local variable.
  Expression* AssignedValue(const Local& local,
                            const std::vector<std::string_view>& variables) {
    const std::vector<double> weights = {
        kLoopCarriedSameValueWeight(), kLoopCarriedSameKindWeight(),
        kLoopCarriedOtherKindWeight(), kLoopCarriedOtherVariableWeight()};
    switch (r_.Weighted(weights)) {
      case 0:
        return t_->Clone(local.start);
      case 1:
        return Value(local.kind);
      case 2:
        return Value(OtherKind(local.kind));
      default:
        if (!variables.empty() && r_.Coin()) {
          return Id(r_.Pick(variables));
        }
        return Id(r_.Pick(locals_).name);
    }
  }

  Statement* Assignment(const std::vector<std::string_view>& variables) {
    const Local& local = r_.Pick(locals_);
    return Stmt(
        mk::Assign(t_, Id(local.name), AssignedValue(local, variables)));
  }

  // One path of the body of loops[level].
  Statement* Path(const std::vector<Loop>& loops, size_t level,
                  GenContext& loop_ctx,
                  const std::vector<std::string_view>& variables) {
    const std::vector<double> weights = {
        kLoopCarriedExitWeight(), kLoopCarriedAssignWeight(),
        kLoopCarriedTestWeight(), kLoopCarriedGeneratedWeight()};
    switch (r_.Weighted(weights)) {
      case 0:
        return Select(Jump(loops, level), variables);
      case 2: {
        // A condition that depends on the type of a local variable.
        Statement* consequent =
            r_.Coin() ? Assignment(variables) : Jump(loops, level);
        return mk::If(t_, Use(Id(r_.Pick(locals_).name)), consequent, nullptr);
      }
      case 3: {
        // The statements go into a block, so later paths do not see their
        // variables.
        GenContext block_ctx = loop_ctx.Inner(false, false);
        CodeGen block_cg(block_ctx);
        Statements generated = block_cg.Body(block_ctx, 1);
        if (!generated.empty()) {
          // Generated code can throw.
          guard_ = true;
          return mk::Block(t_, std::move(generated));
        }
        break;
      }
      default:
        break;
    }
    Statement* assignment = Assignment(variables);
    return r_.Chance(kLoopCarriedUnconditionalChance())
               ? assignment
               : Select(assignment, variables);
  }

  // --- loops -----------------------------------------------------------------

  // A loop of `iterations` iterations with an empty body. `inner` gets the
  // loop variable. A do-while loop runs at least 1 time. Thus a loop with 0
  // iterations is a loop of BoundedLoop().
  Statement* MakeLoop(GenContext& parent, Statements* setup, GenContext& inner,
                      int iterations) {
    if (iterations == 0 || !r_.Chance(kLoopCarriedDoWhileChance())) {
      CodeGen pcg(parent);
      Statement* loop = BoundedLoop(parent, pcg, setup, inner, iterations);
      // The elements of a for-of loop are generated values, which can
      // throw. The conditions also compare the element with numbers.
      guard_ = guard_ || loop->Is<ForOfStatement>();
      return loop;
    }
    // `let n = 0; do {...} while (++n < N);`. A continue goes to the test,
    // so the loop always ends.
    std::string_view counter = ctx_.builder.FreshName("n");
    setup->push_back(mk::Let(t_, counter, mk::Num(t_, 0)));
    inner.Declare(counter, JsType::kNumber, /*is_constant=*/true);
    return mk::DoWhile(
        t_, mk::Block(t_, {}),
        mk::Binary(t_, BinaryOp::kLessThan,
                   mk::Update(t_, UpdateOp::kIncrement, true, Id(counter)),
                   mk::Num(t_, iterations)));
  }

  static Statements& BodyOf(Statement* loop) {
    if (auto* s = loop->As<DoWhileStatement>()) {
      return s->body->Cast<BlockStatement>()->body;
    }
    return LoopBlock(loop)->body;
  }

  Statement* Labeled(const Loop& loop) {
    return loop.label.empty() ? loop.statement
                              : mk::Labeled(t_, loop.label, loop.statement);
  }

  // The nested loops at the end of `body`.
  void Loops(Statements* body) {
    const int depth =
        static_cast<int>(r_.Range(1, kLoopCarriedMaxDepth.AsInt()));
    std::vector<Loop> loops;
    std::vector<GenContext> contexts;
    contexts.reserve(static_cast<size_t>(depth));
    GenContext* parent = &fctx_;
    for (int level = 0; level < depth; level++) {
      contexts.push_back(parent->Inner(true, false));
      GenContext& loop_ctx = contexts.back();
      Loop loop;
      if (r_.Chance(kLoopCarriedLabelChance())) {
        loop.label = ctx_.builder.FreshName("L");
        loop_ctx.syntax.labels.push_back(loop.label);
        loop_ctx.syntax.loop_labels.push_back(loop.label);
      }
      const int iterations = r_.Chance(kLoopCarriedZeroIterationChance())
                                 ? 0
                                 : static_cast<int>(r_.Range(
                                       1, kLoopCarriedMaxIterations.AsInt()));
      loop.statement = MakeLoop(*parent, &loop.setup, loop_ctx, iterations);
      // MakeLoop() declared the loop variable last.
      loop.variable = loop_ctx.visible.front().name;
      loops.push_back(std::move(loop));
      parent = &loop_ctx;
    }
    // The bodies from the innermost loop outwards.
    for (int level = depth - 1; level >= 0; level--) {
      const size_t index = static_cast<size_t>(level);
      std::vector<std::string_view> variables;
      for (size_t i = 0; i <= index; i++) {
        variables.push_back(loops[i].variable);
      }
      Statements statements;
      const int paths =
          static_cast<int>(r_.Range(1, kLoopCarriedMaxPaths.AsInt()));
      for (int i = 0; i < paths; i++) {
        statements.push_back(Path(loops, index, contexts[index], variables));
      }
      if (level + 1 < depth) {
        // The setup of an inner loop runs again in each iteration.
        Loop& inner = loops[index + 1];
        Statements unit = inner.setup;
        unit.push_back(Labeled(inner));
        InsertAtRandom(r_, &statements, unit);
      }
      BodyOf(loops[index].statement) = std::move(statements);
    }
    body->insert(body->end(), loops[0].setup.begin(), loops[0].setup.end());
    body->push_back(Labeled(loops[0]));
  }

  // --- after the loops -------------------------------------------------------

  // A use of `x` whose result depends on the type of `x`.
  Expression* Use(Expression* x) {
    switch (r_.Index(9)) {
      case 0:
        return mk::Binary(
            t_,
            r_.Pick({BinaryOp::kEq, BinaryOp::kNotEq, BinaryOp::kStrictEq,
                     BinaryOp::kStrictNotEq}),
            x, cg_.Nullish());
      case 1:
        return mk::Binary(t_, CodeGen::RandomComparisonOp(r_), x,
                          Value(RandomKind()));
      case 2:
        // The results of typeof (ECMAScript, the typeof operator).
        return mk::Binary(
            t_, r_.Coin() ? BinaryOp::kEq : BinaryOp::kStrictEq,
            mk::Unary(t_, UnaryOp::kTypeof, x),
            mk::Str(t_, r_.Pick({"undefined", "object", "boolean", "number",
                                 "bigint", "string", "symbol", "function"})));
      case 3:
        return mk::Binary(t_, BinaryOp::kInstanceof, x,
                          Id(r_.Pick({"Object", "Array", "Function"})));
      case 4:
        // BigInt and Number values in one operation throw a TypeError.
        guard_ = true;
        return mk::Binary(t_, CodeGen::RandomArithmeticOp(r_), x,
                          Constant(r_.Coin() ? Kind::kInteger : RandomKind()));
      case 5:
        return mk::Cond(t_,
                        mk::Binary(t_, BinaryOp::kStrictEq,
                                   mk::Unary(t_, UnaryOp::kTypeof, x),
                                   mk::Str(t_, "function")),
                        mk::Call(t_, t_->Clone(x), {}), t_->Clone(x));
      case 6:
        return r_.Coin()
                   ? static_cast<Expression*>(mk::Unary(t_, UnaryOp::kNot, x))
                   : mk::Cond(t_, x, Constant(RandomKind()),
                              Constant(RandomKind()));
      case 7: {
        MemberExpression* load = mk::Member(t_, x, "length");
        load->optional = true;
        return mk::Chain(t_, load);
      }
      default:
        return r_.Coin() ? mk::CallMethod(t_, Id("Array"), "isArray", {x})
                         : mk::CallMethod(t_, Id("Number"), "isInteger", {x});
    }
  }

  // The stores into the places and the uses, then the return.
  void After(Statements* body) {
    Statements after;
    std::vector<Expression*> results;
    for (const Local& local : locals_) {
      const int uses = static_cast<int>(
          r_.Index(static_cast<size_t>(kLoopCarriedMaxUses.AsInt()) + 1));
      for (int i = 0; i < uses; i++) {
        std::string_view name = ctx_.builder.FreshName("u");
        after.push_back(mk::Let(t_, name, Use(Id(local.name))));
        results.push_back(Id(name));
      }
    }
    for (const Place& place : places_) {
      InsertAtRandom(
          r_, &after,
          {Stmt(mk::Assign(t_, PlaceTarget(place), Id(place.local)))});
      if (r_.Coin()) {
        // A read of the place after the store.
        Expression* read =
            place.kind == PlaceKind::kCaptured
                ? static_cast<Expression*>(mk::Call(t_, Id(place.reader), {}))
                : PlaceTarget(place);
        if (place.kind == PlaceKind::kGlobal && place.absent) {
          read = mk::Member(t_, Id("globalThis"), place.name);
        }
        after.push_back(
            Stmt(mk::Binary(t_, BinaryOp::kStrictEq, read, Id(place.local))));
      }
    }
    body->insert(body->end(), after.begin(), after.end());
    Expression* result = nullptr;
    if (results.size() == 1) {
      result = results[0];
    } else if (!results.empty()) {
      result = mk::Array(t_, std::move(results));
    } else {
      result = Id(r_.Pick(locals_).name);
    }
    body->push_back(mk::Return(t_, result));
  }

  // --- the calls -------------------------------------------------------------

  Expression* Argument() {
    switch (r_.Index(5)) {
      case 0:
        return cg_.Boolean();
      case 1:
        return cg_.Nullish();
      case 2:
        return cg_.String();
      default:
        return SmallInteger();
    }
  }

  std::vector<Expression*> Arguments() {
    std::vector<Expression*> args;
    for (size_t i = 0; i < params_.size(); i++) {
      args.push_back(Argument());
    }
    return args;
  }

  Statement* Call(std::vector<Expression*> args) {
    Statement* call = Stmt(mk::Call(t_, Id(function_), std::move(args)));
    if (!guard_) {
      return call;
    }
    return Guarded(ctx_, call);
  }

  void PushNative(std::string_view native) {
    if (ctx_.natives) {
      Push(out_, Stmt(mk::Native(t_, native, {Id(function_)})));
    }
  }

  void Calls() {
    PushNative("PrepareFunctionForOptimization");
    ArgumentLists lists(
        cg_, [&]() { return Arguments(); },
        kLoopCarriedMaxArgumentLists.AsInt());
    const int warmup =
        static_cast<int>(r_.Range(1, kLoopCarriedMaxWarmupCalls.AsInt()));
    for (int i = 0; i < warmup; i++) {
      Push(out_,
           Call(lists.Next(i == 0 ? 1.0 : kLoopCarriedWarmupReuseChance())));
    }
    PushNative(r_.Chance(kLoopCarriedTurbofanChance())
                   ? "OptimizeFunctionOnNextCall"
                   : "OptimizeMaglevOnNextCall");
    Push(out_, Call(lists.Next(1.0)));
    const int later = static_cast<int>(
        r_.Index(static_cast<size_t>(kLoopCarriedMaxLaterCalls.AsInt()) + 1));
    for (int i = 0; i < later; i++) {
      Push(out_,
           Call(r_.Chance(kLoopCarriedNewArgumentsChance()) ? Arguments()
                                                            : lists.Next(1.0)));
    }
  }

  GenContext& ctx_;
  CodeGen& cg_;
  Random& r_;
  Tree* t_;
  Statements* out_;
  // The context of the body of the function.
  GenContext fctx_;
  std::string_view function_;
  std::vector<std::string_view> params_;
  std::vector<Local> locals_;
  std::vector<Place> places_;
  // True if a call of the function can throw. The calls are then in a try
  // statement.
  bool guard_ = false;
};

GEN(LoopCarriedValues) {
  LoopCarry(ctx, cg, out).Build();
  return true;
}

// --- Symbols and iteration -----------------------------------------------

REDLINE_TUNABLE(kSymbolHookMaxStatements,
                "generators.SymbolHook.max_statements", 2, 0, 16,
                "most generated statements in a hook function body");
REDLINE_TUNABLE(kSymbolHookVisibleReceiverChance,
                "generators.SymbolHook.visible_receiver_chance", 0.6, 0, 1,
                "probability that the receiver is a visible variable");
REDLINE_TUNABLE(kSymbolHookDefineChance, "generators.SymbolHook.define_chance",
                0.3, 0, 1,
                "probability that Object.defineProperty installs the hook");
REDLINE_TUNABLE(kSymbolHookUseChance, "generators.SymbolHook.use_chance", 0.8,
                0, 1, "probability of an operation that reads the hook");
REDLINE_TUNABLE(kSymbolHookMaxUnscopables,
                "generators.SymbolHook.max_unscopables", 3, 1, 16,
                "most names in a Symbol.unscopables object");
REDLINE_TUNABLE(kSymbolHookNullChance, "generators.SymbolHook.null_chance", 0.1,
                0, 1,
                "probability that Symbol.unscopables is null instead of an "
                "object");
REDLINE_TUNABLE(kSymbolHookOddSpeciesChance,
                "generators.SymbolHook.odd_species_chance", 0.2, 0, 1,
                "probability that the Symbol.species getter returns any value "
                "instead of a constructor");

// The well-known symbols of JavaScriptEnvironment.swift:55.
constexpr const char* kWellKnownSymbols[] = {
    "iterator",    "asyncIterator", "match",
    "matchAll",    "replace",       "search",
    "split",       "hasInstance",   "isConcatSpreadable",
    "unscopables", "species",       "toPrimitive",
    "toStringTag", "dispose",       "asyncDispose"};

// A function expression with `params` parameters and a generated body that
// ends with `return <result>`. A null result gives a generated value.
FunctionExpression* HookFunction(GenContext& ctx, int params,
                                 Expression* result, bool is_async = false,
                                 bool is_generator = false) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  GenContext nested = ctx.Nested(true, false, is_async, is_generator);
  std::vector<std::string_view> names;
  for (int i = 0; i < params; i++) {
    names.push_back(ctx.builder.FreshName("a"));
    nested.Declare(names.back(), JsType::kUnknown);
  }
  CodeGen inner(nested);
  Statements body =
      inner.Body(nested, r.SmallCount(kSymbolHookMaxStatements.AsInt()));
  if (is_generator) {
    body.push_back(inner.Stmt(mk::Yield(t, inner.Value(JsType::kUnknown, 1))));
    if (r.Coin()) {
      body.push_back(inner.Stmt(mk::Yield(t, AnyIterable(inner), true)));
    }
  }
  if (result == nullptr) {
    result = inner.Value(JsType::kUnknown, 1);
  }
  body.push_back(mk::Return(t, result));
  return mk::Function(t, "", names, std::move(body), is_async, is_generator);
}

// The value to install for the well-known symbol `name`. It is a function of
// the right kind for the protocol, or a plain value if the protocol reads
// one. The hook of species is a getter, so *getter becomes true for it.
Expression* HookValue(GenContext& ctx, CodeGen& cg, std::string_view name,
                      bool* getter) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  *getter = false;
  if (name == "iterator") {
    if (r.Coin()) {
      return HookFunction(ctx, 0, nullptr, false, true);
    }
    return HookFunction(ctx, 0,
                        mk::CallMethod(t, cg.ArrayLiteral(1), "values", {}));
  }
  if (name == "asyncIterator") {
    return HookFunction(ctx, 0, nullptr, true, true);
  }
  if (name == "match" && r.Coin()) {
    // IsRegExp() reads Symbol.match as a boolean.
    return cg.Boolean();
  }
  if (name == "isConcatSpreadable") {
    return r.Coin() ? cg.Boolean() : cg.Value(JsType::kUnknown, 1);
  }
  if (name == "unscopables") {
    std::vector<Node*> props;
    const int n = 1 + r.SmallCount(kSymbolHookMaxUnscopables.AsInt() - 1);
    for (int i = 0; i < n; i++) {
      props.push_back(mk::Prop(t, PlainName(cg), cg.Boolean()));
    }
    return r.Chance(kSymbolHookNullChance())
               ? static_cast<Expression*>(mk::Null(t))
               : mk::Object(t, std::move(props));
  }
  if (name == "toStringTag") {
    return cg.String();
  }
  if (name == "species") {
    *getter = true;
    Expression* ctor = cg.Variable(JsType::kClass);
    if (ctor == nullptr) {
      ctor = mk::Id(t, r.Pick({"Array", "Object", "Promise", "Map",
                               "Uint8Array", "RegExp"}));
    }
    return HookFunction(ctx, 0,
                        r.Chance(kSymbolHookOddSpeciesChance())
                            ? cg.Value(JsType::kUnknown, 1)
                            : ctor);
  }
  if (name == "split") {
    return HookFunction(ctx, 2, cg.ArrayLiteral(1));
  }
  if (name == "replace" || name == "match" || name == "search") {
    return HookFunction(ctx, 2, nullptr);
  }
  if (name == "matchAll") {
    return HookFunction(ctx, 1,
                        mk::CallMethod(t, cg.ArrayLiteral(1), "values", {}));
  }
  if (name == "hasInstance") {
    return HookFunction(ctx, 1, cg.Condition(1));
  }
  if (name == "toPrimitive") {
    return HookFunction(ctx, 1, cg.Value(JsType::kNumber, 1));
  }
  if (name == "asyncDispose") {
    return HookFunction(ctx, 0, nullptr, true, false);
  }
  // dispose
  return HookFunction(ctx, 0, nullptr);
}

// An operation that reads the hook of `name` on `receiver`, or nullptr when
// it needs a context that this position does not give.
Statement* HookUse(GenContext& ctx, CodeGen& cg, std::string_view name,
                   std::string_view receiver) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  Expression* o = mk::Id(t, receiver);
  Expression* use = nullptr;
  if (name == "iterator") {
    use = r.Coin() ? static_cast<Expression*>(mk::Array(t, {mk::Spread(t, o)}))
                   : mk::CallMethod(t, mk::Id(t, "Array"), "from", {o});
  } else if (name == "asyncIterator") {
    use = mk::CallMethod(t, mk::Id(t, "Array"), "fromAsync", {o});
  } else if (name == "match" || name == "matchAll" || name == "replace" ||
             name == "search" || name == "split") {
    std::vector<Expression*> args = {o};
    if (name == "replace") {
      args.push_back(cg.String());
    }
    const char* method = name == "match" && r.Coin()
                             ? r.Pick({"startsWith", "includes", "endsWith"})
                             : (name == "match"      ? "match"
                                : name == "matchAll" ? "matchAll"
                                : name == "replace"  ? "replace"
                                : name == "search"   ? "search"
                                                     : "split");
    use = mk::CallMethod(t, cg.String(), method, std::move(args));
  } else if (name == "hasInstance") {
    use =
        mk::Binary(t, BinaryOp::kInstanceof, cg.Value(JsType::kUnknown, 1), o);
  } else if (name == "isConcatSpreadable") {
    use = mk::CallMethod(t, cg.ArrayLiteral(1), "concat", {o});
  } else if (name == "unscopables") {
    if (ctx.syntax.strict) {
      return nullptr;
    }
    WithStatement* w = t->New<WithStatement>();
    w->object = o;
    w->body = mk::Block(t, {cg.Stmt(mk::Id(t, PlainName(cg)))});
    return w;
  } else if (name == "species") {
    use =
        mk::CallMethod(t, o, r.Pick({"map", "filter", "slice", "concat"}), {});
  } else if (name == "toPrimitive") {
    use = r.Coin() ? static_cast<Expression*>(
                         mk::Binary(t, BinaryOp::kAdd, o, cg.Number()))
                   : mk::Template(t, {"", ""}, {o});
  } else if (name == "toStringTag") {
    use = mk::Call(
        t,
        mk::Member(
            t,
            mk::Member(t, mk::Member(t, mk::Id(t, "Object"), "prototype"),
                       "toString"),
            "call"),
        {o});
  } else if (name == "dispose") {
    VariableDeclaration* d =
        mk::Declare(t, VariableKind::kUsing, ctx.builder.FreshName("u"), o);
    return mk::Try(t, {mk::Block(t, {d})}, "", {});
  } else {
    // asyncDispose
    if (!ctx.syntax.in_async || ctx.syntax.in_static_block) {
      return nullptr;
    }
    VariableDeclaration* d = mk::Declare(t, VariableKind::kAwaitUsing,
                                         ctx.builder.FreshName("u"), o);
    return mk::Try(t, {mk::Block(t, {d})}, "", {});
  }
  // The hook can throw, and the receiver may not fit the protocol.
  return mk::Try(t, {cg.Stmt(use)}, "", {});
}

// Fuzzilli's WellKnownPropertyLoad/StoreGenerator (CodeGenerators.swift:3136,
// :3145). It installs a hook for one of the 15 well-known symbols. The
// receiver is an object, an array, a regexp, a function or a class
// prototype. Then an operation reads the hook.
GEN(SymbolHook) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const std::string_view name = kWellKnownSymbols[r.Index(
      sizeof(kWellKnownSymbols) / sizeof(kWellKnownSymbols[0]))];
  // The receiver.
  std::string_view receiver;
  if (r.Chance(kSymbolHookVisibleReceiverChance())) {
    static const JsType kTypes[] = {JsType::kObject, JsType::kArray,
                                    JsType::kRegExp, JsType::kFunction,
                                    JsType::kClass};
    if (Identifier* id =
            cg.Variable(kTypes[r.Index(sizeof(kTypes) / sizeof(kTypes[0]))])) {
      receiver = id->name;
    }
  }
  if (receiver.empty()) {
    Expression* value = nullptr;
    JsType type = JsType::kObject;
    switch (r.Index(4)) {
      case 0:
        value = cg.ObjectLiteral(1);
        break;
      case 1:
        value = cg.ArrayLiteral(1);
        type = JsType::kArray;
        break;
      case 2:
        value = cg.RegExp();
        type = JsType::kRegExp;
        break;
      default:
        value = mk::Member(t, mk::Class(t, "", nullptr, {}), "prototype");
        break;
    }
    Push(out, cg.Declare(value, type, "o"));
    receiver = LastDeclared(ctx);
  }
  bool getter = false;
  Expression* hook = HookValue(ctx, cg, name, &getter);
  if (hook->Is<FunctionExpression>()) {
    hook = cg.HookCallable(hook, CodeGen::HookResult(name));
  }
  Expression* key = mk::Member(t, mk::Id(t, "Symbol"), name);
  // Function.prototype[Symbol.hasInstance] is not writable, and a getter
  // needs a descriptor: both use Object.defineProperty.
  if (getter || name == "hasInstance" || r.Chance(kSymbolHookDefineChance())) {
    std::vector<Node*> descriptor = {
        mk::Prop(t, getter ? "get" : "value", hook),
        mk::Prop(t, "configurable", mk::Bool(t, true))};
    Push(out,
         mk::Try(
             t,
             {cg.Stmt(mk::CallMethod(t, mk::Id(t, "Object"), "defineProperty",
                                     {mk::Id(t, receiver), key,
                                      mk::Object(t, std::move(descriptor))}))},
             "", {}));
  } else {
    Push(out, mk::Try(t,
                      {cg.Stmt(mk::Assign(
                          t, mk::Index(t, mk::Id(t, receiver), key), hook))},
                      "", {}));
  }
  if (r.Chance(kSymbolHookUseChance())) {
    if (Statement* use = HookUse(ctx, cg, name, receiver)) {
      Push(out, use);
    }
  }
  return true;
}

REDLINE_TUNABLE(kIteratorChainMaxSteps, "generators.IteratorChain.max_steps", 3,
                0, 8, "most lazy helper calls between the source and the end");
REDLINE_TUNABLE(kIteratorChainZipChance, "generators.IteratorChain.zip_chance",
                0.25, 0, 1,
                "probability that the source is Iterator.zip or "
                "Iterator.zipKeyed");
REDLINE_TUNABLE(kIteratorChainOptionsChance,
                "generators.IteratorChain.options_chance", 0.5, 0, 1,
                "probability that a zip call gets an options object");
REDLINE_TUNABLE(kIteratorChainZipLongestPaddingChance,
                "generators.IteratorChain.zip_longest_padding_chance", 0.5, 0,
                1,
                "probability that zip options use mode longest with padding");
REDLINE_TUNABLE(kIteratorChainMaxZipped, "generators.IteratorChain.max_zipped",
                3, 1, 8, "most iterables that a zip call combines");
REDLINE_TUNABLE(kIteratorChainMaxCount, "generators.IteratorChain.max_count", 5,
                0, 1000, "largest count passed to take and drop");
REDLINE_TUNABLE(kIteratorChainChunkWindowChance,
                "generators.IteratorChain.chunk_window_chance", 0.35, 0, 1,
                "probability that a lazy step calls chunks or windows");
REDLINE_TUNABLE(kIteratorChainManualStepChance,
                "generators.IteratorChain.manual_step_chance", 0.25, 0, 1,
                "probability that the chain ends with next and return calls");
REDLINE_TUNABLE(kIteratorChainForOfDestructChance,
                "generators.IteratorChain.for_of_destruct_chance", 0.25, 0, 1,
                "probability that a for-of destructuring loop consumes the "
                "chain");
REDLINE_TUNABLE(kIteratorChainMaxNextCalls,
                "generators.IteratorChain.max_next_calls", 3, 1, 16,
                "most next calls before return in manual stepping");

// A callback for an iterator helper: an arrow with a generated expression,
// or a function with a generated body.
Expression* HelperCallback(GenContext& ctx, int params, bool returns_iterable) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  GenContext nested = ctx.Nested(true, true, false, false);
  std::vector<std::string_view> names;
  for (int i = 0; i < params; i++) {
    names.push_back(ctx.builder.FreshName("x"));
    nested.Declare(names.back(), JsType::kUnknown);
  }
  CodeGen inner(nested);
  Expression* result =
      returns_iterable ? AnyIterable(inner) : inner.Value(JsType::kUnknown, 1);
  if (r.Coin()) {
    return mk::ArrowExpr(t, names, result);
  }
  Statements body =
      inner.Body(nested, r.SmallCount(kSymbolHookMaxStatements.AsInt()));
  body.push_back(mk::Return(t, result));
  return mk::Arrow(t, names, std::move(body));
}

// Builds an iterator chain from `Iterator.from`, `Iterator.zip`, or
// `Iterator.zipKeyed`. Lazy steps include `map`, `filter`, `flatMap`, `take`,
// `drop`, `chunks`, and `windows`. The chain ends with a terminal method,
// manual `next` and `return` calls, or `for..of` destructuring.
GEN(IteratorChain) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  Expression* chain = nullptr;
  std::vector<std::string_view> zipped_keys;
  bool yields_arrays = false;
  if (r.Chance(kIteratorChainZipChance())) {
    const int n =
        1 + static_cast<int>(
                r.Index(static_cast<size_t>(kIteratorChainMaxZipped.AsInt())));
    const bool keyed = r.Coin();
    yields_arrays = !keyed;
    std::vector<Expression*> iterables;
    std::vector<Node*> props;
    for (int i = 0; i < n; i++) {
      if (keyed) {
        std::string_view key = ctx.builder.FreshName("k");
        zipped_keys.push_back(key);
        props.push_back(mk::Prop(t, key, AnyIterable(cg)));
      } else {
        iterables.push_back(AnyIterable(cg));
      }
    }
    std::vector<Expression*> args = {
        keyed ? static_cast<Expression*>(mk::Object(t, std::move(props)))
              : mk::Array(t, std::move(iterables))};
    if (r.Chance(kIteratorChainOptionsChance())) {
      std::vector<Node*> options;
      const bool longest_pad =
          r.Chance(kIteratorChainZipLongestPaddingChance());
      options.push_back(mk::Prop(
          t, "mode",
          mk::Str(t, longest_pad ? "longest"
                                 : r.Pick({"shortest", "longest", "strict"}))));
      if (longest_pad || r.Coin()) {
        Expression* padding = nullptr;
        if (keyed) {
          std::vector<Node*> pad_props;
          for (std::string_view key : zipped_keys) {
            if (pad_props.empty() || r.Coin()) {
              pad_props.push_back(
                  mk::Prop(t, key, cg.Value(JsType::kUnknown, 1)));
            }
          }
          padding = mk::Object(t, std::move(pad_props));
        } else if (r.Coin()) {
          std::vector<Expression*> pad_elems;
          for (int i = 0; i < n; i++) {
            pad_elems.push_back(cg.Value(JsType::kUnknown, 1));
          }
          padding = mk::Array(t, std::move(pad_elems));
        } else {
          padding = cg.ArgumentFor(arg::Iterable());
        }
        options.push_back(mk::Prop(t, "padding", padding));
      }
      args.push_back(mk::Object(t, std::move(options)));
    }
    chain = mk::CallMethod(t, mk::Id(t, "Iterator"), keyed ? "zipKeyed" : "zip",
                           std::move(args));
  } else {
    chain = mk::CallMethod(t, mk::Id(t, "Iterator"), "from", {AnyIterable(cg)});
  }
  const int max_steps = kIteratorChainMaxSteps.AsInt();
  const int steps = max_steps > 0 ? (1 + r.SmallCount(max_steps - 1)) : 0;
  for (int i = 0; i < steps; i++) {
    if (r.Chance(kIteratorChainChunkWindowChance())) {
      Expression* size = cg.ArgumentFor(arg::Range(1, 16, "ChunkSize"));
      if (r.Coin()) {
        chain = mk::CallMethod(t, chain, "chunks", {size});
      } else {
        std::vector<Expression*> wargs = {size};
        if (r.Coin()) {
          wargs.push_back(mk::Str(t, r.Pick({"only-full", "allow-partial"})));
        }
        chain = mk::CallMethod(t, chain, "windows", std::move(wargs));
      }
      yields_arrays = true;
      zipped_keys.clear();
      continue;
    }
    switch (r.Index(5)) {
      case 0:
        chain =
            mk::CallMethod(t, chain, "map", {HelperCallback(ctx, 2, false)});
        yields_arrays = false;
        zipped_keys.clear();
        break;
      case 1:
        chain =
            mk::CallMethod(t, chain, "filter", {HelperCallback(ctx, 2, false)});
        break;
      case 2:
        chain = mk::CallMethod(t, chain, "flatMap",
                               {HelperCallback(ctx, 1, /*iterable=*/true)});
        yields_arrays = false;
        zipped_keys.clear();
        break;
      default:
        chain = mk::CallMethod(
            t, chain, r.Coin() ? "take" : "drop",
            {mk::Num(t, static_cast<double>(
                            r.Range(0, kIteratorChainMaxCount.AsInt())))});
        break;
    }
  }
  if (r.Chance(kIteratorChainManualStepChance())) {
    std::string_view it_name = ctx.builder.FreshName("it");
    Push(out, mk::Let(t, it_name, nullptr));
    Statements try_body;
    try_body.push_back(
        mk::ExprStmt(t, mk::Assign(t, mk::Id(t, it_name), chain)));
    const int nexts = 1 + r.SmallCount(kIteratorChainMaxNextCalls.AsInt() - 1);
    for (int i = 0; i < nexts; i++) {
      try_body.push_back(
          mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, it_name), "next", {})));
    }
    try_body.push_back(
        mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, it_name), "return", {})));
    Push(out, mk::Try(t, std::move(try_body), "e", {}));
    ctx.Declare(it_name, JsType::kIterator);
    return true;
  }
  if (r.Chance(kIteratorChainForOfDestructChance())) {
    Expression* pattern = nullptr;
    std::string_view first_var;
    if (yields_arrays || (zipped_keys.empty() && r.Coin())) {
      auto* arr_pat = t->New<ArrayPattern>();
      first_var = ctx.builder.FreshName("d");
      arr_pat->elements.push_back(mk::Id(t, first_var));
      if (r.Coin()) {
        arr_pat->elements.push_back(mk::Id(t, ctx.builder.FreshName("d")));
      }
      if (r.Coin()) {
        arr_pat->elements.push_back(
            mk::Rest(t, mk::Id(t, ctx.builder.FreshName("rest"))));
      }
      pattern = arr_pat;
    } else {
      auto* obj_pat = t->New<ObjectPattern>();
      if (!zipped_keys.empty()) {
        for (std::string_view key : zipped_keys) {
          std::string_view var = ctx.builder.FreshName("d");
          if (first_var.empty()) {
            first_var = var;
          }
          obj_pat->properties.push_back(mk::Prop(t, key, mk::Id(t, var)));
        }
      } else {
        first_var = ctx.builder.FreshName("d");
        std::string_view key = cg.PropertyName();
        if (!IsIdentifierName(key)) {
          key = "a";
        }
        obj_pat->properties.push_back(mk::Prop(t, key, mk::Id(t, first_var)));
      }
      pattern = obj_pat;
    }
    VariableDeclaration* decl =
        mk::Declare(t, VariableKind::kConst, "x", nullptr);
    decl->declarations[0]->target = pattern;
    auto* loop = t->New<ForOfStatement>();
    loop->left = decl;
    loop->right = chain;
    Statements loop_body = {mk::ExprStmt(t, mk::Id(t, first_var))};
    if (r.Coin()) {
      loop_body.push_back(mk::Break(t));
    }
    loop->body = mk::Block(t, std::move(loop_body));
    Push(out, mk::Try(t, {loop}, "e", {}));
    return true;
  }
  switch (r.Index(6)) {
    case 0:
      chain = mk::CallMethod(t, chain, "reduce",
                             {HelperCallback(ctx, 2, false), cg.Value()});
      break;
    case 1:
      chain = mk::CallMethod(t, chain, r.Pick({"some", "every", "find"}),
                             {HelperCallback(ctx, 1, false)});
      break;
    case 2:
      chain =
          mk::CallMethod(t, chain, "forEach", {HelperCallback(ctx, 1, false)});
      break;
    case 3:
      chain = mk::Array(t, {mk::Spread(t, chain)});
      break;
    default:
      chain = mk::CallMethod(t, chain, "toArray", {});
      break;
  }
  // `Iterator.zip` with mode `strict` throws on length mismatch, and callbacks
  // can throw.
  cg.DeclareMaybeGuarded(out, chain, JsType::kArray, "r", 1.0);
  return true;
}

// --- CalleeInlining ------------------------------------------------------

REDLINE_TUNABLE(kCalleeInliningVisibleCalleeChance,
                "generators.CalleeInlining.visible_callee_chance", 0.3, 0, 1,
                "probability that the callee is a visible function instead of "
                "a new function declaration");
REDLINE_TUNABLE(kCalleeInliningCallbackChance,
                "generators.CalleeInlining.callback_chance", 0.5, 0, 1,
                "probability that an Array method calls the callee as its "
                "callback, instead of a direct call");
REDLINE_TUNABLE(kCalleeInliningIndirectChance,
                "generators.CalleeInlining.indirect_chance", 0.3, 0, 1,
                "probability that a direct call uses `call`, `apply` or "
                "`Reflect.apply` instead of a plain call");
REDLINE_TUNABLE(kCalleeInliningMaxParameters,
                "generators.CalleeInlining.max_parameters", 3, 0, 16,
                "most parameters of a new callee for a direct call");
REDLINE_TUNABLE(kCalleeInliningMaxStatements,
                "generators.CalleeInlining.max_statements", 3, 0, 32,
                "most generated statements in each part of a new function");
REDLINE_TUNABLE(kCalleeInliningStatementGroups,
                "generators.CalleeInlining.statement_groups", 2, 0, 16,
                "groups of generated statements after the inner function of a "
                "new callee");
REDLINE_TUNABLE(kCalleeInliningMaxLocals,
                "generators.CalleeInlining.max_locals", 3, 1, 16,
                "most local variables of a new callee");
REDLINE_TUNABLE(kCalleeInliningConstChance,
                "generators.CalleeInlining.const_chance", 0.3, 0, 1,
                "probability that a local variable of a new callee is `const`");
REDLINE_TUNABLE(kCalleeInliningClosureChance,
                "generators.CalleeInlining.closure_chance", 0.7, 0, 1,
                "probability that a new callee makes an inner function that "
                "reads a local variable or a parameter of the callee");
REDLINE_TUNABLE(kCalleeInliningArrowChance,
                "generators.CalleeInlining.arrow_chance", 0.5, 0, 1,
                "probability that the inner function is an arrow function");
REDLINE_TUNABLE(kCalleeInliningAssignChance,
                "generators.CalleeInlining.assign_chance", 0.4, 0, 1,
                "probability of an assignment to the captured variable after "
                "the callee makes the inner function");
REDLINE_TUNABLE(kCalleeInliningMaxCalleeCalls,
                "generators.CalleeInlining.max_callee_calls", 3, 0, 64,
                "most direct calls of a new callee before the program "
                "optimizes the caller. A small maximum keeps 0 and 1 calls, "
                "thus incomplete feedback, frequent.");
REDLINE_TUNABLE(kCalleeInliningPrepareCalleeChance,
                "generators.CalleeInlining.prepare_callee_chance", 0.5, 0, 1,
                "probability that the callee gets "
                "%PrepareFunctionForOptimization before its first call");
REDLINE_TUNABLE(kCalleeInliningVisibleReceiverChance,
                "generators.CalleeInlining.visible_receiver_chance", 0.3, 0, 1,
                "probability that a receiver is a visible array instead of a "
                "new array");
REDLINE_TUNABLE(kCalleeInliningLiteralChance,
                "generators.CalleeInlining.literal_chance", 0.5, 0, 1,
                "probability that a new array is an array literal instead of "
                "a call of the Array constructor");
REDLINE_TUNABLE(kCalleeInliningMaxLength,
                "generators.CalleeInlining.max_length", 16, 0, 4096,
                "largest length argument of the Array constructor");
REDLINE_TUNABLE(kCalleeInliningFunctionChance,
                "generators.CalleeInlining.function_chance", 0.5, 0, 1,
                "probability that the call is in a new caller function that "
                "the program optimizes");
REDLINE_TUNABLE(kCalleeInliningParameterChance,
                "generators.CalleeInlining.parameter_chance", 0.5, 0, 1,
                "probability that the caller gets the receiver or the "
                "arguments as parameters instead of making them");
REDLINE_TUNABLE(kCalleeInliningMaxWarmupCalls,
                "generators.CalleeInlining.max_warmup_calls", 3, 1, 64,
                "most calls of the caller before the optimization request");
REDLINE_TUNABLE(kCalleeInliningTurbofanChance,
                "generators.CalleeInlining.turbofan_chance", 0.6, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");
REDLINE_TUNABLE(kCalleeInliningLoopChance,
                "generators.CalleeInlining.loop_chance", 0.3, 0, 1,
                "probability that a call outside a caller function is in a "
                "counted loop");
REDLINE_TUNABLE(kCalleeInliningIterations,
                "generators.CalleeInlining.iterations", 100, 2, 10000,
                "iterations of the counted loop around the call");
REDLINE_TUNABLE(kCalleeInliningGuardChance,
                "generators.CalleeInlining.guard_chance", 0.5, 0, 1,
                "probability that the call is in a try block, so that an "
                "exception does not end the program");
REDLINE_TUNABLE(kCalleeInliningEmptyReceiverChance,
                "generators.CalleeInlining.empty_receiver_chance", 0.25, 0, 1,
                "probability that a new receiver is an array without "
                "elements");
REDLINE_TUNABLE(kCalleeInliningLoopMethodChance,
                "generators.CalleeInlining.loop_method_chance", 0.7, 0, 1,
                "probability to pick the Array method from the methods that "
                "the compilers replace by a loop");
REDLINE_TUNABLE(kCalleeInliningFlowChance,
                "generators.CalleeInlining.flow_chance", 0.5, 0, 1,
                "probability that a local variable gets its value from a "
                "parameter or an earlier local variable");
REDLINE_TUNABLE(kCalleeInliningRestChance,
                "generators.CalleeInlining.rest_chance", 0.25, 0, 1,
                "probability that a new callee has a rest parameter");
REDLINE_TUNABLE(kCalleeInliningMaxIndex, "generators.CalleeInlining.max_index",
                3, 0, 1024,
                "largest index of an element read from an array source. "
                "Argument lists and callback arrays are short.");
REDLINE_TUNABLE(kCalleeInliningMaxFillers,
                "generators.CalleeInlining.max_fillers", 2, 0, 16,
                "most other parts in a new container or a new object");
REDLINE_TUNABLE(kCalleeInliningPreStatementsChance,
                "generators.CalleeInlining.pre_statements_chance", 0.25, 0, 1,
                "probability of generated statements in a new callee before "
                "its local variables");
REDLINE_TUNABLE(kCalleeInliningMaxAllocations,
                "generators.CalleeInlining.max_allocations", 2, 0, 16,
                "most sites that allocate after the inner function");

// The Array methods of the model whose first parameter is a callback.
std::vector<const BuiltinFunction*> ArrayCallbackMethods(
    const Environment& env) {
  std::vector<const BuiltinFunction*> methods;
  const BuiltinType* array = env.ForType(JsType::kArray);
  if (array == nullptr) {
    return methods;
  }
  for (const BuiltinFunction& m : array->methods) {
    const bool callback_first =
        m.params.empty() ? (m.max_args > 0 && m.args[0] == JsType::kFunction)
                         : m.params[0].kind == ArgKind::kCallback;
    if (callback_first) {
      methods.push_back(&m);
    }
  }
  return methods;
}

// The types of the arguments that the Array method `name` gives to its
// callback (ECMA-262, the properties of the Array prototype object). A
// comparator gets 2 values. A reducer gets the accumulator first. Each other
// callback gets the value, the index and the array.
std::vector<JsType> ArrayCallbackArgumentTypes(std::string_view name) {
  if (name == "sort" || name == "toSorted") {
    return {JsType::kUnknown, JsType::kUnknown};
  }
  if (name == "reduce" || name == "reduceRight") {
    return {JsType::kUnknown, JsType::kUnknown, JsType::kNumber,
            JsType::kArray};
  }
  return {JsType::kUnknown, JsType::kNumber, JsType::kArray};
}

// A receiver for an Array method: a visible array or a new array. A new
// array is an array literal or a call of the Array constructor of the model,
// with or without `new`. ECMA-262 says that the two calls make the same
// array (the Array constructor). A new array without elements is the edge
// case of each loop that the compilers make for the method: the loop runs 0
// times. It is an empty array literal, or a call with no argument or with
// the length 0.
Expression* ArrayCallbackReceiver(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  if (r.Chance(kCalleeInliningVisibleReceiverChance())) {
    if (Identifier* id = cg.Variable(JsType::kArray)) {
      return id;
    }
  }
  const bool empty = r.Chance(kCalleeInliningEmptyReceiverChance());
  const BuiltinGlobal* array = ctx.env.Global("Array");
  if (array == nullptr || r.Chance(kCalleeInliningLiteralChance())) {
    return empty ? mk::Array(t, {}) : cg.ArrayLiteral(1);
  }
  // 2 or more arguments are the elements of the new array. Thus an array
  // without elements gets at most 1 argument.
  const int most = empty ? std::min(array->max_args, 1) : array->max_args;
  const int least = std::min(array->min_args, most);
  const int count = static_cast<int>(r.Range(least, most));
  std::vector<Expression*> args;
  if (count == 1) {
    // One number argument is the length. A length that is not an array
    // length throws a RangeError, thus the length is a small integer.
    const int length =
        empty ? 0
              : static_cast<int>(r.Range(0, kCalleeInliningMaxLength.AsInt()));
    args.push_back(mk::Num(t, static_cast<double>(length)));
  } else {
    for (int i = 0; i < count; i++) {
      args.push_back(cg.Value(JsType::kUnknown, 1));
    }
  }
  Expression* constructor = mk::Id(t, array->name);
  return r.Coin() ? static_cast<Expression*>(
                        mk::New(t, constructor, std::move(args)))
                  : static_cast<Expression*>(
                        mk::Call(t, constructor, std::move(args)));
}

// The Array methods with a callback that Maglev replaces by a loop. Turbolev
// uses the graph builder of Maglev. See `TryReduceArrayForEach`,
// `TryReduceArrayMap` and `TryReduceArrayPrototypeSort` in
// `src/maglev/maglev-graph-builder.cc`.
bool IsMaglevLoopArrayMethod(std::string_view name) {
  return name == "forEach" || name == "map" || name == "sort";
}

// The Array methods with a callback that TurboFan replaces by a loop. See
// `ReduceArrayForEach`, `ReduceArrayMap`, `ReduceArrayFilter`,
// `ReduceArrayFind`, `ReduceArrayFindIndex`, `ReduceArrayEvery`,
// `ReduceArraySome`, `ReduceArrayReduce`, `ReduceArrayReduceRight` and
// `ReduceArraySort` in `src/compiler/js-call-reducer.cc`.
bool IsTurbofanLoopArrayMethod(std::string_view name) {
  for (std::string_view m :
       {"forEach", "map", "filter", "find", "findIndex", "every", "some",
        "reduce", "reduceRight", "sort"}) {
    if (name == m) {
      return true;
    }
  }
  return false;
}

// A variable of a new callee that a local variable can get its value from.
struct CalleeInliningSource {
  std::string_view name;
  JsType type = JsType::kUnknown;
};

// `kind name = ...` with the value of `source`. The forms are these:
// - the value directly,
// - a new array or object and a read,
// - an array or object destructuring,
// - an element of an array source, for example a rest parameter.
// Escape analysis and load elimination remove the new containers in the
// inlined code. Each form that applies has the same probability.
Statement* CalleeInliningFlow(GenContext& ctx, CodeGen& cg, VariableKind kind,
                              std::string_view name,
                              const CalleeInliningSource& source) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const bool is_array = source.type == JsType::kArray;
  const size_t forms = is_array ? 6 : 5;
  Expression* value = mk::Id(t, source.name);
  auto fillers = [&]() {
    return static_cast<int>(r.Range(0, kCalleeInliningMaxFillers.AsInt()));
  };
  size_t position = 0;
  switch (r.Index(forms)) {
    case 0:
      return mk::Declare(t, kind, name, value);
    case 1: {
      // [a, source, b][1]
      std::vector<Expression*> elements =
          cg.LiteralsAround(value, fillers(), 0, &position);
      return mk::Declare(t, kind, name,
                         mk::Index(t, mk::Array(t, std::move(elements)),
                                   mk::Num(t, static_cast<double>(position))));
    }
    case 2: {
      // ({a: 1, k: source}).k
      std::string_view key = ctx.builder.FreshName("k");
      return mk::Declare(
          t, kind, name,
          mk::Member(t, cg.ObjectAround(value, key, fillers()), key));
    }
    case 3: {
      // [, name] = [a, source]
      std::vector<Expression*> elements =
          cg.LiteralsAround(value, fillers(), 0, &position);
      auto* pattern = t->New<ArrayPattern>();
      for (size_t i = 0; i < position; i++) {
        pattern->elements.push_back(nullptr);
      }
      pattern->elements.push_back(mk::Id(t, name));
      VariableDeclaration* declaration =
          mk::Declare(t, kind, name, mk::Array(t, std::move(elements)));
      declaration->declarations[0]->target = pattern;
      return declaration;
    }
    case 4: {
      // {k: name} = {a: 1, k: source}
      std::string_view key = ctx.builder.FreshName("k");
      auto* pattern = t->New<ObjectPattern>();
      pattern->properties.push_back(mk::Prop(t, key, mk::Id(t, name)));
      VariableDeclaration* declaration =
          mk::Declare(t, kind, name, cg.ObjectAround(value, key, fillers()));
      declaration->declarations[0]->target = pattern;
      return declaration;
    }
    default: {
      // source[i]
      const double index =
          static_cast<double>(r.Range(0, kCalleeInliningMaxIndex.AsInt()));
      return mk::Declare(t, kind, name, mk::Index(t, value, mk::Num(t, index)));
    }
  }
}

// A new object at a site after the inner function. It is an object literal,
// an array literal, a closure, an instance of a new class or a template
// literal. Each part is a reference to one of `refs`, or a literal. With few
// calls, such a site has no feedback, and the inlined code deoptimizes
// there.
Expression* CalleeInliningAllocation(
    GenContext& ctx, CodeGen& cg, const std::vector<std::string_view>& refs) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  auto part_in = [&](CodeGen& at) -> Expression* {
    return !refs.empty() && r.Coin() ? mk::Id(t, refs[r.Index(refs.size())])
                                     : at.Literal();
  };
  auto part = [&]() -> Expression* { return part_in(cg); };
  const int count =
      static_cast<int>(r.Range(0, kCalleeInliningMaxFillers.AsInt()));
  switch (r.Index(5)) {
    case 0: {
      std::vector<Node*> properties;
      for (int i = 0; i < count; i++) {
        properties.push_back(mk::Prop(t, ctx.builder.FreshName("k"), part()));
      }
      return mk::Object(t, std::move(properties));
    }
    case 1: {
      std::vector<Expression*> elements;
      for (int i = 0; i < count; i++) {
        elements.push_back(part());
      }
      return mk::Array(t, std::move(elements));
    }
    case 2:
      return mk::ArrowExpr(t, {}, part());
    case 3: {
      // A class body is strict code, and a field initializer has no
      // `arguments`.
      GenContext field = ctx.Nested(true, true, false, false);
      field.syntax.strict = true;
      field.syntax.in_class_field = true;
      field.syntax.has_arguments = false;
      field.syntax.in_method = true;
      CodeGen field_cg(field);
      std::vector<Node*> fields;
      for (int i = 0; i < count; i++) {
        fields.push_back(
            mk::ClassField(t, ctx.builder.FreshName("k"), part_in(field_cg)));
      }
      return mk::New(t, mk::Class(t, {}, nullptr, std::move(fields)), {});
    }
    default: {
      // A template literal with at least 1 substitution makes a new string.
      std::vector<std::string_view> strings = {""};
      std::vector<Expression*> substitutions;
      for (int i = 0; i <= count; i++) {
        strings.push_back("");
        substitutions.push_back(part());
      }
      return mk::Template(t, std::move(strings), std::move(substitutions));
    }
  }
}

// The body of a new callee. The callee declares local variables. A local
// variable gets its value from a parameter or an earlier local variable
// (CalleeInliningFlow), or from a new value. An inner function reads one of
// them, and the callee calls the inner function or returns it. A later
// assignment to the captured variable is optional. Thus the captured
// variable is a context slot that the code assigns again or never assigns
// again. V8 tracks such slots (`ContextCell` in `src/objects/contexts.h`,
// flag `--function-context-cells`), and the compilers specialize the loads
// of them.
//
// The local variables come first, in order. The inner function, the sites
// that allocate, the assignment and the generated statements then go to
// random positions. Each part comes after the declarations that it uses,
// and its code sees only the variables that are declared before it. The
// inner function comes after the captured variable. The sites that
// allocate, the assignment and most generated statements come after the
// inner function. With few calls, generated statements have no feedback,
// and the inlined code ends at the first of them. Thus generated statements
// before the inner function are rare.
Statements CalleeInliningBody(GenContext& nested,
                              const std::vector<CalleeInliningSource>& params,
                              JsType result) {
  Random& r = nested.rng();
  Tree* t = T(nested);
  const int max_statements = kCalleeInliningMaxStatements.AsInt();

  // A statement of the body, and the variable that it declares, if any.
  struct Part {
    Statement* statement;
    std::string_view name;
    JsType type = JsType::kUnknown;
    bool is_const = false;
  };
  std::vector<Part> parts;
  // The context of code at position `p`: the parameters and the variables
  // that the parts before `p` declare. The context does not know the names
  // that the parts after `p` declare. Thus it uses no shared names
  // (CodeGen::SharedName), which could declare a name 2 times.
  auto context_at = [&](size_t p) {
    GenContext at = nested;
    at.body_used = true;
    for (size_t i = 0; i < p; i++) {
      if (!parts[i].name.empty()) {
        at.Declare(parts[i].name, parts[i].type, parts[i].is_const);
      }
    }
    return at;
  };
  // The position after the declaration of `name`, or 0 for a parameter.
  auto after = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < parts.size(); i++) {
      if (parts[i].name == name) {
        return i + 1;
      }
    }
    return 0;
  };
  // A random position from `low` to the end.
  auto position_from = [&](size_t low) {
    return low + r.Index(parts.size() - low + 1);
  };
  auto insert = [&](size_t p, Part part) {
    parts.insert(parts.begin() + static_cast<std::ptrdiff_t>(p), part);
  };
  // Generated statements at position `p`.
  auto generated = [&](size_t p) {
    GenContext at = context_at(p);
    CodeGen at_cg(at);
    Statements statements = at_cg.Body(at, r.SmallCount(max_statements));
    for (size_t i = 0; i < statements.size(); i++) {
      insert(p + i, {statements[i], {}});
    }
  };
  // The variables that are visible at position `p`.
  auto refs_at = [&](size_t p) {
    std::vector<std::string_view> refs;
    for (const CalleeInliningSource& param : params) {
      refs.push_back(param.name);
    }
    for (size_t i = 0; i < p; i++) {
      if (!parts[i].name.empty()) {
        refs.push_back(parts[i].name);
      }
    }
    return refs;
  };

  struct Local {
    std::string_view name;
    bool is_const;
  };
  std::vector<Local> locals;
  std::vector<CalleeInliningSource> sources = params;
  for (const CalleeInliningSource& p : params) {
    locals.push_back({p.name, false});
  }
  const int count = 1 + r.SmallCount(kCalleeInliningMaxLocals.AsInt() - 1);
  for (int i = 0; i < count; i++) {
    const bool is_const = r.Chance(kCalleeInliningConstChance());
    const VariableKind kind = is_const   ? VariableKind::kConst
                              : r.Coin() ? VariableKind::kLet
                                         : VariableKind::kVar;
    std::string_view name = nested.builder.FreshName("v");
    GenContext at = context_at(parts.size());
    CodeGen at_cg(at);
    JsType type = JsType::kUnknown;
    Statement* declaration = nullptr;
    if (!sources.empty() && r.Chance(kCalleeInliningFlowChance())) {
      const CalleeInliningSource& source = sources[r.Index(sources.size())];
      declaration = CalleeInliningFlow(at, at_cg, kind, name, source);
    } else {
      Expression* init = at_cg.Value(JsType::kUnknown, 1);
      type = Builder::GuessType(init, &nested.env);
      declaration = mk::Declare(t, kind, name, init);
    }
    parts.push_back({declaration, name, type, is_const});
    locals.push_back({name, is_const});
    sources.push_back({name, type});
  }

  std::string_view closure;
  bool assign_after = false;
  const Local* captured = nullptr;
  if (r.Chance(kCalleeInliningClosureChance())) {
    captured = &locals[r.Index(locals.size())];
    const size_t p = position_from(after(captured->name));
    GenContext at = context_at(p);
    const bool arrow = r.Chance(kCalleeInliningArrowChance());
    GenContext closure_ctx = at.Nested(true, arrow, false, false);
    CodeGen closure_cg(closure_ctx);
    Statements closure_body =
        closure_cg.Body(closure_ctx, r.SmallCount(max_statements));
    const bool assign =
        !captured->is_const && r.Chance(kCalleeInliningAssignChance());
    // The assignment is in the inner function or after it in the callee.
    const bool assign_inside = assign && r.Coin();
    assign_after = assign && !assign_inside;
    if (assign_inside) {
      closure_body.push_back(
          closure_cg.Stmt(mk::Assign(t, mk::Id(t, captured->name),
                                     closure_cg.Value(JsType::kUnknown, 1))));
    }
    closure_body.push_back(mk::Return(t, mk::Id(t, captured->name)));
    Expression* function =
        arrow ? static_cast<Expression*>(mk::Arrow(t, {}, closure_body))
              : static_cast<Expression*>(
                    mk::Function(t, {}, {}, std::move(closure_body)));
    closure = nested.builder.FreshName("g");
    insert(p,
           {mk::Const(t, closure, function), closure, JsType::kFunction, true});
  }
  // The first position after the inner function, or after the local
  // variables if there is no inner function.
  auto after_closure = [&]() {
    return closure.empty() ? after(locals.back().name) : after(closure);
  };

  if (r.Chance(kCalleeInliningPreStatementsChance())) {
    // Before the inner function, or anywhere if there is none.
    const size_t high = closure.empty() ? parts.size() : after(closure) - 1;
    generated(r.Index(high + 1));
  }
  const int allocations =
      static_cast<int>(r.Range(0, kCalleeInliningMaxAllocations.AsInt()));
  for (int i = 0; i < allocations; i++) {
    const size_t p = position_from(after_closure());
    GenContext at = context_at(p);
    CodeGen at_cg(at);
    Expression* allocation = CalleeInliningAllocation(at, at_cg, refs_at(p));
    Statement* declaration =
        at_cg.Declare(allocation, Builder::GuessType(allocation, &at.env), "a");
    const bool is_const =
        declaration->Cast<VariableDeclaration>()->declaration_kind ==
        VariableKind::kConst;
    insert(p,
           {declaration, LastDeclared(at), at.visible.front().type, is_const});
  }
  if (assign_after) {
    const size_t p = position_from(after_closure());
    GenContext at = context_at(p);
    CodeGen at_cg(at);
    insert(p, {at_cg.Stmt(mk::Assign(t, mk::Id(t, captured->name),
                                     at_cg.Value(JsType::kUnknown, 1))),
               {}});
  }
  for (int i = 0; i < kCalleeInliningStatementGroups.AsInt(); i++) {
    generated(position_from(after_closure()));
  }

  // The result is a value, a new object, a call of the inner function or
  // the inner function. A comparator returns a number.
  GenContext at = context_at(parts.size());
  CodeGen at_cg(at);
  Expression* value = nullptr;
  const size_t kinds = closure.empty() ? 2 : 4;
  switch (result == JsType::kNumber ? 0 : r.Index(kinds)) {
    case 0:
      value = at_cg.Value(result, 1);
      break;
    case 1:
      value = CalleeInliningAllocation(at, at_cg, refs_at(parts.size()));
      break;
    case 2:
      value = mk::Call(t, mk::Id(t, closure), {});
      break;
    default:
      value = mk::Id(t, closure);
      break;
  }
  Statements body;
  for (const Part& part : parts) {
    body.push_back(part.statement);
  }
  body.push_back(mk::Return(t, value));
  return body;
}

// A callee with little feedback that an optimized caller calls. A compiler
// can inline such a callee. The sites in the callee that ran 0 or 1 times
// have no feedback or incomplete feedback. Thus the inlined code has
// deoptimization points for them.
//
// The callee is a visible function or a new function declaration. A new
// callee declares local variables. An inner function captures one of them
// (CalleeInliningBody). The program calls the callee 0, 1, 2 or more times,
// with arguments of any type. Then a call site calls the callee. The call is
// direct, with `call`, `apply` or `Reflect.apply`, or an Array method of the
// model calls the callee as its callback. The compilers replace some of
// these method calls by a loop that calls the callback
// (IsMaglevLoopArrayMethod, IsTurbofanLoopArrayMethod).
//
// The call site is in a new caller function that the program warms up and
// optimizes (Fuzzilli's `ForceTurboFanCompilationGenerator` and
// `ForceMaglevCompilationGenerator`, `V8CommonProfile.swift`). The caller
// makes the receiver and the arguments or gets them as parameters. The call
// site can also be in a counted loop (Fuzzilli's
// `ForceJITCompilationThroughLoopGenerator`) or in one statement.
GEN(CalleeInlining) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  std::vector<const BuiltinFunction*> methods = ArrayCallbackMethods(ctx.env);
  // The methods that each compiler replaces by a loop. Each compiler has the
  // same probability.
  std::vector<const BuiltinFunction*> maglev_methods;
  std::vector<const BuiltinFunction*> turbofan_methods;
  for (const BuiltinFunction* m : methods) {
    if (IsMaglevLoopArrayMethod(m->name)) {
      maglev_methods.push_back(m);
    }
    if (IsTurbofanLoopArrayMethod(m->name)) {
      turbofan_methods.push_back(m);
    }
  }
  const BuiltinFunction* method = nullptr;
  if (!methods.empty() && r.Chance(kCalleeInliningCallbackChance())) {
    const std::vector<const BuiltinFunction*>* pool = &methods;
    if (r.Chance(kCalleeInliningLoopMethodChance())) {
      const std::vector<const BuiltinFunction*>& loop =
          r.Coin() ? maglev_methods : turbofan_methods;
      if (!loop.empty()) {
        pool = &loop;
      }
    }
    method = (*pool)[r.Index(pool->size())];
  }
  std::vector<JsType> types;
  if (method != nullptr) {
    types = ArrayCallbackArgumentTypes(method->name);
  }
  const bool is_comparator = method != nullptr && types.size() == 2;
  const bool is_reducer = method != nullptr && types.size() == 4;

  std::string_view callee;
  std::vector<JsType> param_types;
  bool new_callee = false;
  Identifier* visible = r.Chance(kCalleeInliningVisibleCalleeChance())
                            ? cg.Variable(JsType::kFunction)
                            : nullptr;
  if (visible != nullptr) {
    callee = visible->name;
    if (const BindingInfo* info = ctx.InfoOf(callee)) {
      param_types = info->parameters;
    }
  } else {
    // A callback can declare fewer parameters than the method gives it.
    new_callee = true;
    callee = ctx.builder.FreshName("f");
    GenContext nested = ctx.Nested(true, false, false, false);
    const size_t count = method != nullptr
                             ? r.Index(types.size() + 1)
                             : static_cast<size_t>(r.Range(
                                   0, kCalleeInliningMaxParameters.AsInt()));
    if (method == nullptr) {
      types = cg.ParameterTypes(static_cast<int>(count));
    }
    std::vector<std::string_view> params;
    std::vector<CalleeInliningSource> sources;
    for (size_t i = 0; i < count && i < types.size(); i++) {
      params.push_back(ctx.builder.FreshName("p"));
      param_types.push_back(types[i]);
      nested.Declare(params.back(), types[i]);
      sources.push_back({params.back(), types[i]});
    }
    // A rest parameter gets the arguments after the declared parameters.
    std::string_view rest;
    if (r.Chance(kCalleeInliningRestChance())) {
      rest = ctx.builder.FreshName("p");
      nested.Declare(rest, JsType::kArray);
      sources.push_back({rest, JsType::kArray});
    }
    Statements body = CalleeInliningBody(
        nested, sources, is_comparator ? JsType::kNumber : JsType::kUnknown);
    FunctionDeclaration* declaration =
        mk::FunctionDecl(t, callee, params, std::move(body));
    if (!rest.empty()) {
      declaration->params.push_back(mk::Rest(t, mk::Id(t, rest)));
    }
    Push(out, declaration);
    ctx.Declare(callee, JsType::kFunction);
    ctx.builder.RecordInfo(callee).parameters = param_types;
  }
  if (ctx.natives && r.Chance(kCalleeInliningPrepareCalleeChance())) {
    Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                                 {mk::Id(t, callee)})));
  }
  if (new_callee) {
    // A uniform number of calls. The arguments have any type.
    const int calls =
        static_cast<int>(r.Range(0, kCalleeInliningMaxCalleeCalls.AsInt()));
    for (int i = 0; i < calls; i++) {
      std::vector<Expression*> args;
      for (size_t j = 0; j < param_types.size(); j++) {
        args.push_back(cg.Value(JsType::kUnknown, 1));
      }
      Statement* call =
          cg.Stmt(mk::Call(t, mk::Id(t, callee), std::move(args)));
      Push(out, Guarded(ctx, call));
    }
  }

  // The arguments of a direct call for the code position of `at`.
  auto direct_arguments = [&](CodeGen& at) -> std::vector<Expression*> {
    return param_types.empty()
               ? at.Arguments(0, kCalleeInliningMaxParameters.AsInt())
               : at.ArgumentsFor(param_types);
  };
  // A direct call of the callee with `args`. It is a plain call, or a call
  // with `call`, `apply` or `Reflect.apply`. See ECMA-262, the properties of
  // the Function prototype object and of the Reflect object.
  auto direct = [&](CodeGen& at, std::vector<Expression*> args) {
    Expression* function = mk::Id(t, callee);
    if (!r.Chance(kCalleeInliningIndirectChance())) {
      return static_cast<Expression*>(mk::Call(t, function, std::move(args)));
    }
    Expression* receiver = at.Value(JsType::kUnknown, 1);
    switch (r.Index(3)) {
      case 0:
        args.insert(args.begin(), receiver);
        return static_cast<Expression*>(
            mk::CallMethod(t, function, "call", std::move(args)));
      case 1:
        return static_cast<Expression*>(mk::CallMethod(
            t, function, "apply", {receiver, mk::Array(t, std::move(args))}));
      default:
        return static_cast<Expression*>(mk::CallMethod(
            t, mk::Id(t, "Reflect"), "apply",
            {function, receiver, mk::Array(t, std::move(args))}));
    }
  };
  // `receiver.method(callee, ...)` for the code position of `at`. The model
  // makes the arguments, and the callee replaces the first one.
  auto iterate = [&](CodeGen& at, Expression* receiver) -> Expression* {
    std::vector<Expression*> args = at.Arguments(*method);
    if (args.empty()) {
      args.push_back(nullptr);
    }
    args[0] = mk::Id(t, callee);
    if (is_reducer && args.size() < 2) {
      // A reducer without an initial value throws a TypeError for an array
      // that has no elements.
      args.push_back(at.Value(JsType::kUnknown, 1));
    }
    return at.CallMethod(receiver, method->name, std::move(args));
  };
  // The call site for the code position of `at`, with a new receiver and
  // new arguments.
  auto site = [&](GenContext& at_ctx, CodeGen& at) -> Expression* {
    return method != nullptr ? iterate(at, ArrayCallbackReceiver(at_ctx, at))
                             : direct(at, direct_arguments(at));
  };
  const bool guard = r.Chance(kCalleeInliningGuardChance());

  if (ctx.natives && r.Chance(kCalleeInliningFunctionChance())) {
    std::string_view caller = ctx.builder.FreshName("f");
    GenContext caller_ctx = ctx.Nested(true, false, false, false);
    CodeGen caller_cg(caller_ctx);
    const bool by_parameter = r.Chance(kCalleeInliningParameterChance());
    std::vector<std::string_view> params;
    std::vector<JsType> caller_types;
    Expression* call = nullptr;
    if (by_parameter && method != nullptr) {
      params.push_back(ctx.builder.FreshName("a"));
      caller_types.push_back(JsType::kArray);
      caller_ctx.Declare(params.back(), JsType::kArray);
      call = iterate(caller_cg, mk::Id(t, params.back()));
    } else if (by_parameter) {
      std::vector<Expression*> args;
      for (JsType type : param_types) {
        params.push_back(ctx.builder.FreshName("a"));
        caller_types.push_back(type);
        caller_ctx.Declare(params.back(), type);
        args.push_back(mk::Id(t, params.back()));
      }
      call = direct(caller_cg, std::move(args));
    } else {
      call = site(caller_ctx, caller_cg);
    }
    // The call comes first in the caller. With few warm-up calls, the
    // generated statements have no feedback, and the optimized code
    // deoptimizes at the first of them. Thus statements before the call
    // can make the call unreachable in the optimized code.
    Statements body;
    caller_cg.DeclareMaybeGuarded(
        &body, call, method != nullptr ? method->result : JsType::kUnknown, "r",
        guard ? 1.0 : 0.0);
    const std::string_view result = caller_ctx.visible.front().name;
    for (Statement* s : caller_cg.Body(
             caller_ctx, r.SmallCount(kCalleeInliningMaxStatements.AsInt()))) {
      body.push_back(s);
    }
    body.push_back(mk::Return(t, mk::Id(t, result)));
    Push(out, mk::FunctionDecl(t, caller, params, std::move(body)));
    ctx.Declare(caller, JsType::kFunction);
    ctx.builder.RecordInfo(caller).parameters = caller_types;
    // The generated statements of the caller can throw for some arguments.
    // A try block keeps the warm-up calls and the optimization request.
    auto call_caller = [&]() -> Statement* {
      Statement* call = cg.Stmt(
          mk::Call(t, mk::Id(t, caller), cg.ArgumentsFor(caller_types)));
      return Guarded(ctx, call);
    };
    Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                                 {mk::Id(t, caller)})));
    // A load of a global without feedback deoptimizes. Thus the caller
    // runs at least 1 time before the optimization request.
    const int warmup =
        1 + r.SmallCount(kCalleeInliningMaxWarmupCalls.AsInt() - 1);
    for (int i = 0; i < warmup; i++) {
      Push(out, call_caller());
    }
    Push(out, cg.Stmt(mk::Native(t,
                                 r.Chance(kCalleeInliningTurbofanChance())
                                     ? "OptimizeFunctionOnNextCall"
                                     : "OptimizeMaglevOnNextCall",
                                 {mk::Id(t, caller)})));
    Push(out, call_caller());
    return true;
  }

  if (r.Chance(kCalleeInliningLoopChance())) {
    std::string_view counter = ctx.builder.FreshName("i");
    GenContext loop = ctx.Inner(true, false);
    loop.Declare(counter, JsType::kNumber, true);
    CodeGen loop_cg(loop);
    Statement* body = loop_cg.Stmt(site(loop, loop_cg));
    if (guard) {
      // A call that throws once usually throws in each iteration, thus the
      // handler ends the loop.
      body = mk::Try(t, {body}, ctx.builder.FreshName("e"), {mk::Break(t)});
    }
    Push(out,
         mk::CountedLoop(
             t, counter,
             mk::Num(t, static_cast<double>(kCalleeInliningIterations.AsInt())),
             mk::Block(t, {body})));
    return true;
  }

  cg.DeclareMaybeGuarded(out, site(ctx, cg),
                         method != nullptr ? method->result : JsType::kUnknown,
                         "r", guard ? 1.0 : 0.0);
  return true;
}

// --- SharedCallee --------------------------------------------------------

REDLINE_TUNABLE(kSharedCalleeMaxKinds, "generators.SharedCallee.max_kinds", 3,
                2, 8, "most callers, each with values of its own kind");
REDLINE_TUNABLE(kSharedCalleeMaxVariants,
                "generators.SharedCallee.max_variants", 8, 1, 32,
                "most values of one kind. An inline cache state that needs "
                "more maps gets at least that number of values.");
REDLINE_TUNABLE(kSharedCalleeMaxFields, "generators.SharedCallee.max_fields", 8,
                1, 8, "most shared properties of the plain objects");
REDLINE_TUNABLE(kSharedCalleeMonomorphicWeight,
                "generators.SharedCallee.monomorphic_weight", 1, 0, 100,
                "weight of values of a kind with 1 map");
REDLINE_TUNABLE(kSharedCalleePolymorphicWeight,
                "generators.SharedCallee.polymorphic_weight", 1, 0, 100,
                "weight of values of a kind with 2 to 4 maps");
REDLINE_TUNABLE(kSharedCalleeHomomorphicWeight,
                "generators.SharedCallee.homomorphic_weight", 1, 0, 100,
                "weight of values of a kind with more than 4 maps that keep "
                "the offsets of the shared properties");
REDLINE_TUNABLE(kSharedCalleeMegamorphicWeight,
                "generators.SharedCallee.megamorphic_weight", 1, 0, 100,
                "weight of values of a kind with more than 4 maps that move "
                "the shared properties");
REDLINE_TUNABLE(kSharedCalleeFieldChance,
                "generators.SharedCallee.field_chance", 0.75, 0, 1,
                "probability that a caller of plain objects loads or stores "
                "a shared property");
REDLINE_TUNABLE(kSharedCalleeMaxOperations,
                "generators.SharedCallee.max_operations", 2, 1, 16,
                "most operations on the value in a caller of values that are "
                "not plain objects, and yields in the generator function");
REDLINE_TUNABLE(kSharedCalleeBranchMaxOperations,
                "generators.SharedCallee.branch_max_operations", 1, 1, 16,
                "most operations on the value in a branch of the callee");
REDLINE_TUNABLE(kSharedCalleeMaxStatements,
                "generators.SharedCallee.max_statements", 2, 0, 16,
                "most generated statements at the start of a caller or of the "
                "generator function");
REDLINE_TUNABLE(kSharedCalleeCalleeMaxStatements,
                "generators.SharedCallee.callee_max_statements", 0, 0, 16,
                "most generated statements at the start of the callee");
REDLINE_TUNABLE(kSharedCalleeStoreChance,
                "generators.SharedCallee.store_chance", 0.2, 0, 1,
                "probability that an operation on a plain object stores a "
                "shared property rather than loads it");
REDLINE_TUNABLE(kSharedCalleeUseChance, "generators.SharedCallee.use_chance",
                0.75, 0, 1,
                "probability that an operation uses a loaded property");
REDLINE_TUNABLE(kSharedCalleeUseCallChance,
                "generators.SharedCallee.use_call_chance", 0.2, 0, 1,
                "probability that a use of a loaded property is a method call "
                "rather than an operation without side effects");
REDLINE_TUNABLE(kSharedCalleePureCallerChance,
                "generators.SharedCallee.pure_caller_chance", 0.5, 0, 1,
                "probability that a caller has no side effects before the call "
                "of the callee");
REDLINE_TUNABLE(kSharedCalleePlainObjectChance,
                "generators.SharedCallee.plain_object_chance", 0.5, 0, 1,
                "probability that one kind is plain objects");
REDLINE_TUNABLE(kSharedCalleeGuardOperationChance,
                "generators.SharedCallee.guard_operation_chance", 0.9, 0, 1,
                "probability that a method call of the typed builtin model "
                "in a caller is in a try statement");
REDLINE_TUNABLE(kSharedCalleeBranchGuardOperationChance,
                "generators.SharedCallee.branch_guard_operation_chance", 0.25,
                0, 1,
                "probability that a method call of the typed builtin model "
                "in the callee is in a try statement");
REDLINE_TUNABLE(kSharedCalleeStatementsBeforeChance,
                "generators.SharedCallee.statements_before_chance", 0.25, 0, 1,
                "probability that the generated statements of a caller are "
                "before the call of the callee rather than after it");
REDLINE_TUNABLE(kSharedCalleeConstantSelectorChance,
                "generators.SharedCallee.constant_selector_chance", 0.1, 0, 1,
                "probability that a caller passes a literal selector to the "
                "callee rather than its own selector parameter");
REDLINE_TUNABLE(kSharedCalleeSwitchChance,
                "generators.SharedCallee.switch_chance", 0.5, 0, 1,
                "probability that the callee selects its branch with a "
                "switch statement rather than with if statements");
REDLINE_TUNABLE(kSharedCalleeMaxRounds, "generators.SharedCallee.max_rounds", 2,
                1, 16, "most warm-up rounds over all values");
REDLINE_TUNABLE(kSharedCalleeOptimizeCallerChance,
                "generators.SharedCallee.optimize_caller_chance", 0.8, 0, 1,
                "probability that a caller gets an optimization request and "
                "runs again");
REDLINE_TUNABLE(kSharedCalleeOptimizeCalleeChance,
                "generators.SharedCallee.optimize_callee_chance", 0.2, 0, 1,
                "probability that the callee gets an optimization request "
                "and runs again");
REDLINE_TUNABLE(kSharedCalleeTurbofanChance,
                "generators.SharedCallee.turbofan_chance", 0.6, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");
REDLINE_TUNABLE(kSharedCalleeGuardChance,
                "generators.SharedCallee.guard_chance", 0.9, 0, 1,
                "probability that the calls of the callers are guarded");
REDLINE_TUNABLE(kSharedCalleeCrossCallChance,
                "generators.SharedCallee.cross_call_chance", 0.3, 0, 1,
                "probability that one caller also runs with the selector and "
                "the values of another kind");

// A shared property of the plain objects, with the type guess of its value.
struct SharedCalleeField {
  std::string_view name;
  JsType type = JsType::kUnknown;
};

// One kind of values, its values and its caller.
struct SharedCalleeKind {
  JsType type = JsType::kUnknown;
  // The values are generator objects. JsType has no type for them.
  bool generator = false;
  // The shared properties, if the values are plain objects.
  std::vector<SharedCalleeField> fields;
  // The array variable that holds the values.
  std::string_view values;
  int variants = 0;
  std::string_view caller;
};

// The kinds that a program can draw: plain objects, and the types that have
// methods in the typed builtin model. The last entry is for generator objects.
constexpr JsType kSharedCalleeTypes[] = {
    JsType::kObject,      JsType::kArray,   JsType::kString,
    JsType::kNumber,      JsType::kRegExp,  JsType::kMap,
    JsType::kSet,         JsType::kPromise, JsType::kTypedArray,
    JsType::kArrayBuffer, JsType::kDate,    JsType::kError,
    JsType::kDataView,    JsType::kWeakMap, JsType::kWeakSet,
    JsType::kIterator,    JsType::kUnknown};

// The names of the shared properties: the name pool of PoolName() in
// template_generators.cc. Objects with names of one small pool often share
// maps and transitions.
constexpr std::string_view kSharedCalleeNames[] = {"a", "b", "c", "d",
                                                   "e", "f", "g", "h"};

// The most maps of a polymorphic inline cache, the default value of
// `max_valid_polymorphic_map_count` in src/flags/flag-definitions.h.
constexpr int kSharedCalleePolymorphicMaps = 4;

// True if the typed builtin model has methods for values of `type`.
bool HasTypedMethods(CodeGen& cg, JsType type) {
  const BuiltinType* builtin = cg.env().ForType(type);
  return builtin != nullptr && !builtin->methods.empty();
}

// A literal of a primitive type. It does not allocate.
Expression* SharedCalleePrimitive(CodeGen& cg) {
  return cg.Literal(cg.rng().Pick(
      {JsType::kNumber, JsType::kString, JsType::kBoolean, JsType::kNullish}));
}

// An operation on `value` that usually has no side effects. The operations are
// from ECMAScript sections 13.5 to 13.11, 13.14, 13.15 and 21.3. They are
// operators, template literals, conditional expressions, property reads,
// element reads and functions of `Math`. The operation fits `type`. The
// values of a primitive kind and of a field are literals of that type. Objects
// get no conversion to a primitive. Nullish values get no read. BigInts get no
// arithmetic. Thus the operation seldom throws and seldom calls user code. An
// exception is the key of an element read, which can be an object. Maglev
// forgets the known fields of objects at each side effect
// (`ClearUnstableNodeAspects` in src/maglev). Thus these operations keep the
// facts of a caller until the call of the callee.
Expression* SharedCalleePureUse(CodeGen& cg, Expression* value, JsType type) {
  Random& r = cg.rng();
  Tree* t = cg.tree();
  enum Use {
    kArithmetic,
    kComparison,
    kUnary,
    kTemplate,
    kConditional,
    kProperty,
    kElement,
    kMath
  };
  std::vector<Use> uses = {kComparison, kUnary, kConditional};
  bool strict = false;
  bool conversion = true;
  switch (type) {
    case JsType::kNumber:
    case JsType::kBoolean:
    case JsType::kString:
      uses.insert(uses.end(),
                  {kArithmetic, kTemplate, kProperty, kElement, kMath});
      break;
    case JsType::kBigInt:
      uses.insert(uses.end(), {kTemplate, kProperty, kElement});
      break;
    case JsType::kNullish:
      uses.insert(uses.end(), {kArithmetic, kTemplate, kMath});
      break;
    case JsType::kUnknown:
    case JsType::kSymbol:
      strict = true;
      conversion = false;
      break;
    default:
      // Objects: a conversion to a primitive calls methods.
      uses.insert(uses.end(), {kProperty, kElement});
      strict = true;
      conversion = false;
      break;
  }
  switch (r.Pick(uses)) {
    case kArithmetic: {
      const BinaryOp op = CodeGen::RandomArithmeticOp(r);
      // `-1 ** x` is a syntax error. Thus `**` keeps `value` on the left.
      if (op == BinaryOp::kExp || r.Coin()) {
        return mk::Binary(t, op, value, cg.Literal(JsType::kNumber));
      }
      return mk::Binary(t, op, cg.Literal(JsType::kNumber), value);
    }
    case kComparison: {
      BinaryOp op = CodeGen::RandomComparisonOp(r);
      if (strict) {
        op = r.Coin() ? BinaryOp::kStrictEq : BinaryOp::kStrictNotEq;
      }
      return mk::Binary(t, op, value, SharedCalleePrimitive(cg));
    }
    case kUnary: {
      UnaryOp op = CodeGen::RandomUnaryOp(r);
      const bool converts = op == UnaryOp::kMinus || op == UnaryOp::kPlus ||
                            op == UnaryOp::kBitNot;
      if (converts && (!conversion || type == JsType::kBigInt)) {
        op = r.Pick({UnaryOp::kNot, UnaryOp::kTypeof, UnaryOp::kVoid});
      }
      return mk::Unary(t, op, value);
    }
    case kTemplate:
      return mk::Template(t, {"", ""}, {value});
    case kConditional:
      return mk::Cond(t, value, SharedCalleePrimitive(cg),
                      SharedCalleePrimitive(cg));
    case kProperty:
      if (const BuiltinType* builtin = cg.env().ForType(type);
          builtin != nullptr && !builtin->properties.empty()) {
        return cg.Property(value, r.Pick(builtin->properties));
      }
      return cg.Property(value);
    case kElement:
      return mk::Index(t, value, cg.Integer());
    case kMath: {
      std::vector<std::string_view> names;
      if (const BuiltinGlobal* math = cg.env().Global("Math")) {
        for (const BuiltinFunction& f : math->static_methods) {
          if (f.result == JsType::kNumber && f.max_args >= 1 &&
              f.args[0] == JsType::kNumber) {
            names.push_back(f.name);
          }
        }
      }
      if (names.empty()) {
        return mk::Unary(t, UnaryOp::kTypeof, value);
      }
      return mk::CallMethod(t, mk::Id(t, "Math"), r.Pick(names), {value});
    }
  }
  return value;
}

// One operation on `x` in `at`. The operation fits the values of `kind`. A
// plain object gets a load or a store of a shared property: `field`, or a
// random one if `field` is null. A generator object gets a step (ECMAScript,
// the properties of the generator prototype object). A value of another kind
// gets a method call of the typed builtin model. If `pure` is true, the
// operation has no side effects: a load of a plain object, or an operation
// without side effects on `x`.
void SharedCalleeOperation(GenContext& at, CodeGen& cg,
                           const SharedCalleeKind& kind, std::string_view x,
                           double guard_chance, bool pure, Statements* into,
                           const SharedCalleeField* field = nullptr) {
  Random& r = at.rng();
  Tree* t = at.tree();
  if (pure && kind.fields.empty()) {
    into->push_back(cg.Declare(
        SharedCalleePureUse(cg, mk::Id(t, x),
                            kind.generator ? JsType::kUnknown : kind.type),
        JsType::kUnknown));
    return;
  }
  if (kind.generator) {
    std::vector<Expression*> args;
    if (r.Coin()) {
      args.push_back(cg.Value(JsType::kUnknown, 1));
    }
    switch (r.Index(3)) {
      case 0:
        into->push_back(
            cg.Declare(mk::CallMethod(t, mk::Id(t, x), "next", std::move(args)),
                       JsType::kObject));
        return;
      case 1:
        into->push_back(cg.Declare(
            mk::CallMethod(t, mk::Id(t, x), "return", std::move(args)),
            JsType::kObject));
        return;
      default:
        // The generator can catch the exception at its yield. Otherwise the
        // try statement here catches it.
        into->push_back(
            Guarded(at, cg.Stmt(mk::CallMethod(t, mk::Id(t, x), "throw",
                                               std::move(args)))));
        return;
    }
  }
  if (!kind.fields.empty()) {
    if (field == nullptr) {
      field = &kind.fields[r.Index(kind.fields.size())];
    }
    Expression* member = mk::Member(t, mk::Id(t, x), field->name);
    if (!pure && r.Chance(kSharedCalleeStoreChance())) {
      into->push_back(cg.Stmt(mk::Assign(t, member, cg.Literal(field->type))));
      return;
    }
    // A use of the loaded value makes the compiler check its type. Later
    // code of the function, also an inlined callee, gets this fact. A method
    // call can have side effects. Then the compiler forgets the known fields
    // of `x`.
    into->push_back(cg.Declare(member, field->type));
    if (!r.Chance(kSharedCalleeUseChance())) {
      return;
    }
    Expression* loaded = mk::Id(t, LastDeclared(at));
    if (!pure && HasTypedMethods(cg, field->type) &&
        r.Chance(kSharedCalleeUseCallChance())) {
      cg.DeclareMaybeGuarded(into, cg.MethodCall(loaded, field->type),
                             JsType::kUnknown, "v", guard_chance);
    } else {
      into->push_back(cg.Declare(SharedCalleePureUse(cg, loaded, field->type),
                                 JsType::kUnknown));
    }
    return;
  }
  // The typed builtin model does not know each limit of an argument. Thus
  // some of these calls are in a try statement. After an exception, the
  // function continues and passes the value on.
  cg.DeclareMaybeGuarded(into, cg.MethodCall(mk::Id(t, x), kind.type),
                         JsType::kUnknown, "v", guard_chance);
}

// One callee with a branch for each kind of values, and one caller for each
// kind. A caller uses its value and passes it to the callee with a selector
// for its branch. The warm-up gives each branch the feedback of one kind.
// Then the program optimizes the callers, and sometimes the callee.
//
// The shape is not from Fuzzilli. It tests a behavior of V8. A closure has
// one feedback vector for all its call sites, and Maglev and Turbofan inline
// the callee with this feedback (`MaglevGraphBuilder::TryBuildInlineCall`,
// `JSInliner::ReduceJSCall`). Thus the inlined branches of the other kinds
// have feedback that does not agree with the value of the optimized caller.
//
// The maps of the values of a kind set the state of the inline caches in its
// caller (`IC::SetCache` in src/ic/ic.cc): monomorphic, polymorphic,
// homomorphic or megamorphic. The program draws one state for each kind. The
// plain objects share properties with names from a small pool. To make more
// maps, each object after the first one gets one own property.
GEN(SharedCallee) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  auto count = [&](const Tunable& max) {
    return 1 + r.SmallCount(max.AsInt() - 1);
  };

  // Draw different kinds.
  constexpr size_t kTypes =
      sizeof(kSharedCalleeTypes) / sizeof(kSharedCalleeTypes[0]);
  // Only plain objects have layouts and properties that the program sets.
  // Thus about half of the programs have one kind of plain objects, at a
  // random position. The other kinds are uniform over the other types.
  std::vector<size_t> candidates;
  for (size_t i = 0; i < kTypes; i++) {
    const JsType type = kSharedCalleeTypes[i];
    if (type != JsType::kObject &&
        (type == JsType::kUnknown || HasTypedMethods(cg, type))) {
      candidates.push_back(i);
    }
  }
  const size_t kinds_count =
      std::min(candidates.size() + 1,
               static_cast<size_t>(r.Range(2, kSharedCalleeMaxKinds.AsInt())));
  std::vector<SharedCalleeKind> kinds(kinds_count);
  const size_t plain = r.Chance(kSharedCalleePlainObjectChance())
                           ? r.Index(kinds_count)
                           : kinds_count;
  for (size_t i = 0; i < kinds_count; i++) {
    SharedCalleeKind& kind = kinds[i];
    if (i == plain || candidates.empty()) {
      kind.type = JsType::kObject;
      continue;
    }
    const size_t pick = r.Index(candidates.size());
    kind.type = kSharedCalleeTypes[candidates[pick]];
    candidates.erase(candidates.begin() + static_cast<std::ptrdiff_t>(pick));
    if (kind.type == JsType::kUnknown) {
      kind.type = JsType::kObject;
      kind.generator = true;
    }
  }

  // The values of each kind, in one constant array. The maps of the values
  // set the state of the inline caches in the caller of the kind
  // (`IC::UpdatePolymorphicIC` and `IC::UpdateHomomorphicIC` in
  // src/ic/ic.cc). By default, each state has the same probability.
  const int max_variants = kSharedCalleeMaxVariants.AsInt();
  for (SharedCalleeKind& kind : kinds) {
    const size_t state = r.Weighted(
        {kSharedCalleeMonomorphicWeight(), kSharedCalleePolymorphicWeight(),
         kSharedCalleeHomomorphicWeight(), kSharedCalleeMegamorphicWeight()});
    switch (state) {
      case 0:
        kind.variants = static_cast<int>(r.Range(1, max_variants));
        break;
      case 1:
        kind.variants = static_cast<int>(
            r.Range(2, std::min(max_variants, kSharedCalleePolymorphicMaps)));
        break;
      default:
        kind.variants = static_cast<int>(
            r.Range(kSharedCalleePolymorphicMaps + 1,
                    std::max(max_variants, kSharedCalleePolymorphicMaps + 1)));
        break;
    }
    // In each state except the first, each value after the first one gets an
    // own property with a new name, thus a new map.
    const bool new_maps = state != 0;
    std::vector<Expression*> values;
    if (kind.generator) {
      std::string_view gen = ctx.builder.FreshName("g");
      GenContext g_ctx = ctx.Nested(true, false, false, true);
      CodeGen g_cg(g_ctx);
      Statements body =
          g_cg.Body(g_ctx, r.SmallCount(kSharedCalleeMaxStatements.AsInt()));
      const int yields = count(kSharedCalleeMaxOperations);
      for (int i = 0; i < yields; i++) {
        body.push_back(
            g_cg.Stmt(mk::Yield(t, g_cg.Value(JsType::kUnknown, 1))));
      }
      Push(out, mk::FunctionDecl(t, gen, {}, std::move(body), false, true));
      ctx.Declare(gen, JsType::kFunction);
      for (int i = 0; i < kind.variants; i++) {
        values.push_back(mk::Call(t, mk::Id(t, gen), {}));
      }
    } else if (kind.type == JsType::kObject) {
      // The shared properties: different names of the pool, in random order.
      std::vector<std::string_view> pool(std::begin(kSharedCalleeNames),
                                         std::end(kSharedCalleeNames));
      const int fields =
          static_cast<int>(r.Range(1, std::min(kSharedCalleeMaxFields.AsInt(),
                                               static_cast<int>(pool.size()))));
      std::vector<Expression*> shared;
      for (int i = 0; i < fields; i++) {
        const size_t pick = r.Index(pool.size());
        Expression* value = cg.Literal();
        kind.fields.push_back(
            {pool[pick], ctx.builder.GuessExpressionType(value)});
        shared.push_back(value);
        pool.erase(pool.begin() + static_cast<std::ptrdiff_t>(pick));
      }
      // An own property after the shared properties keeps their offsets.
      // Thus the inline caches get the same handler for all maps, and become
      // homomorphic. An own property before them moves them, and the inline
      // caches become megamorphic.
      const bool prepend = state == 3;
      for (int i = 0; i < kind.variants; i++) {
        std::vector<Node*> properties;
        for (size_t k = 0; k < shared.size(); k++) {
          // The first object takes the values. The others take copies.
          properties.push_back(
              mk::Prop(t, kind.fields[k].name,
                       i == 0 ? shared[k] : t->Clone(shared[k])));
        }
        if (new_maps && i > 0) {
          Node* own = mk::Prop(t, ctx.builder.FreshName("own"), cg.Literal());
          properties.insert(prepend ? properties.begin() : properties.end(),
                            own);
        }
        values.push_back(mk::Object(t, std::move(properties)));
      }
    }
    kind.values = ctx.builder.FreshName("vs");
    Push(out, mk::Const(t, kind.values, mk::Array(t, std::move(values))));
    if (!kind.generator && kind.type != JsType::kObject) {
      // A constructor can throw. Thus each value goes into the array in a
      // guarded statement, and the array holds only the values that exist.
      // A primitive value is a literal. Value() can return an expression of
      // another type, for example a BigInt operation for a number. Then the
      // operations of SharedCalleePureUse can throw.
      const bool primitive =
          kind.type == JsType::kNumber || kind.type == JsType::kString;
      for (int i = 0; i < kind.variants; i++) {
        Expression* value =
            primitive ? cg.Literal(kind.type) : cg.Instance(kind.type);
        if (value == nullptr) {
          value = cg.Value(kind.type, 1);
        }
        Push(out, Guarded(ctx, cg.Stmt(mk::CallMethod(t, mk::Id(t, kind.values),
                                                      "push", {value}))));
      }
    }
    // The builtin objects and the generator objects get their own properties
    // after they exist. A primitive value cannot have own properties.
    if (new_maps && kind.fields.empty() && kind.type != JsType::kString &&
        kind.type != JsType::kNumber) {
      for (int i = 1; i < kind.variants; i++) {
        // A constructor that threw leaves fewer values in the array.
        Expression* value = mk::Index(t, mk::Id(t, kind.values),
                                      mk::Num(t, static_cast<double>(i)));
        Push(out,
             Guarded(ctx,
                     cg.Stmt(mk::Assign(
                         t, mk::Member(t, value, ctx.builder.FreshName("own")),
                         cg.Literal()))));
      }
    }
  }

  // The operations of `kind` on `x`, as the last statements of a function
  // body or of a branch. Returns the name of the last new variable, or `x`.
  auto operations = [&](GenContext& at, CodeGen& at_cg,
                        const SharedCalleeKind& kind, std::string_view x,
                        const Tunable& max, double guard_chance, bool pure,
                        Statements* into) -> std::string_view {
    const int n = count(max);
    for (int i = 0; i < n; i++) {
      SharedCalleeOperation(at, at_cg, kind, x, guard_chance, pure, into);
    }
    return LastDeclared(at);
  };

  // The callee: generated statements, then one branch for each kind.
  std::string_view callee = ctx.builder.FreshName("f");
  {
    std::string_view selector = ctx.builder.FreshName("k");
    std::string_view x = ctx.builder.FreshName("x");
    GenContext c_ctx = ctx.Nested(true, false, false, false);
    c_ctx.Declare(selector, JsType::kNumber, true);
    CodeGen c_cg(c_ctx);
    // The generated statements do not see `x`. Its type changes with the
    // caller, so each use of `x` here can throw for some callers. By
    // default, the callee has no generated statements. A small callee stays
    // below the bytecode limits of inlining
    // (`max_maglev_inlined_bytecode_size` in src/flags/flag-definitions.h).
    Statements body = c_cg.Body(
        c_ctx, r.SmallCount(kSharedCalleeCalleeMaxStatements.AsInt()));
    c_ctx.Declare(x, JsType::kUnknown, true);
    const bool use_switch = r.Chance(kSharedCalleeSwitchChance());
    std::vector<SwitchCase*> cases;
    Statement* chain = nullptr;
    for (size_t i = kinds.size(); i-- > 0;) {
      GenContext b_ctx = c_ctx.Inner(false, use_switch);
      b_ctx.Declare(x, kinds[i].type, true);
      CodeGen b_cg(b_ctx);
      Statements branch;
      // A try statement adds bytecode to the callee. An exception in a branch
      // ends only the current call, after the call of the caller.
      std::string_view result =
          operations(b_ctx, b_cg, kinds[i], x, kSharedCalleeBranchMaxOperations,
                     kSharedCalleeBranchGuardOperationChance(), false, &branch);
      branch.push_back(mk::Return(t, mk::Id(t, result)));
      Expression* index = mk::Num(t, static_cast<double>(i));
      if (use_switch) {
        cases.insert(cases.begin(),
                     mk::Case(t, index, {mk::Block(t, std::move(branch))}));
      } else {
        chain = mk::If(
            t, mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, selector), index),
            mk::Block(t, std::move(branch)), chain);
      }
    }
    body.push_back(use_switch ? static_cast<Statement*>(mk::Switch(
                                    t, mk::Id(t, selector), std::move(cases)))
                              : chain);
    body.push_back(mk::Return(t, mk::Id(t, x)));
    Push(out, mk::FunctionDecl(t, callee, {selector, x}, std::move(body)));
  }

  // The callers: the operations of the kind, the call of the callee and
  // generated statements. An exception before the call lowers the frequency
  // of the call below the inlining limit of Maglev
  // (`min_maglev_inlining_frequency` in src/flags/flag-definitions.h). Thus
  // most operations of a caller are in a try statement, and most generated
  // statements come after the call.
  for (size_t i = 0; i < kinds.size(); i++) {
    SharedCalleeKind& kind = kinds[i];
    kind.caller = ctx.builder.FreshName("f");
    std::string_view selector = ctx.builder.FreshName("k");
    std::string_view x = ctx.builder.FreshName("x");
    GenContext f_ctx = ctx.Nested(true, false, false, false);
    f_ctx.Declare(selector, JsType::kNumber, true);
    f_ctx.Declare(x, kind.type, true);
    CodeGen f_cg(f_ctx);
    // A pure caller has no side effects before the call: no generated
    // statements, no stores and no method calls. The other callers can have
    // them.
    const bool pure = r.Chance(kSharedCalleePureCallerChance());
    const int statements = r.SmallCount(kSharedCalleeMaxStatements.AsInt());
    const bool before =
        !pure && r.Chance(kSharedCalleeStatementsBeforeChance());
    Statements body = f_cg.Body(f_ctx, before ? statements : 0);
    const double guard_chance = kSharedCalleeGuardOperationChance();
    if (kind.fields.empty()) {
      operations(f_ctx, f_cg, kind, x, kSharedCalleeMaxOperations, guard_chance,
                 pure, &body);
    } else {
      // Each load of a shared property gives the compiler one more known
      // field of `x`, and each use gives it the type of the loaded value. The
      // inlined branches of the other kinds read `x` with these facts. Thus
      // the caller visits most shared properties, in a random order.
      std::vector<size_t> order(kind.fields.size());
      for (size_t k = 0; k < order.size(); k++) {
        order[k] = k;
      }
      for (size_t k = order.size(); k > 1; k--) {
        std::swap(order[k - 1], order[r.Index(k)]);
      }
      bool visited = false;
      for (size_t k : order) {
        if (r.Chance(kSharedCalleeFieldChance())) {
          SharedCalleeOperation(f_ctx, f_cg, kind, x, guard_chance, pure, &body,
                                &kind.fields[k]);
          visited = true;
        }
      }
      if (!visited) {
        SharedCalleeOperation(f_ctx, f_cg, kind, x, guard_chance, pure, &body);
      }
    }
    Expression* passed =
        r.Chance(kSharedCalleeConstantSelectorChance())
            ? static_cast<Expression*>(mk::Num(t, static_cast<double>(i)))
            : mk::Id(t, selector);
    Expression* call = mk::Call(t, mk::Id(t, callee), {passed, mk::Id(t, x)});
    if (before || statements == 0) {
      body.push_back(mk::Return(t, call));
    } else {
      body.push_back(f_cg.Declare(call, JsType::kUnknown));
      std::string_view result = LastDeclared(f_ctx);
      for (Statement* s : f_cg.Body(f_ctx, statements)) {
        body.push_back(s);
      }
      body.push_back(mk::Return(t, mk::Id(t, result)));
    }
    Push(out, mk::FunctionDecl(t, kind.caller, {selector, x}, std::move(body)));
  }

  // The warm-up: each caller gets all values of its kind. Without native
  // calls (`ctx.natives`), the program has the warm-up loops but no
  // requests.
  auto prepare = [&](std::string_view fn) {
    if (ctx.natives) {
      Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                                   {mk::Id(t, fn)})));
    }
  };
  prepare(callee);
  for (const SharedCalleeKind& kind : kinds) {
    prepare(kind.caller);
  }
  const bool guard = r.Chance(kSharedCalleeGuardChance());
  // `for (const v of values) fn(selector, v);` for the values of one kind.
  auto run = [&](std::string_view fn, size_t selector, bool guarded) {
    std::string_view value = ctx.builder.FreshName("v");
    Statement* s = cg.Stmt(mk::Call(
        t, mk::Id(t, fn),
        {mk::Num(t, static_cast<double>(selector)), mk::Id(t, value)}));
    return mk::ForOf(t, VariableKind::kConst, value,
                     mk::Id(t, kinds[selector].values),
                     mk::Block(t, {guarded ? Guarded(ctx, s) : s}));
  };
  Statements round;
  for (size_t i = 0; i < kinds.size(); i++) {
    round.push_back(run(kinds[i].caller, i, guard));
  }
  const int rounds = count(kSharedCalleeMaxRounds);
  if (rounds == 1) {
    for (Statement* s : round) {
      Push(out, s);
    }
  } else {
    Push(out, mk::CountedLoop(t, ctx.builder.FreshName("i"),
                              mk::Num(t, static_cast<double>(rounds)),
                              mk::Block(t, std::move(round))));
  }

  // The optimization requests. Each caller has its own conflict: the
  // feedback of its kind against the branches of the other kinds. Thus most
  // callers get a request and run again on their values.
  auto optimize = [&](std::string_view fn, size_t selector) {
    const bool turbofan = r.Chance(kSharedCalleeTurbofanChance());
    if (ctx.natives) {
      Push(out, cg.Stmt(mk::Native(t,
                                   turbofan ? "OptimizeFunctionOnNextCall"
                                            : "OptimizeMaglevOnNextCall",
                                   {mk::Id(t, fn)})));
    }
    Push(out, run(fn, selector, guard));
  };
  bool optimized = false;
  for (size_t i = 0; i < kinds.size(); i++) {
    if (r.Chance(kSharedCalleeOptimizeCallerChance())) {
      optimize(kinds[i].caller, i);
      optimized = true;
    }
  }
  if (!optimized || r.Chance(kSharedCalleeOptimizeCalleeChance())) {
    optimize(callee, r.Index(kinds.size()));
  }
  if (r.Chance(kSharedCalleeCrossCallChance())) {
    // The operations of a caller can throw for a value of another kind.
    const size_t caller = r.Index(kinds.size());
    const size_t other =
        (caller + 1 + r.Index(kinds.size() - 1)) % kinds.size();
    Push(out, run(kinds[caller].caller, other, true));
  }

  // The code after this generator sees the arrays and the functions. The
  // bodies above do not see them. A call with other values there gives a
  // branch the feedback of another kind. A change of an array gives a caller
  // a value of another kind.
  for (const SharedCalleeKind& kind : kinds) {
    ctx.Declare(kind.values, JsType::kArray, true);
  }
  ctx.Declare(callee, JsType::kFunction);
  ctx.builder.RecordInfo(callee).parameters = {JsType::kNumber,
                                               JsType::kUnknown};
  for (const SharedCalleeKind& kind : kinds) {
    ctx.Declare(kind.caller, JsType::kFunction);
    ctx.builder.RecordInfo(kind.caller).parameters = {JsType::kNumber,
                                                      kind.type};
  }
  return true;
}

// --- Keyed inline caches -------------------------------------------------

REDLINE_TUNABLE(kKeyedIcMinReceivers, "generators.KeyedIc.min_receivers", 2, 1,
                8, "fewest receivers in one KeyedIc block");
REDLINE_TUNABLE(kKeyedIcMaxReceivers, "generators.KeyedIc.max_receivers", 4, 1,
                8, "most receivers in one KeyedIc block");
REDLINE_TUNABLE(kKeyedIcPoolSize, "generators.KeyedIc.pool_size", 4, 1, 8,
                "property names in the shared pool");
REDLINE_TUNABLE(kKeyedIcMaxIndex, "generators.KeyedIc.max_index", 3, 0, 16,
                "largest integer element index in the key pool");
REDLINE_TUNABLE(kKeyedIcMaxProps, "generators.KeyedIc.max_props", 2, 0, 8,
                "most properties on a generated plain object receiver");
REDLINE_TUNABLE(kKeyedIcKeyCount, "generators.KeyedIc.key_count", 4, 2, 8,
                "number of keys drawn for one KeyedIc block");
REDLINE_TUNABLE(kKeyedIcIndexKeyChance, "generators.KeyedIc.index_key_chance",
                0.45, 0, 1, "probability that a drawn key is an integer index");
REDLINE_TUNABLE(kKeyedIcSymbolKeyChance, "generators.KeyedIc.symbol_key_chance",
                0.15, 0, 1,
                "probability that a drawn key is a well-known symbol");
REDLINE_TUNABLE(kKeyedIcHookChance, "generators.KeyedIc.hook_chance", 0.75, 0,
                1, "probability to include an accessor or Proxy receiver");
REDLINE_TUNABLE(kKeyedIcMaxHooks, "generators.KeyedIc.max_hooks", 2, 1, 4,
                "most accessor or Proxy receivers in one block");
REDLINE_TUNABLE(kKeyedIcMaxReentry, "generators.KeyedIc.max_reentry", 4, 1, 16,
                "most re-entrant hook invocations per block execution");
REDLINE_TUNABLE(kKeyedIcMaxReentryCalls, "generators.KeyedIc.max_reentry_calls",
                3, 1, 8, "most helper calls inside one re-entrant hook");
REDLINE_TUNABLE(kKeyedIcTrapBodyChance, "generators.KeyedIc.trap_body_chance",
                0.25, 0, 1,
                "probability to append generated statements inside a hook");
REDLINE_TUNABLE(kKeyedIcMaxTrapStatements,
                "generators.KeyedIc.max_trap_statements", 2, 1, 8,
                "most generated statements appended inside one hook");
REDLINE_TUNABLE(kKeyedIcWrapperChance, "generators.KeyedIc.wrapper_chance", 0.6,
                0, 1, "probability to emit a constant-key wrapper function");
REDLINE_TUNABLE(kKeyedIcMinCalls, "generators.KeyedIc.min_calls", 3, 1, 16,
                "fewest top-level calls to the keyed helper or wrapper");
REDLINE_TUNABLE(kKeyedIcMaxCalls, "generators.KeyedIc.max_calls", 8, 1, 16,
                "most top-level calls to the keyed helper or wrapper");
REDLINE_TUNABLE(kKeyedIcPrepareChance, "generators.KeyedIc.prepare_chance", 0.5,
                0, 1,
                "probability to prepare the helper and wrapper for "
                "optimization");
REDLINE_TUNABLE(kKeyedIcOptimizeChance, "generators.KeyedIc.optimize_chance",
                0.4, 0, 1,
                "probability to optimize the helper or wrapper at top level");
REDLINE_TUNABLE(kKeyedIcTurbofanChance, "generators.KeyedIc.turbofan_chance",
                0.5, 0, 1,
                "probability to use %OptimizeFunctionOnNextCall instead of "
                "%OptimizeMaglevOnNextCall");
REDLINE_TUNABLE(kKeyedIcGuardChance, "generators.KeyedIc.guard_chance", 0.8, 0,
                1, "probability to guard a top-level call in try/catch");
REDLINE_TUNABLE(kKeyedIcReuseReceiverChance,
                "generators.KeyedIc.reuse_receiver_chance", 0.25, 0, 1,
                "probability to reuse a visible object as a data receiver");

enum class KeyedIcOp : uint8_t { kLoad, kStore, kHas };

struct KeyedIcKey {
  enum class Kind : uint8_t { kIndex, kName, kSymbol };
  Kind kind = Kind::kIndex;
  int64_t index = 0;
  std::string_view name;
};

struct KeyedIcReceiver {
  std::string_view name;
  size_t hook_key_index = 0;
};

// Builds a fresh expression node for `key`.
Expression* KeyedIcKeyExpr(Tree* t, const KeyedIcKey& key) {
  switch (key.kind) {
    case KeyedIcKey::Kind::kIndex:
      return mk::Num(t, static_cast<double>(key.index));
    case KeyedIcKey::Kind::kName:
      return mk::Str(t, key.name);
    case KeyedIcKey::Kind::kSymbol:
      return mk::Member(t, mk::Id(t, "Symbol"), key.name);
  }
  return mk::Num(t, 0);
}

// Builds a property key node for an object literal property and sets
// `computed`.
Expression* KeyedIcLiteralKey(Tree* t, const KeyedIcKey& key, bool* computed) {
  switch (key.kind) {
    case KeyedIcKey::Kind::kIndex:
      *computed = false;
      return mk::Num(t, static_cast<double>(key.index));
    case KeyedIcKey::Kind::kName:
      *computed = false;
      return mk::Id(t, key.name);
    case KeyedIcKey::Kind::kSymbol:
      *computed = true;
      return mk::Member(t, mk::Id(t, "Symbol"), key.name);
  }
  *computed = false;
  return mk::Num(t, 0);
}

// Draws one key from integer indices, short property names, or well-known
// symbols.
KeyedIcKey DrawKeyedIcKey(Random& r, int pool_size, int max_index) {
  static constexpr std::string_view kNames[] = {"a", "b", "c", "d",
                                                "e", "f", "g", "h"};
  constexpr int kMaxNames =
      static_cast<int>(sizeof(kNames) / sizeof(kNames[0]));
  const double roll = r.Double();
  const double index_p = kKeyedIcIndexKeyChance();
  const double symbol_p = kKeyedIcSymbolKeyChance();
  KeyedIcKey key;
  if (roll < index_p) {
    key.kind = KeyedIcKey::Kind::kIndex;
    key.index = r.Range(0, std::max(0, max_index));
  } else if (roll < index_p + symbol_p) {
    key.kind = KeyedIcKey::Kind::kSymbol;
    key.name = kWellKnownSymbols[r.Index(sizeof(kWellKnownSymbols) /
                                         sizeof(kWellKnownSymbols[0]))];
  } else {
    key.kind = KeyedIcKey::Kind::kName;
    const size_t limit =
        static_cast<size_t>(std::clamp(pool_size, 1, kMaxNames));
    key.name = kNames[r.Index(limit)];
  }
  return key;
}

// Wraps `stmts` in a `try` block with a fresh catch binding.
Statement* GuardStatements(GenContext& ctx, Statements stmts) {
  return mk::Try(T(ctx), std::move(stmts), ctx.builder.FreshName("e"), {});
}

// Builds a call to `fn_name` or `wrap_name` for `receiver`.
Expression* BuildKeyedIcCall(GenContext& ctx, KeyedIcOp op,
                             std::string_view fn_name,
                             std::string_view wrap_name,
                             std::string_view receiver, const KeyedIcKey& key,
                             bool use_wrapper, int max_index) {
  Tree* t = T(ctx);
  if (use_wrapper && !wrap_name.empty()) {
    return mk::Call(t, mk::Id(t, wrap_name), {mk::Id(t, receiver)});
  }
  std::vector<Expression*> args = {mk::Id(t, receiver), KeyedIcKeyExpr(t, key)};
  if (op == KeyedIcOp::kStore) {
    args.push_back(mk::Num(
        t, static_cast<double>(ctx.rng().Range(0, std::max(0, max_index)))));
  }
  return mk::Call(t, mk::Id(t, fn_name), std::move(args));
}

// Builds a keyed helper (`o[k]`, `o[k] = v`, or `k in o`) with varied
// receivers, mixed keys, and bounded re-entrant hooks.
GEN(KeyedIc) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const bool guard_all = ctx.cannot_throw;
  const int pool_size = kKeyedIcPoolSize.AsInt();
  const int max_index = std::max(0, kKeyedIcMaxIndex.AsInt());
  const int min_recv = std::max(1, kKeyedIcMinReceivers.AsInt());
  const int max_recv = std::max(min_recv, kKeyedIcMaxReceivers.AsInt());
  const int total_recv = static_cast<int>(r.Range(min_recv, max_recv));
  const int key_count = std::max(2, kKeyedIcKeyCount.AsInt());
  const int max_reentry = std::max(1, kKeyedIcMaxReentry.AsInt());
  const int max_reentry_calls = std::max(1, kKeyedIcMaxReentryCalls.AsInt());
  const int arr_len = std::max(2, max_index + 1);
  const KeyedIcOp op = static_cast<KeyedIcOp>(r.Index(3));

  auto maybe_guard = [&](Statement* stmt) -> Statement* {
    if (guard_all || r.Chance(kKeyedIcGuardChance())) {
      return GuardStatements(ctx, {stmt});
    }
    return stmt;
  };

  auto make_smi_array = [&]() -> ArrayExpression* {
    std::vector<Expression*> elems;
    elems.reserve(static_cast<size_t>(arr_len));
    for (int e = 0; e < arr_len; e++) {
      elems.push_back(mk::Num(t, static_cast<double>(e)));
    }
    return mk::Array(t, std::move(elems));
  };

  // Draw the shared key pool before creating wrappers and hooks.
  std::vector<KeyedIcKey> keys;
  keys.reserve(static_cast<size_t>(key_count));
  for (int i = 0; i < key_count; i++) {
    keys.push_back(DrawKeyedIcKey(r, pool_size, max_index));
  }

  // Emit the keyed-access helper function.
  std::string_view fn_name = ctx.builder.FreshName("kf");
  std::string_view p_obj = ctx.builder.FreshName("o");
  std::string_view p_key = ctx.builder.FreshName("k");
  std::vector<std::string_view> fn_params = {p_obj, p_key};
  std::vector<JsType> fn_types = {JsType::kObject, JsType::kUnknown};
  Statements fn_body;
  if (op == KeyedIcOp::kLoad) {
    fn_body.push_back(
        mk::Return(t, mk::Index(t, mk::Id(t, p_obj), mk::Id(t, p_key))));
  } else if (op == KeyedIcOp::kStore) {
    std::string_view p_val = ctx.builder.FreshName("v");
    fn_params.push_back(p_val);
    fn_types.push_back(JsType::kUnknown);
    fn_body.push_back(mk::ExprStmt(
        t, mk::Assign(t, mk::Index(t, mk::Id(t, p_obj), mk::Id(t, p_key)),
                      mk::Id(t, p_val))));
    fn_body.push_back(mk::Return(t, mk::Id(t, p_val)));
  } else {
    fn_body.push_back(mk::Return(
        t, mk::Binary(t, BinaryOp::kIn, mk::Id(t, p_key), mk::Id(t, p_obj))));
  }
  Push(out,
       mk::FunctionDecl(t, fn_name, std::move(fn_params), std::move(fn_body)));
  ctx.Declare(fn_name, JsType::kFunction);
  ctx.builder.RecordInfo(fn_name).parameters = std::move(fn_types);

  // Optionally emit a wrapper that passes one constant key to the helper.
  std::string_view wrap_name;
  if (r.Chance(kKeyedIcWrapperChance())) {
    wrap_name = ctx.builder.FreshName("kw");
    std::string_view wp = ctx.builder.FreshName("o");
    const KeyedIcKey& wkey = r.Pick(keys);
    std::vector<Expression*> wargs = {mk::Id(t, wp), KeyedIcKeyExpr(t, wkey)};
    if (op == KeyedIcOp::kStore) {
      wargs.push_back(mk::Num(t, static_cast<double>(r.Range(0, max_index))));
    }
    Push(out, mk::FunctionDecl(t, wrap_name, {wp},
                               {mk::Return(t, mk::Call(t, mk::Id(t, fn_name),
                                                       std::move(wargs)))}));
    ctx.Declare(wrap_name, JsType::kFunction);
    ctx.builder.RecordInfo(wrap_name).parameters = {JsType::kObject};
  }

  // Create plain data receivers first so hooks can read them safely.
  const bool want_hook = total_recv >= 2 && r.Chance(kKeyedIcHookChance());
  const int hook_count =
      want_hook
          ? std::min(total_recv - 1, 1 + r.SmallCount(std::max(
                                             0, kKeyedIcMaxHooks.AsInt() - 1)))
          : 0;
  const int data_count = total_recv - hook_count;
  std::vector<KeyedIcReceiver> receivers;
  receivers.reserve(static_cast<size_t>(total_recv));
  std::vector<std::string_view> data_names;
  data_names.reserve(static_cast<size_t>(data_count));

  // Collect distinct outer receivers before declaring fresh ones. Skip
  // `arguments` because hooks shadow it, and skip module namespaces.
  std::vector<std::string_view> reusable;
  for (const Variable& v : ctx.visible) {
    // Inspect the innermost binding only so shadowed entries stay skipped.
    if (ctx.FindVisible(v.name) != &v) {
      continue;
    }
    if (v.name == "arguments" || v.is_namespace) {
      continue;
    }
    if (v.type != JsType::kObject && v.type != JsType::kArray &&
        v.type != JsType::kTypedArray) {
      continue;
    }
    reusable.push_back(v.name);
  }

  for (int i = 0; i < data_count; i++) {
    if (!reusable.empty() && r.Chance(kKeyedIcReuseReceiverChance())) {
      const size_t pick = r.Index(reusable.size());
      const std::string_view existing = reusable[pick];
      reusable.erase(reusable.begin() + static_cast<ptrdiff_t>(pick));
      receivers.push_back({existing, 0});
      data_names.push_back(existing);
      continue;
    }
    Expression* init = nullptr;
    JsType rtype = JsType::kObject;
    std::string_view prefix = "ko";
    switch (r.Index(6)) {
      case 0: {
        std::vector<Node*> props;
        const int nprops = r.SmallCount(std::max(0, kKeyedIcMaxProps.AsInt()));
        for (int p = 0; p < nprops; p++) {
          KeyedIcKey pk = DrawKeyedIcKey(r, pool_size, max_index);
          bool computed = false;
          Expression* pkey = KeyedIcLiteralKey(t, pk, &computed);
          props.push_back(mk::Prop(
              t, pkey, mk::Num(t, static_cast<double>(r.Range(0, max_index))),
              computed));
        }
        init = mk::Object(t, std::move(props));
        break;
      }
      case 1: {
        init = make_smi_array();
        rtype = JsType::kArray;
        prefix = "ka";
        break;
      }
      case 2: {
        std::vector<Expression*> elems;
        elems.reserve(static_cast<size_t>(arr_len));
        for (int e = 0; e < arr_len; e++) {
          elems.push_back(mk::Num(t, static_cast<double>(e) + 0.5));
        }
        init = mk::Array(t, std::move(elems));
        rtype = JsType::kArray;
        prefix = "ka";
        break;
      }
      case 3: {
        std::vector<Expression*> elems;
        elems.reserve(static_cast<size_t>(arr_len));
        for (int e = 0; e < arr_len; e++) {
          elems.push_back(e % 2 == 1 ? nullptr
                                     : mk::Num(t, static_cast<double>(e)));
        }
        init = mk::Array(t, std::move(elems));
        rtype = JsType::kArray;
        prefix = "ka";
        break;
      }
      case 4: {
        const char* ctor = r.Pick({"Int32Array", "Uint8Array", "Float64Array"});
        init = mk::New(t, mk::Id(t, ctor),
                       {mk::Num(t, static_cast<double>(arr_len))});
        rtype = JsType::kTypedArray;
        prefix = "kta";
        break;
      }
      default: {
        init = mk::CallMethod(t, mk::Id(t, "Object"), "create", {mk::Null(t)});
        break;
      }
    }
    std::string_view rname = ctx.builder.FreshName(prefix);
    Push(out, mk::Const(t, rname, init));
    ctx.Declare(rname, rtype, /*is_constant=*/true);
    receivers.push_back({rname, 0});
    data_names.push_back(rname);
  }

  // Use a monotonic counter to cap total re-entrant hook calls.
  std::string_view depth_name;
  if (hook_count > 0) {
    depth_name = ctx.builder.FreshName("kd");
    Push(out, mk::Let(t, depth_name, mk::Num(t, 0)));
    ctx.Declare(depth_name, JsType::kNumber, /*is_constant=*/true);
  }

  // Builds a bounded re-entrant body for an accessor or `Proxy` trap.
  auto make_hook_body = [&](GenContext& nested, Expression* ret_expr) {
    Statements reentry;
    const int calls = 1 + r.SmallCount(max_reentry_calls - 1);
    for (int i = 0; i < calls; i++) {
      std::string_view target = r.Pick(data_names);
      const bool use_wrap = !wrap_name.empty() && r.Coin();
      const KeyedIcKey& ckey = r.Pick(keys);
      reentry.push_back(GuardStatements(
          nested, {mk::ExprStmt(t, BuildKeyedIcCall(nested, op, fn_name,
                                                    wrap_name, target, ckey,
                                                    use_wrap, max_index))}));
    }
    if (r.Chance(kKeyedIcTrapBodyChance())) {
      CodeGen inner(nested);
      const int max_stmts = std::max(1, kKeyedIcMaxTrapStatements.AsInt());
      Statements extra = inner.Body(nested, 1 + r.SmallCount(max_stmts - 1));
      if (!extra.empty()) {
        reentry.push_back(GuardStatements(nested, std::move(extra)));
      }
    }
    Expression* check = mk::Binary(
        t, BinaryOp::kLessThanEq,
        mk::Update(t, UpdateOp::kIncrement, true, mk::Id(t, depth_name)),
        mk::Num(t, static_cast<double>(max_reentry)));
    Statements body = {mk::If(t, check, mk::Block(t, std::move(reentry)))};
    if (ret_expr != nullptr) {
      body.push_back(mk::Return(t, ret_expr));
    }
    return body;
  };

  auto make_getter_fn = [&]() -> FunctionExpression* {
    GenContext nested = MethodContext(ctx);
    Expression* ret = mk::Num(t, static_cast<double>(r.Range(0, max_index)));
    return mk::Function(t, "", {}, make_hook_body(nested, ret));
  };

  auto make_setter_fn = [&]() -> FunctionExpression* {
    GenContext nested = MethodContext(ctx);
    std::string_view vp = ctx.builder.FreshName("v");
    nested.Declare(vp, JsType::kUnknown);
    return mk::Function(t, "", {vp}, make_hook_body(nested, nullptr));
  };

  auto make_accessor_props = [&](const KeyedIcKey& hkey, bool add_get,
                                 bool add_set) {
    std::vector<Node*> props;
    if (add_get) {
      bool computed = false;
      Expression* pkey = KeyedIcLiteralKey(t, hkey, &computed);
      Property* p = mk::Prop(t, pkey, make_getter_fn(), computed);
      p->property_kind = PropertyKind::kGet;
      props.push_back(p);
    }
    if (add_set) {
      bool computed = false;
      Expression* pkey = KeyedIcLiteralKey(t, hkey, &computed);
      Property* p = mk::Prop(t, pkey, make_setter_fn(), computed);
      p->property_kind = PropertyKind::kSet;
      props.push_back(p);
    }
    return props;
  };

  // Emit hooked receivers with accessors or `Proxy` traps.
  for (int i = 0; i < hook_count; i++) {
    const size_t key_idx = r.Index(keys.size());
    const KeyedIcKey& hkey = keys[key_idx];
    const bool add_get = op == KeyedIcOp::kLoad || r.Coin();
    const bool add_set = op == KeyedIcOp::kStore || !add_get || r.Coin();
    const int kind = static_cast<int>(r.Index(4));
    if (kind == 0) {
      // Define an own accessor on a fresh array or plain object.
      const bool on_array = r.Coin();
      Expression* base = on_array ? static_cast<Expression*>(make_smi_array())
                                  : static_cast<Expression*>(mk::Object(t, {}));
      JsType rtype = on_array ? JsType::kArray : JsType::kObject;
      std::string_view rname = ctx.builder.FreshName("kh");
      Push(out, mk::Const(t, rname, base));
      ctx.Declare(rname, rtype, /*is_constant=*/true);
      std::vector<Node*> desc = {
          mk::Prop(t, "configurable", mk::Bool(t, true)),
          mk::Prop(t, "enumerable", mk::Bool(t, true)),
      };
      if (add_get) {
        desc.push_back(cg.HookProperty("get", make_getter_fn(), JsType::kNumber,
                                       CodeGen::HookWork::kKeep));
      }
      if (add_set) {
        desc.push_back(cg.HookProperty("set", make_setter_fn(),
                                       JsType::kUnknown,
                                       CodeGen::HookWork::kKeep));
      }
      Statement* def = mk::ExprStmt(
          t, mk::CallMethod(t, mk::Id(t, "Object"), "defineProperty",
                            {mk::Id(t, rname), KeyedIcKeyExpr(t, hkey),
                             mk::Object(t, std::move(desc))}));
      Push(out, maybe_guard(def));
      receivers.push_back({rname, key_idx});
    } else if (kind == 1) {
      // Emit an object literal with an accessor property.
      std::vector<Node*> props = make_accessor_props(hkey, add_get, add_set);
      std::string_view rname = ctx.builder.FreshName("kh");
      Push(out, mk::Const(t, rname, mk::Object(t, std::move(props))));
      ctx.Declare(rname, JsType::kObject, /*is_constant=*/true);
      receivers.push_back({rname, key_idx});
    } else if (kind == 2) {
      // Put the accessor on a fresh prototype so built-in prototypes stay
      // clean.
      std::vector<Node*> props = make_accessor_props(hkey, add_get, add_set);
      std::string_view pname = ctx.builder.FreshName("kp");
      Push(out, mk::Const(t, pname, mk::Object(t, std::move(props))));
      ctx.Declare(pname, JsType::kObject, /*is_constant=*/true);
      std::string_view rname = ctx.builder.FreshName("kh");
      Push(out, mk::Const(t, rname,
                          mk::CallMethod(t, mk::Id(t, "Object"), "create",
                                         {mk::Id(t, pname)})));
      ctx.Declare(rname, JsType::kObject, /*is_constant=*/true);
      receivers.push_back({rname, key_idx});
    } else {
      // Emit a `Proxy` that wraps a fresh object or array.
      Expression* target = r.Coin()
                               ? static_cast<Expression*>(make_smi_array())
                               : static_cast<Expression*>(mk::Object(t, {}));
      const bool trap_get = op == KeyedIcOp::kLoad || r.Coin();
      const bool trap_set = op == KeyedIcOp::kStore || r.Coin();
      const bool trap_has =
          op == KeyedIcOp::kHas || (!trap_get && !trap_set) || r.Coin();
      std::vector<Node*> handler;
      auto add_trap =
          [&](std::string_view trap_name,
              std::initializer_list<std::pair<const char*, JsType>> param_specs,
              auto make_fallback) {
            GenContext nested = MethodContext(ctx);
            std::vector<std::string_view> pnames;
            pnames.reserve(param_specs.size());
            for (const auto& [prefix, ptype] : param_specs) {
              std::string_view pname = ctx.builder.FreshName(prefix);
              nested.Declare(pname, ptype);
              pnames.push_back(pname);
            }
            Expression* ret = nullptr;
            if (r.Coin()) {
              std::vector<Expression*> reflect_args;
              reflect_args.reserve(pnames.size());
              for (std::string_view pname : pnames) {
                reflect_args.push_back(mk::Id(t, pname));
              }
              ret = mk::CallMethod(t, mk::Id(t, "Reflect"), trap_name,
                                   std::move(reflect_args));
            } else {
              ret = make_fallback();
            }
            handler.push_back(
                mk::Method(t, trap_name,
                           mk::Function(t, "", std::move(pnames),
                                        make_hook_body(nested, ret))));
          };
      if (trap_get) {
        add_trap("get",
                 {{"t", JsType::kObject},
                  {"k", JsType::kUnknown},
                  {"r", JsType::kObject}},
                 [&]() {
                   return mk::Num(t,
                                  static_cast<double>(r.Range(0, max_index)));
                 });
      }
      if (trap_set) {
        add_trap("set",
                 {{"t", JsType::kObject},
                  {"k", JsType::kUnknown},
                  {"v", JsType::kUnknown},
                  {"r", JsType::kObject}},
                 [&]() { return mk::Bool(t, true); });
      }
      if (trap_has) {
        add_trap("has", {{"t", JsType::kObject}, {"k", JsType::kUnknown}},
                 [&]() { return mk::Bool(t, r.Coin()); });
      }
      std::string_view rname = ctx.builder.FreshName("kh");
      Push(out,
           mk::Const(t, rname,
                     mk::New(t, mk::Id(t, "Proxy"),
                             {target, mk::Object(t, std::move(handler))})));
      ctx.Declare(rname, JsType::kObject, /*is_constant=*/true);
      receivers.push_back({rname, key_idx});
    }
  }

  // Emit optional preparation, top-level calls, and optional optimization.
  const int min_calls = std::max(1, kKeyedIcMinCalls.AsInt());
  const int max_calls = std::max(min_calls, kKeyedIcMaxCalls.AsInt());
  const int num_calls = static_cast<int>(r.Range(min_calls, max_calls));
  const bool will_optimize =
      ctx.natives && num_calls >= 2 && r.Chance(kKeyedIcOptimizeChance());
  const bool will_prepare =
      ctx.natives && (will_optimize || r.Chance(kKeyedIcPrepareChance()));
  if (will_prepare) {
    Push(out, mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                         {mk::Id(t, fn_name)})));
    if (!wrap_name.empty()) {
      Push(out, mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                           {mk::Id(t, wrap_name)})));
    }
  }

  const int opt_slot =
      will_optimize ? static_cast<int>(r.Range(1, num_calls - 1)) : -1;
  int hook_slot = -1;
  if (hook_count > 0) {
    // Keep the guaranteed hook call separate from `opt_slot`.
    if (opt_slot >= 0) {
      const int pick =
          static_cast<int>(r.Index(static_cast<size_t>(num_calls - 1)));
      hook_slot = pick >= opt_slot ? pick + 1 : pick;
    } else {
      hook_slot = static_cast<int>(r.Index(static_cast<size_t>(num_calls)));
    }
  }
  const std::string_view opt_target =
      (!wrap_name.empty() && r.Coin()) ? wrap_name : fn_name;
  for (int i = 0; i < num_calls; i++) {
    if (i == opt_slot) {
      std::string_view native = r.Chance(kKeyedIcTurbofanChance())
                                    ? "OptimizeFunctionOnNextCall"
                                    : "OptimizeMaglevOnNextCall";
      Push(out,
           mk::ExprStmt(t, mk::Native(t, native, {mk::Id(t, opt_target)})));
      const std::string_view orecv = r.Pick(receivers).name;
      const KeyedIcKey& okey = r.Pick(keys);
      Push(out,
           maybe_guard(mk::ExprStmt(
               t, BuildKeyedIcCall(ctx, op, fn_name, wrap_name, orecv, okey,
                                   opt_target == wrap_name, max_index))));
      continue;
    }
    if (i == hook_slot) {
      const size_t hidx = static_cast<size_t>(data_count) +
                          r.Index(static_cast<size_t>(hook_count));
      const KeyedIcReceiver& hr = receivers[hidx];
      Push(out, maybe_guard(mk::ExprStmt(
                    t, BuildKeyedIcCall(ctx, op, fn_name, wrap_name, hr.name,
                                        keys[hr.hook_key_index], false,
                                        max_index))));
      continue;
    }
    const bool use_wrap = !wrap_name.empty() && r.Coin();
    const std::string_view crecv = r.Pick(receivers).name;
    const KeyedIcKey& ckey = r.Pick(keys);
    Push(out, maybe_guard(mk::ExprStmt(
                  t, BuildKeyedIcCall(ctx, op, fn_name, wrap_name, crecv, ckey,
                                      use_wrap, max_index))));
  }
  return true;
}

// --- ValuePredicates ---------------------------------------------------------

REDLINE_TUNABLE(kValuePredicatesMinValues,
                "generators.ValuePredicates.min_values", 2, 2, 16,
                "fewest sample values in the input array");
REDLINE_TUNABLE(kValuePredicatesMaxValues,
                "generators.ValuePredicates.max_values", 6, 2, 16,
                "most sample values in the input array");
REDLINE_TUNABLE(kValuePredicatesMaxChecks,
                "generators.ValuePredicates.max_checks", 3, 1, 8,
                "most predicate or conversion checks per step");
REDLINE_TUNABLE(kValuePredicatesFunctionChance,
                "generators.ValuePredicates.function_chance", 0.7, 0, 1,
                "probability of placing the checks in an optimized function");
REDLINE_TUNABLE(kValuePredicatesLoopBodyChance,
                "generators.ValuePredicates.loop_body_chance", 0.5, 0, 1,
                "probability of looping over the sample array in the function");
REDLINE_TUNABLE(kValuePredicatesGuardChance,
                "generators.ValuePredicates.guard_chance", 0.45, 0, 1,
                "probability of wrapping a check in a type guard");
REDLINE_TUNABLE(kValuePredicatesNegateGuardChance,
                "generators.ValuePredicates.negate_guard_chance", 0.25, 0, 1,
                "probability of negating the type guard condition");
REDLINE_TUNABLE(
    kValuePredicatesSpecialNumberChance,
    "generators.ValuePredicates.special_number_chance", 0.25, 0, 1,
    "probability that a number literal is `-0`, `NaN`, or infinity");
REDLINE_TUNABLE(kValuePredicatesHoleChance,
                "generators.ValuePredicates.hole_chance", 0.15, 0, 1,
                "probability that a sample array slot is a hole");
REDLINE_TUNABLE(kValuePredicatesReuseVisibleChance,
                "generators.ValuePredicates.reuse_visible_chance", 0.2, 0, 1,
                "probability of adding a visible variable to the sample array");
REDLINE_TUNABLE(kValuePredicatesWarmupRounds,
                "generators.ValuePredicates.warmup_rounds", 3, 1, 16,
                "warm-up rounds before the optimization request");
REDLINE_TUNABLE(kValuePredicatesTurbofanChance,
                "generators.ValuePredicates.turbofan_chance", 0.6, 0, 1,
                "probability of `%OptimizeFunctionOnNextCall` rather than "
                "`%OptimizeMaglevOnNextCall`");

// Standard ECMA-262 unary predicates and conversions.
struct ValuePredicateEntry {
  const char* object;  // Empty for global functions.
  const char* name;
  bool can_throw;
  bool returns_bool;
};

constexpr ValuePredicateEntry kValuePredicates[] = {
    {"Number", "isNaN", false, true},
    {"Number", "isFinite", false, true},
    {"Number", "isInteger", false, true},
    {"Number", "isSafeInteger", false, true},
    {"Number", "parseInt", true, false},
    {"Number", "parseFloat", true, false},
    {"", "Number", true, false},
    {"", "isNaN", true, true},
    {"", "isFinite", true, true},
    {"", "parseInt", true, false},
    {"", "parseFloat", true, false},
    {"", "Boolean", false, true},
    {"", "String", true, false},
    {"Array", "isArray", false, true},
    {"Object", "isFrozen", false, true},
    {"Object", "isSealed", false, true},
    {"Object", "isExtensible", false, true},
};

constexpr std::string_view kTypeofTags[] = {
    "undefined", "object", "boolean", "number",
    "bigint",    "string", "symbol",  "function",
};

constexpr std::string_view kNumericStrings[] = {
    "", "0", "-0", "42", "1.5", "NaN", "Infinity", "0x10", " 7 ", "abc",
};

enum class ValueFamily : uint8_t {
  kMixed,
  kNumbers,
  kStrings,
  kObjects,
  kNumbersAndStrings,
  kNumbersAndNullish,
  kPrimitives,
  kCount,
};

enum class NonFiniteKind : uint8_t { kNaN, kPosInf, kNegInf };

// Emits `NaN` or infinity directly, or via division when shadowed.
Expression* SafeNonFinite(Tree* t, CodeGen& cg, NonFiniteKind kind) {
  if (kind == NonFiniteKind::kNaN) {
    return cg.ImplicitGlobalAllowed("NaN")
               ? static_cast<Expression*>(mk::Id(t, "NaN"))
               : mk::Binary(t, BinaryOp::kDiv, mk::Num(t, 0.0),
                            mk::Num(t, 0.0));
  }
  const bool negative = kind == NonFiniteKind::kNegInf;
  if (cg.ImplicitGlobalAllowed("Infinity")) {
    Expression* inf = mk::Id(t, "Infinity");
    return negative ? mk::Unary(t, UnaryOp::kMinus, inf) : inf;
  }
  return mk::Binary(t, BinaryOp::kDiv, mk::Num(t, negative ? -1.0 : 1.0),
                    mk::Num(t, 0.0));
}

// Replaces `NaN` or infinity literals with arithmetic when shadowed.
Expression* SafeNumberExpr(Tree* t, CodeGen& cg, Expression* expr) {
  auto* lit = expr->As<NumericLiteral>();
  if (lit == nullptr || std::isfinite(lit->value)) {
    return expr;
  }
  const NonFiniteKind kind = std::isnan(lit->value) ? NonFiniteKind::kNaN
                             : lit->value < 0.0     ? NonFiniteKind::kNegInf
                                                    : NonFiniteKind::kPosInf;
  return SafeNonFinite(t, cg, kind);
}

Expression* PredicateSampleNumber(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  if (r.Chance(kValuePredicatesSpecialNumberChance())) {
    switch (r.Index(4)) {
      case 0:
        return mk::Unary(t, UnaryOp::kMinus, mk::Num(t, 0.0));
      case 1:
        return SafeNonFinite(t, cg, NonFiniteKind::kNaN);
      case 2:
        return SafeNonFinite(t, cg, NonFiniteKind::kPosInf);
      default:
        return SafeNonFinite(t, cg, NonFiniteKind::kNegInf);
    }
  }
  if (r.Coin()) {
    return SafeNumberExpr(t, cg, cg.Integer());
  }
  Expression* raw = SafeNumberExpr(t, cg, cg.Number());
  auto* lit = raw->As<NumericLiteral>();
  if (lit != nullptr && std::trunc(lit->value) == lit->value) {
    lit->value += 0.5;
  }
  return raw;
}

Expression* PredicateNullish(Tree* t, CodeGen& cg, Random& r) {
  if (r.Coin()) {
    return mk::Null(t);
  }
  return cg.ImplicitGlobalAllowed("undefined")
             ? static_cast<Expression*>(mk::Undefined(t))
             : mk::Unary(t, UnaryOp::kVoid, mk::Num(t, 0.0));
}

Expression* PredicateSampleString(Tree* t, CodeGen& cg, Random& r) {
  if (r.Coin()) {
    return mk::Str(t, kNumericStrings[r.Index(std::size(kNumericStrings))]);
  }
  return cg.String();
}

Expression* PredicateSampleObject(GenContext& ctx, CodeGen& cg,
                                  bool allow_wrappers, bool* may_throw) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  switch (r.Index(allow_wrappers ? 7 : 4)) {
    case 0:
      return mk::Object(t, {});
    case 1:
      return mk::Array(t, {SafeNumberExpr(t, cg, cg.Integer())});
    case 2: {
      const std::string_view p = ctx.builder.FreshName("v");
      return mk::ArrowExpr(t, {p}, mk::Id(t, p));
    }
    case 3:
      return mk::Object(t, {mk::Prop(t, "v", PredicateSampleNumber(ctx, cg))});
    case 4:
      *may_throw = true;
      return mk::New(t, mk::Id(t, "Number"), {PredicateSampleNumber(ctx, cg)});
    case 5:
      *may_throw = true;
      return mk::New(t, mk::Id(t, "String"), {PredicateSampleString(t, cg, r)});
    default:
      *may_throw = true;
      return mk::New(t, mk::Id(t, "Boolean"), {cg.Boolean()});
  }
}

Expression* PredicateSampleValue(GenContext& ctx, CodeGen& cg,
                                 ValueFamily family, bool allow_symbol,
                                 bool allow_wrappers, bool* may_throw) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  switch (family) {
    case ValueFamily::kNumbers:
      return PredicateSampleNumber(ctx, cg);
    case ValueFamily::kStrings:
      return PredicateSampleString(t, cg, r);
    case ValueFamily::kObjects:
      return PredicateSampleObject(ctx, cg, allow_wrappers, may_throw);
    case ValueFamily::kNumbersAndStrings:
      return r.Coin() ? PredicateSampleNumber(ctx, cg)
                      : PredicateSampleString(t, cg, r);
    case ValueFamily::kNumbersAndNullish:
      return r.Coin() ? PredicateSampleNumber(ctx, cg)
                      : PredicateNullish(t, cg, r);
    case ValueFamily::kPrimitives:
      switch (r.Index(allow_symbol ? 6 : 5)) {
        case 0:
          return PredicateSampleNumber(ctx, cg);
        case 1:
          return PredicateSampleString(t, cg, r);
        case 2:
          return cg.Boolean();
        case 3:
          return PredicateNullish(t, cg, r);
        case 4:
          *may_throw = true;
          return cg.BigInt();
        default:
          *may_throw = true;
          return mk::Call(t, mk::Id(t, "Symbol"), {});
      }
    case ValueFamily::kMixed:
    case ValueFamily::kCount:
      if (r.Index(4) == 0) {
        return PredicateSampleObject(ctx, cg, allow_wrappers, may_throw);
      }
      return PredicateSampleValue(ctx, cg, ValueFamily::kPrimitives,
                                  allow_symbol, allow_wrappers, may_throw);
  }
}

Expression* PredicateCallee(Tree* t, const ValuePredicateEntry& entry) {
  if (entry.object[0] == '\0') {
    return mk::Id(t, entry.name);
  }
  return mk::Member(t, mk::Id(t, entry.object), entry.name);
}

// Consumes a predicate or conversion result and updates `acc`.
Statement* ConsumePredicateResult(GenContext& ctx, CodeGen& cg,
                                  std::string_view acc, std::string_view result,
                                  bool returns_bool, int bit_index,
                                  bool* may_throw) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const double bit =
      static_cast<double>(1u << static_cast<unsigned>(bit_index));
  auto set_bit = [&]() -> Statement* {
    return mk::Block(t, {cg.Stmt(mk::Assign(t, mk::Id(t, acc), mk::Num(t, bit),
                                            AssignOp::kBitOrAssign))});
  };
  if (!returns_bool) {
    switch (r.Index(6)) {
      case 0:
        return mk::If(t,
                      mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, result),
                                 mk::Num(t, 0.0)),
                      set_bit(), nullptr);
      case 1:
        *may_throw = true;
        return mk::If(t,
                      mk::Binary(t, BinaryOp::kGreaterThan, mk::Id(t, result),
                                 mk::Num(t, 0.0)),
                      set_bit(), nullptr);
      case 2:
        return mk::If(t,
                      mk::Binary(t, BinaryOp::kStrictNotEq, mk::Id(t, result),
                                 mk::Id(t, result)),
                      set_bit(), nullptr);
      case 3:
        *may_throw = true;
        return cg.Stmt(mk::Assign(
            t, mk::Id(t, acc),
            mk::Binary(t, BinaryOp::kBitOr, mk::Id(t, result), mk::Num(t, 0.0)),
            AssignOp::kAddAssign));
      case 4:
        return mk::If(t, mk::Id(t, result), set_bit(), nullptr);
      default:
        return cg.Stmt(mk::Id(t, result));
    }
  }
  switch (r.Index(8)) {
    case 0:
      return mk::If(t, mk::Id(t, result), set_bit(), nullptr);
    case 1:
      return mk::If(t, mk::Unary(t, UnaryOp::kNot, mk::Id(t, result)),
                    set_bit(), nullptr);
    case 2:
      return mk::If(t,
                    mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, result),
                               mk::Bool(t, true)),
                    set_bit(), nullptr);
    case 3:
      return mk::If(t,
                    mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, result),
                               mk::Bool(t, false)),
                    set_bit(), nullptr);
    case 4:
      return mk::If(t,
                    mk::Binary(t, BinaryOp::kStrictNotEq, mk::Id(t, result),
                               mk::Bool(t, true)),
                    set_bit(), nullptr);
    case 5:
      return cg.Stmt(mk::Assign(
          t, mk::Id(t, acc),
          mk::Cond(t, mk::Id(t, result), mk::Num(t, bit), mk::Num(t, 0.0)),
          AssignOp::kAddAssign));
    case 6: {
      const LogicalOp op = r.Coin() ? LogicalOp::kAnd : LogicalOp::kOr;
      Expression* other = mk::Bool(t, r.Coin());
      return mk::If(t, mk::Logical(t, op, mk::Id(t, result), other), set_bit(),
                    nullptr);
    }
    default:
      return cg.Stmt(mk::Assign(t, mk::Id(t, acc), mk::Id(t, result),
                                AssignOp::kAddAssign));
  }
}

// Writes checks that apply standard ECMA-262 predicates, conversions, and
// type guards to varied values and consume the results.
GEN(ValuePredicates) {
  if (ctx.in_dynamic) {
    return false;
  }
  std::vector<ValuePredicateEntry> available;
  for (const ValuePredicateEntry& entry : kValuePredicates) {
    const std::string_view root =
        entry.object[0] == '\0' ? entry.name : entry.object;
    if (cg.ImplicitGlobalAllowed(root)) {
      available.push_back(entry);
    }
  }
  if (cg.ImplicitGlobalAllowed("Math")) {
    for (const MathFunction& mf : kMathFunctions) {
      if (mf.min_args <= 1 && mf.max_args >= 1 &&
          std::string_view(mf.name) != "sumPrecise") {
        available.push_back({"Math", mf.name, true, false});
      }
    }
  }
  if (available.empty()) {
    return false;
  }
  const bool allow_object = cg.ImplicitGlobalAllowed("Object");
  const bool allow_array = cg.ImplicitGlobalAllowed("Array");
  const bool allow_symbol = cg.ImplicitGlobalAllowed("Symbol");
  const bool allow_wrappers = cg.ImplicitGlobalAllowed("Number") &&
                              cg.ImplicitGlobalAllowed("String") &&
                              cg.ImplicitGlobalAllowed("Boolean");

  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const auto family = static_cast<ValueFamily>(
      r.Index(static_cast<size_t>(ValueFamily::kCount)));
  const bool in_function = r.Chance(kValuePredicatesFunctionChance());
  const bool loop_body =
      in_function && r.Chance(kValuePredicatesLoopBodyChance());
  bool may_throw = family != ValueFamily::kNumbers;

  const int min_vals = kValuePredicatesMinValues.AsInt();
  const int max_vals = std::max(min_vals, kValuePredicatesMaxValues.AsInt());
  const int count = static_cast<int>(r.Range(min_vals, max_vals));
  std::vector<Expression*> elements;
  elements.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; i++) {
    if (r.Chance(kValuePredicatesHoleChance())) {
      elements.push_back(nullptr);
      continue;
    }
    if (r.Chance(kValuePredicatesReuseVisibleChance())) {
      if (Identifier* vis = cg.Variable(JsType::kUnknown);
          vis != nullptr && vis->name != "arguments") {
        elements.push_back(vis);
        may_throw = true;
        continue;
      }
    }
    elements.push_back(PredicateSampleValue(ctx, cg, family, allow_symbol,
                                            allow_wrappers, &may_throw));
  }
  const std::string_view values_name = ctx.builder.FreshName("vs");
  Push(out, mk::Const(t, values_name, mk::Array(t, std::move(elements))));

  const std::string_view x_name = ctx.builder.FreshName("x");
  const std::string_view acc_name = ctx.builder.FreshName("acc");
  const int checks = static_cast<int>(
      r.Range(1, std::max(1, kValuePredicatesMaxChecks.AsInt())));
  Statements check_stmts;
  for (int i = 0; i < checks; i++) {
    Statements single;
    const std::string_view res_name = ctx.builder.FreshName("r");
    bool returns_bool = true;
    const size_t extra = (allow_object ? 1u : 0u) + 3u;
    const size_t kind = r.Index(available.size() + extra);
    if (kind < available.size()) {
      const ValuePredicateEntry& entry = available[kind];
      returns_bool = entry.returns_bool;
      if (entry.can_throw) {
        may_throw = true;
      }
      single.push_back(mk::Const(
          t, res_name,
          mk::Call(t, PredicateCallee(t, entry), {mk::Id(t, x_name)})));
    } else if (allow_object && kind == available.size()) {
      Expression* other = PredicateSampleValue(ctx, cg, family, allow_symbol,
                                               allow_wrappers, &may_throw);
      single.push_back(mk::Const(t, res_name,
                                 mk::CallMethod(t, mk::Id(t, "Object"), "is",
                                                {mk::Id(t, x_name), other})));
    } else {
      const size_t rel = kind - available.size() - (allow_object ? 1u : 0u);
      if (rel == 0) {
        const BinaryOp op = CodeGen::RandomComparisonOp(r);
        Expression* other = PredicateSampleValue(ctx, cg, family, allow_symbol,
                                                 allow_wrappers, &may_throw);
        if (op != BinaryOp::kStrictEq && op != BinaryOp::kStrictNotEq) {
          may_throw = true;
        }
        single.push_back(mk::Const(
            t, res_name, mk::Binary(t, op, mk::Id(t, x_name), other)));
      } else if (rel == 1) {
        const UnaryOp op = r.Pick(
            {UnaryOp::kPlus, UnaryOp::kMinus, UnaryOp::kBitNot, UnaryOp::kNot});
        returns_bool = op == UnaryOp::kNot;
        if (!returns_bool) {
          may_throw = true;
        }
        single.push_back(
            mk::Const(t, res_name, mk::Unary(t, op, mk::Id(t, x_name))));
      } else {
        const std::string_view tag =
            kTypeofTags[r.Index(std::size(kTypeofTags))];
        single.push_back(mk::Const(
            t, res_name,
            mk::Binary(t, BinaryOp::kStrictEq,
                       mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, x_name)),
                       mk::Str(t, tag))));
      }
    }
    single.push_back(ConsumePredicateResult(ctx, cg, acc_name, res_name,
                                            returns_bool, i % 30, &may_throw));
    if (r.Chance(kValuePredicatesGuardChance())) {
      const bool negate = r.Chance(kValuePredicatesNegateGuardChance());
      Expression* cond = nullptr;
      if (allow_array && r.Index(std::size(kTypeofTags) + 1) == 0) {
        cond = mk::CallMethod(t, mk::Id(t, "Array"), "isArray",
                              {mk::Id(t, x_name)});
        if (negate) {
          cond = mk::Unary(t, UnaryOp::kNot, cond);
        }
      } else {
        const std::string_view tag =
            kTypeofTags[r.Index(std::size(kTypeofTags))];
        cond = mk::Binary(
            t, negate ? BinaryOp::kStrictNotEq : BinaryOp::kStrictEq,
            mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, x_name)), mk::Str(t, tag));
      }
      check_stmts.push_back(
          mk::If(t, cond, mk::Block(t, std::move(single)), nullptr));
    } else {
      for (Statement* stmt : single) {
        check_stmts.push_back(stmt);
      }
    }
  }

  if (!in_function) {
    Push(out, mk::Let(t, acc_name, mk::Num(t, 0.0)));
    const std::string_view idx = ctx.builder.FreshName("i");
    Statements inner;
    inner.push_back(mk::Const(
        t, x_name, mk::Index(t, mk::Id(t, values_name), mk::Id(t, idx))));
    for (Statement* stmt : check_stmts) {
      inner.push_back(stmt);
    }
    Statement* loop =
        mk::CountedLoop(t, idx, mk::Member(t, mk::Id(t, values_name), "length"),
                        mk::Block(t, std::move(inner)));
    Push(out, may_throw ? Guarded(ctx, loop) : loop);
    ctx.Declare(values_name, JsType::kArray, /*is_constant=*/true);
    ctx.Declare(acc_name, JsType::kNumber);
    return true;
  }

  const std::string_view fn_name = ctx.builder.FreshName("f");
  std::vector<std::string_view> params;
  std::vector<JsType> param_types;
  Statements body;
  body.push_back(mk::Let(t, acc_name, mk::Num(t, 0.0)));
  if (loop_body) {
    // Keep the loop free of `try` blocks so the compiler optimizes the loop.
    const std::string_view idx = ctx.builder.FreshName("i");
    Statements inner;
    inner.push_back(mk::Const(
        t, x_name, mk::Index(t, mk::Id(t, values_name), mk::Id(t, idx))));
    for (Statement* stmt : check_stmts) {
      inner.push_back(stmt);
    }
    body.push_back(
        mk::CountedLoop(t, idx, mk::Member(t, mk::Id(t, values_name), "length"),
                        mk::Block(t, std::move(inner))));
  } else {
    const std::string_view item_param = ctx.builder.FreshName("a");
    params.push_back(item_param);
    param_types.push_back(JsType::kUnknown);
    body.push_back(mk::Const(t, x_name, mk::Id(t, item_param)));
    for (Statement* stmt : check_stmts) {
      body.push_back(stmt);
    }
  }
  body.push_back(mk::Return(t, mk::Id(t, acc_name)));
  Push(out, mk::FunctionDecl(t, fn_name, params, std::move(body)));
  if (ctx.natives) {
    Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                                 {mk::Id(t, fn_name)})));
  }

  auto emit_pass = [&]() {
    if (loop_body) {
      Statement* call = cg.Stmt(mk::Call(t, mk::Id(t, fn_name), {}));
      Push(out, may_throw ? Guarded(ctx, call) : call);
      return;
    }
    const std::string_view idx = ctx.builder.FreshName("i");
    Statement* call = cg.Stmt(
        mk::Call(t, mk::Id(t, fn_name),
                 {mk::Index(t, mk::Id(t, values_name), mk::Id(t, idx))}));
    Push(out, mk::CountedLoop(
                  t, idx, mk::Member(t, mk::Id(t, values_name), "length"),
                  mk::Block(t, {may_throw ? Guarded(ctx, call) : call})));
  };

  const int rounds = std::max(1, kValuePredicatesWarmupRounds.AsInt());
  for (int i = 0; i < rounds; i++) {
    emit_pass();
  }
  if (ctx.natives) {
    Push(out, cg.Stmt(mk::Native(t,
                                 r.Chance(kValuePredicatesTurbofanChance())
                                     ? "OptimizeFunctionOnNextCall"
                                     : "OptimizeMaglevOnNextCall",
                                 {mk::Id(t, fn_name)})));
  }
  emit_pass();

  // Declares the generated bindings only after the function body finishes.
  ctx.Declare(values_name, JsType::kArray, /*is_constant=*/true);
  ctx.Declare(fn_name, JsType::kFunction);
  ctx.builder.RecordInfo(fn_name).parameters = std::move(param_types);
  return true;
}

// --- SharedPropertyFeedback ----------------------------------------------

REDLINE_TUNABLE(kSharedPropMinObjects,
                "generators.SharedPropertyFeedback.min_objects", 5, 2, 32,
                "fewest warmup objects");
REDLINE_TUNABLE(kSharedPropMaxObjects,
                "generators.SharedPropertyFeedback.max_objects", 8, 2, 32,
                "most warmup objects");
REDLINE_TUNABLE(kSharedPropLoadChance,
                "generators.SharedPropertyFeedback.load_chance", 0.6, 0, 1,
                "probability of a property load rather than a store");
REDLINE_TUNABLE(kSharedPropUniformValueChance,
                "generators.SharedPropertyFeedback.uniform_value_chance", 0.75,
                0, 1,
                "probability that all warmup objects store one value kind");
REDLINE_TUNABLE(kSharedPropPrefixFieldChance,
                "generators.SharedPropertyFeedback.prefix_field_chance", 0.5, 0,
                1,
                "probability of a distinct prefix property before the shared "
                "property");
REDLINE_TUNABLE(
    kSharedPropInlineHelperChance,
    "generators.SharedPropertyFeedback.inline_helper_chance", 0.7, 0, 1,
    "probability of an inlined helper called twice from one caller");
REDLINE_TUNABLE(kSharedPropGuardSecondChance,
                "generators.SharedPropertyFeedback.guard_second_chance", 0.7, 0,
                1, "probability that warmup skips the contrasting receiver");
REDLINE_TUNABLE(kSharedPropTurbofanChance,
                "generators.SharedPropertyFeedback.turbofan_chance", 0.7, 0, 1,
                "probability of requesting TurboFan instead of Maglev");
REDLINE_TUNABLE(kSharedPropFallbackWarmup,
                "generators.SharedPropertyFeedback.fallback_warmup", 20, 1, 256,
                "warmup rounds when native syntax is off");
REDLINE_TUNABLE(kSharedPropMinInt, "generators.SharedPropertyFeedback.min_int",
                -100, -10000, 10000, "smallest Smi property value");
REDLINE_TUNABLE(kSharedPropMaxInt, "generators.SharedPropertyFeedback.max_int",
                1000, -10000, 10000, "largest Smi property value");

Expression* SharedPropertyValue(GenContext& ctx, CodeGen& cg, int kind) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  switch (kind) {
    case 0: {
      const int lo = kSharedPropMinInt.AsInt();
      const int hi = std::max(lo, kSharedPropMaxInt.AsInt());
      return mk::Num(t, static_cast<double>(r.Range(lo, hi)));
    }
    case 1:
      return DoubleLiteral(cg);
    case 2:
      return cg.String();
    case 3:
      return mk::Object(t, {});
    default:
      return cg.Value(JsType::kUnknown, 1);
  }
}

Expression* ContrastingReceiver(GenContext& ctx, CodeGen& cg, Statements* out) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  switch (r.Index(10)) {
    case 0: {
      std::string_view fn = ctx.builder.FreshName("r");
      Push(out, mk::FunctionDecl(t, fn, {}, {}));
      ctx.Declare(fn, JsType::kFunction);
      return mk::Id(t, fn);
    }
    case 1: {
      std::string_view cls = ctx.builder.FreshName("R");
      Push(out, mk::ClassDecl(t, cls, nullptr, {}));
      ctx.Declare(cls, JsType::kClass);
      return mk::Id(t, cls);
    }
    case 2:
      return mk::Array(t, {cg.Integer(), cg.Integer()});
    case 3:
      return cg.String();
    case 4:
      return mk::New(t, mk::Id(t, "Proxy"),
                     {mk::Object(t, {}), mk::Object(t, {})});
    case 5:
      return mk::New(t, mk::Id(t, "Map"), {});
    case 6:
      return mk::CallMethod(t, mk::Id(t, "Object"), "create", {mk::Null(t)});
    case 7:
      return mk::Object(t, {});
    case 8:
      return mk::New(t, mk::Id(t, "Date"), {mk::Num(t, 0)});
    default:
      return cg.Integer();
  }
}

// Warms one property access on distinct maps with one shared property offset.
// It pairs it with a contrasting receiver through a helper or reassignment.
GEN(SharedPropertyFeedback) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const int min_objs = kSharedPropMinObjects.AsInt();
  const int total = static_cast<int>(
      r.Range(min_objs, std::max(min_objs, kSharedPropMaxObjects.AsInt())));
  const std::string_view common = PlainName(cg);
  const bool load = r.Chance(kSharedPropLoadChance());
  const int value_kind = r.Chance(kSharedPropUniformValueChance())
                             ? static_cast<int>(r.Index(4))
                             : 4;
  const bool with_prefix = r.Chance(kSharedPropPrefixFieldChance());
  const bool inline_helper = r.Chance(kSharedPropInlineHelperChance());
  const bool guard_second = r.Chance(kSharedPropGuardSecondChance());

  std::vector<std::string_view> objs;
  objs.reserve(static_cast<size_t>(total));
  for (int i = 0; i < total; ++i) {
    std::string_view obj = ctx.builder.FreshName("o");
    if (with_prefix) {
      std::string_view prefix = ctx.builder.FreshName("p");
      Push(out, mk::Const(t, obj,
                          mk::Object(t, {mk::Prop(t, prefix, cg.Integer())})));
      Push(out, cg.Stmt(mk::Assign(t, mk::Member(t, mk::Id(t, obj), common),
                                   SharedPropertyValue(ctx, cg, value_kind))));
    } else {
      Push(out, mk::Const(t, obj,
                          mk::Object(t, {mk::Prop(t, common,
                                                  SharedPropertyValue(
                                                      ctx, cg, value_kind))})));
    }
    std::string_view suffix = ctx.builder.FreshName("q");
    Push(out, cg.Stmt(mk::Assign(t, mk::Member(t, mk::Id(t, obj), suffix),
                                 mk::Num(t, static_cast<double>(i)))));
    ctx.Declare(obj, JsType::kObject, true);
    objs.push_back(obj);
  }

  Expression* other_expr = ContrastingReceiver(ctx, cg, out);
  std::string_view other = ctx.builder.FreshName("alt");
  Push(out, mk::Const(t, other, other_expr));
  ctx.Declare(other, JsType::kUnknown, true);

  auto access = [&](GenContext& vctx, CodeGen& vcg,
                    std::string_view recv) -> Expression* {
    Expression* mem = mk::Member(t, mk::Id(t, recv), common);
    if (load) {
      return mem;
    }
    return mk::Assign(t, mem, SharedPropertyValue(vctx, vcg, value_kind));
  };

  GenContext fn_ctx = ctx.Nested(true, false, false, false);
  CodeGen fn_cg(fn_ctx);
  std::string_view helper;
  std::string_view caller = ctx.builder.FreshName("f");
  if (inline_helper) {
    helper = ctx.builder.FreshName("ld");
    std::string_view hp = ctx.builder.FreshName("o");
    std::string_view hs = ctx.builder.FreshName("s");
    Statements hbody = {
        mk::If(t, mk::Id(t, hs), mk::Return(t, mk::Num(t, 0))),
        mk::Return(t, access(fn_ctx, fn_cg, hp)),
    };
    Push(out, mk::FunctionDecl(t, helper, {hp, hs}, std::move(hbody)));
    ctx.Declare(helper, JsType::kFunction);

    std::string_view cp = ctx.builder.FreshName("o");
    std::string_view cs = ctx.builder.FreshName("s");
    Expression* first =
        mk::Call(t, mk::Id(t, helper), {mk::Id(t, cp), mk::Bool(t, false)});
    Expression* second =
        mk::Call(t, mk::Id(t, helper), {mk::Id(t, other), mk::Id(t, cs)});
    Statements cbody = {mk::Return(t, mk::Array(t, {first, second}))};
    Push(out, mk::FunctionDecl(t, caller, {cp, cs}, std::move(cbody)));
  } else {
    std::string_view cp = ctx.builder.FreshName("o");
    std::string_view cs = ctx.builder.FreshName("s");
    std::string_view res = ctx.builder.FreshName("v");
    Statements cbody = {
        mk::Let(t, res, access(fn_ctx, fn_cg, cp)),
        mk::If(t, mk::Id(t, cs), mk::Return(t, mk::Id(t, res))),
        mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cp), mk::Id(t, other))),
        mk::Return(t, access(fn_ctx, fn_cg, cp)),
    };
    Push(out, mk::FunctionDecl(t, caller, {cp, cs}, std::move(cbody)));
  }
  ctx.Declare(caller, JsType::kFunction);

  auto guarded_call = [&](std::string_view arg, bool skip) -> Statement* {
    Expression* call =
        mk::Call(t, mk::Id(t, caller), {mk::Id(t, arg), mk::Bool(t, skip)});
    return mk::Try(t, {mk::ExprStmt(t, call)}, ctx.builder.FreshName("e"), {});
  };

  std::vector<Expression*> elems;
  elems.reserve(objs.size());
  for (std::string_view obj : objs) {
    elems.push_back(mk::Id(t, obj));
  }
  std::string_view arr = ctx.builder.FreshName("vs");
  Push(out, mk::Const(t, arr, mk::Array(t, std::move(elems))));
  ctx.Declare(arr, JsType::kArray, true);

  if (ctx.natives) {
    if (!helper.empty()) {
      Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                                   {mk::Id(t, helper)})));
    }
    Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                                 {mk::Id(t, caller)})));
    std::string_view x = ctx.builder.FreshName("x");
    Push(out, mk::ForOf(t, VariableKind::kConst, x, mk::Id(t, arr),
                        mk::Block(t, {guarded_call(x, guard_second)})));
    const char* tier = r.Chance(kSharedPropTurbofanChance())
                           ? "OptimizeFunctionOnNextCall"
                           : "OptimizeMaglevOnNextCall";
    Push(out, cg.Stmt(mk::Native(t, tier, {mk::Id(t, caller)})));
  } else {
    std::string_view x = ctx.builder.FreshName("x");
    Statement* inner = mk::ForOf(t, VariableKind::kConst, x, mk::Id(t, arr),
                                 mk::Block(t, {guarded_call(x, guard_second)}));
    std::string_view i = ctx.builder.FreshName("i");
    Push(out,
         mk::CountedLoop(
             t, i,
             mk::Num(t, static_cast<double>(kSharedPropFallbackWarmup.AsInt())),
             mk::Block(t, {inner})));
  }
  Push(out, guarded_call(objs.front(), true));
  Push(out, guarded_call(objs.front(), false));
  return true;
}

// --- LoopDeoptValues -----------------------------------------------------

REDLINE_TUNABLE(kLoopDeoptMinInit, "generators.LoopDeoptValues.min_init", -8,
                -64, 64, "smallest initial numeric value");
REDLINE_TUNABLE(kLoopDeoptMaxInit, "generators.LoopDeoptValues.max_init", 8,
                -64, 64, "largest initial numeric value");
REDLINE_TUNABLE(kLoopDeoptMinStart, "generators.LoopDeoptValues.min_start", -3,
                -32, 32, "smallest loop start value");
REDLINE_TUNABLE(kLoopDeoptMaxStart, "generators.LoopDeoptValues.max_start", 5,
                -32, 32, "largest loop start value");
REDLINE_TUNABLE(kLoopDeoptMinIters, "generators.LoopDeoptValues.min_iters", 3,
                1, 64, "fewest loop iterations");
REDLINE_TUNABLE(kLoopDeoptMaxIters, "generators.LoopDeoptValues.max_iters", 8,
                1, 64, "most loop iterations");
REDLINE_TUNABLE(kLoopDeoptMaxOperand, "generators.LoopDeoptValues.max_operand",
                4, 1, 32, "largest right operand for the numeric operation");
REDLINE_TUNABLE(kLoopDeoptTurbofanChance,
                "generators.LoopDeoptValues.turbofan_chance", 0.7, 0, 1,
                "probability of requesting TurboFan instead of Maglev");
REDLINE_TUNABLE(kLoopDeoptFallbackWarmup,
                "generators.LoopDeoptValues.fallback_warmup", 20, 1, 256,
                "warmup calls when native syntax is off");

// Builds a short counted loop inside an optimized function. It combines the
// loop counter with an outer value with logical and numeric operators. It
// writes the result into a sink before an allocation or deoptimization point.
GEN(LoopDeoptValues) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const int min_init = kLoopDeoptMinInit.AsInt();
  const int64_t init_val =
      r.Range(min_init, std::max(min_init, kLoopDeoptMaxInit.AsInt()));
  const int min_start = kLoopDeoptMinStart.AsInt();
  const int max_start = std::max(min_start, kLoopDeoptMaxStart.AsInt());
  const int64_t start = r.Range(min_start, max_start);
  const int min_iters = kLoopDeoptMinIters.AsInt();
  const int max_iters = std::max(min_iters, kLoopDeoptMaxIters.AsInt());
  const int64_t end = start + r.Range(min_iters, max_iters);
  const int64_t rhs_val = r.Range(1, std::max(1, kLoopDeoptMaxOperand.AsInt()));

  std::string_view ext = ctx.builder.FreshName("x");
  bool use_param = false;
  bool use_ts_const = false;
  switch (r.Index(5)) {
    case 0:
      Push(out, mk::Let(t, ext, mk::Num(t, static_cast<double>(init_val))));
      Push(out, cg.Stmt(mk::Update(
                    t, r.Coin() ? UpdateOp::kIncrement : UpdateOp::kDecrement,
                    false, mk::Id(t, ext))));
      ctx.Declare(ext, JsType::kNumber);
      break;
    case 1:
      Push(out, mk::Const(t, ext, mk::Num(t, static_cast<double>(init_val))));
      ctx.Declare(ext, JsType::kNumber, true);
      break;
    case 2:
      use_param = true;
      break;
    case 3:
      Push(out, mk::Const(t, ext, cg.Number()));
      ctx.Declare(ext, JsType::kNumber, true);
      break;
    default:
      if (ctx.natives) {
        use_ts_const = true;
      } else {
        Push(out, mk::Let(t, ext, mk::Num(t, static_cast<double>(init_val))));
        Push(out, cg.Stmt(mk::Update(t, UpdateOp::kIncrement, false,
                                     mk::Id(t, ext))));
        ctx.Declare(ext, JsType::kNumber);
      }
      break;
  }

  std::string_view fn = ctx.builder.FreshName("f");
  std::string_view idx = ctx.builder.FreshName("i");
  std::string_view mid = ctx.builder.FreshName("t");
  std::string_view val = ctx.builder.FreshName("v");
  std::string_view acc = ctx.builder.FreshName("acc");
  std::string_view key = PlainName(cg);

  const bool swap_ops = r.Coin();
  const std::string_view lhs = swap_ops ? ext : idx;
  const std::string_view rhs = swap_ops ? idx : ext;
  Expression* combined = nullptr;
  switch (r.Index(4)) {
    case 0:
      combined =
          mk::Logical(t, LogicalOp::kAnd, mk::Id(t, lhs), mk::Id(t, rhs));
      break;
    case 1:
      combined = mk::Logical(t, LogicalOp::kOr, mk::Id(t, lhs), mk::Id(t, rhs));
      break;
    case 2:
      combined =
          mk::Logical(t, LogicalOp::kNullish, mk::Id(t, lhs), mk::Id(t, rhs));
      break;
    default:
      combined = mk::Cond(t, mk::Id(t, lhs), mk::Id(t, rhs), mk::Id(t, lhs));
      break;
  }

  static constexpr BinaryOp kOps[] = {
      BinaryOp::kAdd,       BinaryOp::kSub,        BinaryOp::kMul,
      BinaryOp::kBitOr,     BinaryOp::kBitAnd,     BinaryOp::kBitXor,
      BinaryOp::kShiftLeft, BinaryOp::kShiftRight, BinaryOp::kShiftRightLogical,
  };
  const BinaryOp op = kOps[r.Index(std::size(kOps))];

  Statements loop_body;
  loop_body.push_back(mk::Const(t, mid, combined));
  loop_body.push_back(
      mk::Const(t, val,
                mk::Binary(t, op, mk::Id(t, mid),
                           mk::Num(t, static_cast<double>(rhs_val)))));

  const size_t sink_kind = r.Index(4);
  if (sink_kind == 0) {
    std::string_view sink = ctx.builder.FreshName("s");
    loop_body.push_back(
        mk::Const(t, sink, mk::Object(t, {mk::Prop(t, key, mk::Id(t, val))})));
  } else if (sink_kind == 1) {
    std::string_view sink = ctx.builder.FreshName("s");
    loop_body.push_back(mk::Const(t, sink, mk::Array(t, {mk::Id(t, val)})));
  } else if (sink_kind == 2) {
    std::string_view sink = ctx.builder.FreshName("s");
    loop_body.push_back(mk::Const(t, sink, mk::Object(t, {})));
    loop_body.push_back(mk::ExprStmt(
        t, mk::Assign(t, mk::Member(t, mk::Id(t, sink), key), mk::Id(t, val))));
  } else {
    loop_body.push_back(
        mk::ExprStmt(t, mk::Assign(t, mk::Id(t, acc), mk::Id(t, val))));
  }

  switch (r.Index(5)) {
    case 0:
      loop_body.push_back(
          mk::FunctionDecl(t, ctx.builder.FreshName("g"), {}, {}));
      break;
    case 1:
      loop_body.push_back(
          mk::Const(t, ctx.builder.FreshName("g"), mk::Arrow(t, {}, {})));
      break;
    case 2:
      loop_body.push_back(mk::Const(t, ctx.builder.FreshName("u"),
                                    mk::Array(t, {mk::Id(t, idx)})));
      break;
    case 3:
      loop_body.push_back(
          mk::Const(t, ctx.builder.FreshName("u"),
                    mk::Object(t, {mk::Prop(t, key, mk::Id(t, idx))})));
      break;
    default:
      if (ctx.natives) {
        loop_body.push_back(
            mk::ExprStmt(t, mk::Native(t, "DeoptimizeNow", {})));
      } else {
        loop_body.push_back(
            mk::FunctionDecl(t, ctx.builder.FreshName("g"), {}, {}));
      }
      break;
  }

  Statement* loop =
      mk::For(t, mk::Let(t, idx, mk::Num(t, static_cast<double>(start))),
              mk::Binary(t, BinaryOp::kLessThan, mk::Id(t, idx),
                         mk::Num(t, static_cast<double>(end))),
              mk::Update(t, UpdateOp::kIncrement, false, mk::Id(t, idx)),
              mk::Block(t, std::move(loop_body)));

  Statements fbody;
  if (use_ts_const) {
    fbody.push_back(
        mk::Const(t, ext,
                  mk::Native(t, "TurboshaftInt32Constant",
                             {mk::Num(t, static_cast<double>(init_val))})));
  }
  if (sink_kind == 3) {
    fbody.push_back(mk::Let(t, acc, mk::Num(t, 0)));
  }
  fbody.push_back(loop);
  fbody.push_back(mk::Return(t, mk::Id(t, sink_kind == 3 ? acc : ext)));

  std::vector<std::string_view> params;
  if (use_param) {
    params.push_back(ext);
  }
  Push(out, mk::FunctionDecl(t, fn, params, std::move(fbody)));
  ctx.Declare(fn, JsType::kFunction);

  auto make_call = [&]() -> Statement* {
    std::vector<Expression*> args;
    if (use_param) {
      args.push_back(mk::Num(t, static_cast<double>(init_val)));
    }
    return mk::Try(
        t, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn), std::move(args)))},
        ctx.builder.FreshName("e"), {});
  };

  if (ctx.natives) {
    Push(out, cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                                 {mk::Id(t, fn)})));
    Push(out, make_call());
    const char* tier = r.Chance(kLoopDeoptTurbofanChance())
                           ? "OptimizeFunctionOnNextCall"
                           : "OptimizeMaglevOnNextCall";
    Push(out, cg.Stmt(mk::Native(t, tier, {mk::Id(t, fn)})));
    Push(out, make_call());
  } else {
    std::string_view w = ctx.builder.FreshName("w");
    Push(out,
         mk::CountedLoop(
             t, w,
             mk::Num(t, static_cast<double>(kLoopDeoptFallbackWarmup.AsInt())),
             mk::Block(t, {make_call()})));
  }
  return true;
}

// --- IndirectCallDispatch ------------------------------------------------

REDLINE_TUNABLE(kIndirectCallVisibleTargetChance,
                "generators.IndirectCallDispatch.visible_target_chance", 0.25,
                0, 1,
                "probability that a target is a visible function variable");
REDLINE_TUNABLE(kIndirectCallBuiltinTargetChance,
                "generators.IndirectCallDispatch.builtin_target_chance", 0.6, 0,
                1, "probability that the first target is a builtin function");
REDLINE_TUNABLE(
    kIndirectCallProtoTargetChance,
    "generators.IndirectCallDispatch.proto_target_chance", 0.5, 0, 1,
    "probability that the wrapper passes a Function.prototype method");
REDLINE_TUNABLE(
    kIndirectCallShadowChance, "generators.IndirectCallDispatch.shadow_chance",
    0.5, 0, 1, "probability that the generator shadows a method on the target");
REDLINE_TUNABLE(kIndirectCallGuardCallChance,
                "generators.IndirectCallDispatch.guard_call_chance", 0.85, 0, 1,
                "probability that the reflective call is in a try block");
REDLINE_TUNABLE(kIndirectCallReflectChance,
                "generators.IndirectCallDispatch.reflect_chance", 0.15, 0, 1,
                "probability of Reflect.apply instead of a method call");
REDLINE_TUNABLE(kIndirectCallMaxForwardArgs,
                "generators.IndirectCallDispatch.max_forward_args", 2, 0, 4,
                "most extra arguments forwarded through the reflective call");
REDLINE_TUNABLE(kIndirectCallInnerLoopChance,
                "generators.IndirectCallDispatch.inner_loop_chance", 0.5, 0, 1,
                "probability of a nested counted loop before the call");
REDLINE_TUNABLE(kIndirectCallInnerBodyChance,
                "generators.IndirectCallDispatch.inner_body_chance", 0.5, 0, 1,
                "probability that the nested loop runs generated statements");
REDLINE_TUNABLE(kIndirectCallMaxInnerStatements,
                "generators.IndirectCallDispatch.max_inner_statements", 2, 1, 4,
                "most generated statements inside the nested loop");
REDLINE_TUNABLE(kIndirectCallMaxLoopLimit,
                "generators.IndirectCallDispatch.max_loop_limit", 4, 1, 16,
                "largest iteration bound of the outer loop");
REDLINE_TUNABLE(kIndirectCallMaxInnerBound,
                "generators.IndirectCallDispatch.max_inner_bound", 3, 1, 8,
                "largest iteration bound of the inner loop");
REDLINE_TUNABLE(kIndirectCallReassignChance,
                "generators.IndirectCallDispatch.reassign_chance", 0.6, 0, 1,
                "probability that the loop updates the carried value");
REDLINE_TUNABLE(kIndirectCallCondTrueChance,
                "generators.IndirectCallDispatch.cond_true_chance", 0.7, 0, 1,
                "probability that the wrapper passes true as the condition");
REDLINE_TUNABLE(kIndirectCallMaxWarmup,
                "generators.IndirectCallDispatch.max_warmup", 3, 0, 16,
                "most extra warm-up calls before optimization");
REDLINE_TUNABLE(kIndirectCallMaxPostCalls,
                "generators.IndirectCallDispatch.max_post_calls", 2, 1, 8,
                "most calls of the wrapper after optimization");
REDLINE_TUNABLE(kIndirectCallTurbofanChance,
                "generators.IndirectCallDispatch.turbofan_chance", 0.5, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");
REDLINE_TUNABLE(kIndirectCallApplyArgsChance,
                "generators.IndirectCallDispatch.apply_args_chance", 0.5, 0, 1,
                "probability that an apply call passes an argument array");

// Builds a `Function.prototype.<method>` expression.
Expression* FunctionProtoMethod(Tree* t, std::string_view method) {
  return mk::Member(t, mk::Member(t, mk::Id(t, "Function"), "prototype"),
                    method);
}

// Holds an initial value and a second value for reassignment.
struct ValuePair {
  Expression* first;
  Expression* second;
};

ValuePair GeneralValuePair(CodeGen& cg, Random& r, Tree* t, int kind) {
  switch (kind) {
    case 0: {
      const bool b = r.Coin();
      return {mk::Bool(t, b), mk::Bool(t, !b)};
    }
    case 1:
      return {cg.Integer(), cg.Integer()};
    case 2:
      return {cg.String(), cg.String()};
    case 3:
      return {mk::Array(t, {cg.Integer(), cg.Integer()}), mk::Array(t, {})};
    case 4:
      return {mk::Object(t, {mk::Prop(t, "a", cg.Integer())}),
              mk::Object(t, {})};
    case 5:
      return {mk::Null(t), mk::Undefined(t)};
    default:
      return {cg.Number(), cg.Integer()};
  }
}

// Picks a deterministic builtin function from `env`.
Expression* PickBuiltinCallable(GenContext& ctx, CodeGen& cg, Random& r,
                                Tree* t) {
  const int source = static_cast<int>(r.Index(3));
  if (source == 0) {
    std::vector<std::string_view> names;
    for (const BuiltinGlobal& g : ctx.env.globals()) {
      if (g.type == JsType::kFunction && !g.constructible && g.name != "eval" &&
          g.name != "Function" && g.name != "gc" && g.name != "print" &&
          g.name != "load" && g.name != "quit" &&
          g.name.find('.') == std::string_view::npos) {
        names.push_back(g.name);
      }
    }
    if (!names.empty()) {
      return mk::Id(t, r.Pick(names));
    }
  } else if (source == 1) {
    static const std::string_view kNamespaces[] = {"Math", "Number", "Object",
                                                   "Array"};
    std::string_view ns =
        kNamespaces[r.Index(sizeof(kNamespaces) / sizeof(kNamespaces[0]))];
    for (const BuiltinGlobal& g : ctx.env.globals()) {
      if (g.name == ns && !g.static_methods.empty()) {
        std::vector<std::string_view> methods;
        for (const BuiltinFunction& m : g.static_methods) {
          // Skip async and non-deterministic builtins.
          if ((ns == "Array" && m.name == "fromAsync") ||
              (ns == "Math" && m.name == "random")) {
            continue;
          }
          methods.push_back(m.name);
        }
        if (!methods.empty()) {
          return mk::Member(t, cg.GlobalPath(ns), r.Pick(methods));
        }
      }
    }
  } else {
    struct ProtoEntry {
      std::string_view ctor;
      JsType type;
    };
    static const ProtoEntry kProtos[] = {{"Array", JsType::kArray},
                                         {"String", JsType::kString},
                                         {"Number", JsType::kNumber}};
    const ProtoEntry& e =
        kProtos[r.Index(sizeof(kProtos) / sizeof(kProtos[0]))];
    const BuiltinType* bt = ctx.env.ForType(e.type);
    if (bt != nullptr && !bt->methods.empty()) {
      return mk::Member(t, mk::Member(t, mk::Id(t, e.ctor), "prototype"),
                        r.Pick(bt->methods).name);
    }
  }
  return mk::ArrowExpr(t, {}, cg.Integer());
}

// Exercises reflective `Function.prototype` and `Reflect.apply` dispatch with
// optional own-property shadowing on a target function, loop-carried values,
// and an optimized wrapper that specializes the callee.
GEN(IndirectCallDispatch) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);

  const bool use_reflect = r.Chance(kIndirectCallReflectChance());
  const std::string_view prop =
      use_reflect ? std::string_view() : r.Pick({"call", "apply", "bind", "m"});

  Expression* target_init = nullptr;
  if (r.Chance(kIndirectCallVisibleTargetChance())) {
    target_init = cg.Variable(JsType::kFunction);
  }
  if (target_init == nullptr) {
    target_init = r.Chance(kIndirectCallBuiltinTargetChance())
                      ? PickBuiltinCallable(ctx, cg, r, t)
                      : mk::ArrowExpr(t, {}, cg.Integer());
  }
  const std::string_view t0 = ctx.builder.FreshName("t");
  Push(out, mk::Const(t, t0, target_init));
  ctx.Declare(t0, JsType::kFunction, /*is_constant=*/true);

  const bool shadowed = !use_reflect && r.Chance(kIndirectCallShadowChance());
  if (shadowed) {
    Expression* repl = nullptr;
    switch (r.Index(4)) {
      case 0:
        repl = FunctionProtoMethod(t, "call");
        break;
      case 1:
        repl = FunctionProtoMethod(t, "apply");
        break;
      case 2:
        repl = FunctionProtoMethod(t, "bind");
        break;
      default:
        repl = mk::ArrowExpr(t, {}, cg.Integer());
        break;
    }
    Push(out,
         Guarded(ctx, mk::ExprStmt(
                          t, mk::Assign(t, mk::Member(t, mk::Id(t, t0), prop),
                                        repl))));
  }

  const std::string_view d_name = ctx.builder.FreshName("d");
  const std::string_view p_fn = ctx.builder.FreshName("fn");
  const std::string_view p_cond = ctx.builder.FreshName("c");
  const std::string_view p_stop = ctx.builder.FreshName("s");
  const std::string_view v_x = ctx.builder.FreshName("x");

  GenContext d_ctx = ctx.Nested(true, false, false, false);
  CodeGen d_cg(d_ctx);
  // Build forwarded arguments with `d_ctx` so `d0` does not inherit enclosing
  // method syntax. Do this before declaring `p_fn` to avoid self-forwarding.
  const int forward_count = r.SmallCount(kIndirectCallMaxForwardArgs.AsInt());
  std::vector<Expression*> fargs =
      forward_count > 0 ? d_cg.Arguments(forward_count, forward_count)
                        : std::vector<Expression*>{};
  d_ctx.Declare(p_fn, JsType::kFunction);
  d_ctx.Declare(p_cond, JsType::kBoolean);
  d_ctx.Declare(p_stop, JsType::kBoolean);
  d_ctx.Declare(v_x, JsType::kUnknown);

  ValuePair vp = GeneralValuePair(d_cg, r, t, static_cast<int>(r.Index(7)));
  Statements d_body;
  d_body.push_back(mk::Let(t, v_x, vp.first));

  Expression* invoke = nullptr;
  if (use_reflect) {
    invoke = mk::CallMethod(
        t, mk::Id(t, "Reflect"), "apply",
        {mk::Id(t, p_fn), mk::Id(t, v_x), mk::Array(t, std::move(fargs))});
  } else {
    std::vector<Expression*> args = {mk::Id(t, v_x)};
    if (prop == "apply") {
      if (forward_count > 0 || r.Chance(kIndirectCallApplyArgsChance())) {
        args.push_back(mk::Array(t, std::move(fargs)));
      }
    } else if (forward_count > 0) {
      args.insert(args.end(), fargs.begin(), fargs.end());
    }
    invoke = mk::CallMethod(t, mk::Id(t, p_fn), prop, std::move(args));
  }
  Statement* call_stmt = mk::ExprStmt(t, invoke);
  if (r.Chance(kIndirectCallGuardCallChance())) {
    call_stmt = Guarded(ctx, call_stmt);
  }

  const int loop_shape = static_cast<int>(r.Index(4));
  if (loop_shape == 0) {
    d_body.push_back(call_stmt);
  } else {
    const int limit =
        static_cast<int>(r.Range(1, kIndirectCallMaxLoopLimit.AsInt()));
    const std::string_view idx = ctx.builder.FreshName("i");
    Statements l_body;
    if (r.Chance(kIndirectCallInnerLoopChance())) {
      // A nested loop forces optimizing compilers to revisit outer loop-carried
      // type knowledge before the reflective call.
      const int inner_bound =
          static_cast<int>(r.Range(1, kIndirectCallMaxInnerBound.AsInt()));
      const std::string_view k_idx = ctx.builder.FreshName("k");
      Statements inner_stmts;
      if (d_ctx.depth < d_ctx.max_depth &&
          r.Chance(kIndirectCallInnerBodyChance())) {
        GenContext inner_ctx = d_ctx.Inner(true, false);
        inner_ctx.Declare(k_idx, JsType::kNumber, /*is_constant=*/true);
        CodeGen icg(inner_ctx);
        inner_stmts = icg.Body(
            inner_ctx,
            1 + r.SmallCount(kIndirectCallMaxInnerStatements.AsInt() - 1));
      } else {
        const std::string_view acc = ctx.builder.FreshName("acc");
        d_body.push_back(mk::Let(t, acc, mk::Num(t, 0)));
        inner_stmts.push_back(
            mk::ExprStmt(t, mk::Assign(t, mk::Id(t, acc), mk::Id(t, k_idx),
                                       AssignOp::kAddAssign)));
      }
      l_body.push_back(mk::CountedLoop(
          t, k_idx, mk::Num(t, static_cast<double>(inner_bound)),
          mk::Block(t, std::move(inner_stmts))));
    }
    l_body.push_back(call_stmt);
    Expression* break_cond = mk::Id(t, p_stop);
    if (loop_shape == 1) {
      d_body.push_back(mk::Let(t, idx, mk::Num(t, 0)));
      break_cond = mk::Logical(
          t, LogicalOp::kOr, mk::Id(t, p_stop),
          mk::Binary(t, BinaryOp::kGreaterThanEq,
                     mk::Update(t, UpdateOp::kIncrement, true, mk::Id(t, idx)),
                     mk::Num(t, static_cast<double>(limit))));
    }
    l_body.push_back(mk::If(t, break_cond, mk::Break(t)));
    if (r.Chance(kIndirectCallReassignChance())) {
      l_body.push_back(
          mk::ExprStmt(t, mk::Assign(t, mk::Id(t, v_x), vp.second)));
    }
    BlockStatement* block = mk::Block(t, std::move(l_body));
    if (loop_shape == 1) {
      d_body.push_back(mk::While(t, mk::Id(t, p_cond), block));
    } else if (loop_shape == 2) {
      d_body.push_back(mk::CountedLoop(
          t, idx, mk::Num(t, static_cast<double>(limit)), block));
    } else {
      d_body.push_back(mk::Let(t, idx, mk::Num(t, 0)));
      d_body.push_back(mk::DoWhile(
          t, block,
          mk::Binary(t, BinaryOp::kLessThan,
                     mk::Update(t, UpdateOp::kIncrement, true, mk::Id(t, idx)),
                     mk::Num(t, static_cast<double>(limit)))));
    }
  }

  Expression* ret = nullptr;
  switch (r.Index(7)) {
    case 0:
      ret = mk::Unary(t, UnaryOp::kNot, mk::Id(t, v_x));
      break;
    case 1:
      ret = mk::Call(t, mk::Id(t, "Boolean"), {mk::Id(t, v_x)});
      break;
    case 2:
      ret = mk::Cond(t, mk::Id(t, v_x), mk::Num(t, 1), mk::Num(t, 0));
      break;
    case 3:
      ret = mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, v_x));
      break;
    case 4:
      ret =
          mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, v_x), mk::Bool(t, true));
      break;
    case 5:
      ret = mk::Binary(t, BinaryOp::kEq, mk::Id(t, v_x), mk::Null(t));
      break;
    default:
      ret = mk::Id(t, v_x);
      break;
  }
  d_body.push_back(mk::Return(t, ret));
  Push(out,
       mk::FunctionDecl(t, d_name, {p_fn, p_cond, p_stop}, std::move(d_body)));
  ctx.Declare(d_name, JsType::kFunction);
  ctx.builder.RecordInfo(d_name).parameters = {
      JsType::kFunction, JsType::kBoolean, JsType::kBoolean};

  const std::string_view w_name = ctx.builder.FreshName("w");
  const std::string_view w_stop = ctx.builder.FreshName("s");
  Expression* outer_target = nullptr;
  if (r.Chance(kIndirectCallProtoTargetChance())) {
    outer_target = FunctionProtoMethod(t, r.Pick({"call", "apply", "bind"}));
  } else {
    switch (r.Index(4)) {
      case 0:
        outer_target = mk::Id(t, t0);
        break;
      case 1:
        outer_target = cg.Variable(JsType::kFunction);
        if (outer_target == nullptr) {
          outer_target = PickBuiltinCallable(ctx, cg, r, t);
        }
        break;
      case 2:
        outer_target = PickBuiltinCallable(ctx, cg, r, t);
        break;
      default:
        outer_target = mk::ArrowExpr(t, {}, cg.Integer());
        break;
    }
  }
  Expression* cond_arg =
      r.Chance(kIndirectCallCondTrueChance())
          ? static_cast<Expression*>(mk::Bool(t, true))
          : (r.Coin() ? static_cast<Expression*>(mk::Bool(t, false))
                      : static_cast<Expression*>(mk::Id(t, w_stop)));
  Push(out, mk::FunctionDecl(t, w_name, {w_stop},
                             {mk::Return(t, mk::Call(t, mk::Id(t, d_name),
                                                     {outer_target, cond_arg,
                                                      mk::Id(t, w_stop)}))}));
  ctx.Declare(w_name, JsType::kFunction);
  ctx.builder.RecordInfo(w_name).parameters = {JsType::kBoolean};

  if (ctx.natives) {
    Push(out, mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                         {mk::Id(t, d_name)})));
    Push(out, mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                         {mk::Id(t, w_name)})));
  }

  // Warm the dispatcher with the first target and the wrapper before optimizing
  // so call feedback covers both monomorphic and polymorphic targets.
  Push(out,
       Guarded(ctx, mk::ExprStmt(t, mk::Call(t, mk::Id(t, d_name),
                                             {mk::Id(t, t0), mk::Bool(t, true),
                                              mk::Bool(t, r.Coin())}))));
  Push(out, Guarded(ctx, mk::ExprStmt(t, mk::Call(t, mk::Id(t, w_name),
                                                  {mk::Bool(t, r.Coin())}))));
  const int extra_warmup = r.SmallCount(kIndirectCallMaxWarmup.AsInt());
  for (int i = 0; i < extra_warmup; ++i) {
    if (r.Coin()) {
      Push(out, Guarded(ctx, mk::ExprStmt(
                                 t, mk::Call(t, mk::Id(t, d_name),
                                             {mk::Id(t, t0), mk::Bool(t, true),
                                              mk::Bool(t, r.Coin())}))));
    } else {
      Push(out,
           Guarded(ctx, mk::ExprStmt(t, mk::Call(t, mk::Id(t, w_name),
                                                 {mk::Bool(t, r.Coin())}))));
    }
  }

  if (ctx.natives) {
    const char* tier = r.Chance(kIndirectCallTurbofanChance())
                           ? "OptimizeFunctionOnNextCall"
                           : "OptimizeMaglevOnNextCall";
    Push(out, mk::ExprStmt(t, mk::Native(t, tier, {mk::Id(t, w_name)})));
  }
  const int post = 1 + r.SmallCount(kIndirectCallMaxPostCalls.AsInt() - 1);
  for (int i = 0; i < post; ++i) {
    Push(out, Guarded(ctx, mk::ExprStmt(t, mk::Call(t, mk::Id(t, w_name),
                                                    {mk::Bool(t, r.Coin())}))));
  }

  if (shadowed) {
    // Remove the own property so builtins keep their original behavior.
    Push(out,
         Guarded(ctx, mk::ExprStmt(
                          t, mk::Unary(t, UnaryOp::kDelete,
                                       mk::Member(t, mk::Id(t, t0), prop)))));
  }
  return true;
}

// --- HigherOrderWrapper --------------------------------------------------

REDLINE_TUNABLE(kHigherOrderMaxProducers,
                "generators.HigherOrderWrapper.max_producers", 3, 1, 8,
                "most producer functions");
REDLINE_TUNABLE(kHigherOrderArrowProducerChance,
                "generators.HigherOrderWrapper.arrow_producer_chance", 0.5, 0,
                1, "probability that a producer is an arrow function");
REDLINE_TUNABLE(kHigherOrderVisibleValueChance,
                "generators.HigherOrderWrapper.visible_value_chance", 0.2, 0, 1,
                "probability of reusing a visible variable as a value");
REDLINE_TUNABLE(kHigherOrderMaxTypedArrayLen,
                "generators.HigherOrderWrapper.max_typed_array_len", 8, 0, 32,
                "largest length of a generated Uint8Array value");
REDLINE_TUNABLE(kHigherOrderMaxOps, "generators.HigherOrderWrapper.max_ops", 5,
                1, 16, "most property reads or calls inside the consumer");
REDLINE_TUNABLE(kHigherOrderMethodChance,
                "generators.HigherOrderWrapper.method_chance", 0.25, 0, 1,
                "probability that the consumer calls a method instead of "
                "reading a property");
REDLINE_TUNABLE(kHigherOrderProbeChance,
                "generators.HigherOrderWrapper.probe_chance", 0.15, 0, 1,
                "probability of a typeof or Boolean check in a mixed consumer");
REDLINE_TUNABLE(kHigherOrderBodyChance,
                "generators.HigherOrderWrapper.body_chance", 0.25, 0, 1,
                "probability of adding a generated statement to the consumer");
REDLINE_TUNABLE(kHigherOrderWrapArgChance,
                "generators.HigherOrderWrapper.wrap_arg_chance", 0.5, 0, 1,
                "probability that a consumer argument comes from the wrapper");
REDLINE_TUNABLE(kHigherOrderMaxCalls, "generators.HigherOrderWrapper.max_calls",
                3, 1, 6, "most consumer calls inside the driver");
REDLINE_TUNABLE(kHigherOrderSameKeyChance,
                "generators.HigherOrderWrapper.same_key_chance", 0.5, 0, 1,
                "probability that the consumer reuses one property or method "
                "name across its operations");
REDLINE_TUNABLE(kHigherOrderWarmAltChance,
                "generators.HigherOrderWrapper.warm_alt_chance", 0.7, 0, 1,
                "probability that the generator warms the catch or fallback "
                "path of the wrapper");
REDLINE_TUNABLE(kHigherOrderFallbackChance,
                "generators.HigherOrderWrapper.fallback_chance", 0.4, 0, 1,
                "probability that a catch, ternary or typeof wrapper branch "
                "returns an integer instead of undefined");
REDLINE_TUNABLE(kHigherOrderDisableEagerChance,
                "generators.HigherOrderWrapper.disable_eager_chance", 0.5, 0, 1,
                "probability of %DisableEagerInlining on each helper function");
REDLINE_TUNABLE(kHigherOrderMaxWarmup,
                "generators.HigherOrderWrapper.max_warmup", 3, 1, 16,
                "most warm-up calls of the driver");

// Picks a value across distinct JavaScript representations (primitives,
// string, array, plain object, closure, typed array and nullish).
Expression* GeneralProducedValue(CodeGen& cg, Random& r, Tree* t,
                                 bool* may_be_nullish) {
  if (r.Chance(kHigherOrderVisibleValueChance())) {
    if (Identifier* v = cg.Variable(JsType::kUnknown)) {
      *may_be_nullish = true;
      return v;
    }
  }
  *may_be_nullish = false;
  switch (r.Index(9)) {
    case 0:
      return cg.Integer();
    case 1:
      return cg.Number();
    case 2:
      return cg.String();
    case 3:
      return mk::Bool(t, r.Coin());
    case 4:
      return mk::Array(t, {cg.Integer(), cg.Integer(), cg.Integer()});
    case 5:
      return mk::Object(
          t, {mk::Prop(t, "a", cg.Integer()), mk::Prop(t, "x", cg.Integer())});
    case 6:
      return mk::ArrowExpr(t, {}, cg.Integer());
    case 7: {
      const int len =
          static_cast<int>(r.Range(0, kHigherOrderMaxTypedArrayLen.AsInt()));
      return mk::New(t, mk::Id(t, "Uint8Array"),
                     {mk::Num(t, static_cast<double>(len))});
    }
    default:
      *may_be_nullish = true;
      return r.Coin() ? static_cast<Expression*>(mk::Null(t))
                      : static_cast<Expression*>(mk::Undefined(t));
  }
}

// Exercises polymorphic callback inlining, wrapper control flow and shared
// consumer property or method feedback. Each helper independently gets
// optional `%DisableEagerInlining`. Other generators handle optimization.
GEN(HigherOrderWrapper) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);

  const std::string_view wrap_name = ctx.builder.FreshName("wrap");
  const std::string_view w_fn = ctx.builder.FreshName("f");
  const int wrap_kind = static_cast<int>(r.Index(4));
  const bool has_fallback =
      wrap_kind != 1 && r.Chance(kHigherOrderFallbackChance());
  auto make_fallback = [&]() -> Expression* {
    return has_fallback ? static_cast<Expression*>(cg.Integer())
                        : mk::Undefined(t);
  };

  Statements wrap_body;
  std::vector<std::string_view> wrap_params = {w_fn};
  std::vector<JsType> wrap_types = {JsType::kFunction};
  if (wrap_kind == 0) {
    Statements handler;
    if (has_fallback) {
      handler.push_back(mk::Return(t, make_fallback()));
    }
    wrap_body.push_back(
        mk::Try(t, {mk::Return(t, mk::Call(t, mk::Id(t, w_fn), {}))},
                ctx.builder.FreshName("e"), std::move(handler)));
  } else if (wrap_kind == 1) {
    wrap_body.push_back(TryFinallyStatement(
        t, {mk::Return(t, mk::Call(t, mk::Id(t, w_fn), {}))}, {}));
  } else if (wrap_kind == 2) {
    const std::string_view w_cond = ctx.builder.FreshName("c");
    wrap_params.push_back(w_cond);
    wrap_types.push_back(JsType::kBoolean);
    wrap_body.push_back(mk::Return(
        t, mk::Cond(t, mk::Id(t, w_cond), mk::Call(t, mk::Id(t, w_fn), {}),
                    make_fallback())));
  } else {
    wrap_body.push_back(
        mk::If(t,
               mk::Binary(t, BinaryOp::kStrictEq,
                          mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, w_fn)),
                          mk::Str(t, "function")),
               mk::Return(t, mk::Call(t, mk::Id(t, w_fn), {}))));
    wrap_body.push_back(mk::Return(t, make_fallback()));
  }
  Push(out, mk::FunctionDecl(t, wrap_name, wrap_params, std::move(wrap_body)));
  ctx.Declare(wrap_name, JsType::kFunction);
  ctx.builder.RecordInfo(wrap_name).parameters = std::move(wrap_types);

  auto call_wrap = [&](Expression* cb, bool cond_val) -> Expression* {
    std::vector<Expression*> args = {cb};
    if (wrap_kind == 2) {
      args.push_back(mk::Bool(t, cond_val));
    }
    return mk::Call(t, mk::Id(t, wrap_name), std::move(args));
  };

  const int num_producers =
      1 + r.SmallCount(kHigherOrderMaxProducers.AsInt() - 1);
  std::vector<std::string_view> producers;
  std::vector<bool> producer_nullish;
  producers.reserve(static_cast<size_t>(num_producers));
  producer_nullish.reserve(static_cast<size_t>(num_producers));
  for (int i = 0; i < num_producers; ++i) {
    const std::string_view pname = ctx.builder.FreshName("p");
    bool nullish = false;
    Expression* val = GeneralProducedValue(cg, r, t, &nullish);
    const bool is_arrow = r.Chance(kHigherOrderArrowProducerChance());
    if (is_arrow) {
      Push(out, mk::Const(t, pname, mk::ArrowExpr(t, {}, val)));
    } else {
      Push(out, mk::FunctionDecl(t, pname, {}, {mk::Return(t, val)}));
    }
    ctx.Declare(pname, JsType::kFunction, /*is_constant=*/is_arrow);
    ctx.builder.RecordInfo(pname).parameters = {};
    producers.push_back(pname);
    producer_nullish.push_back(nullish);
  }

  const std::string_view cons_name = ctx.builder.FreshName("use");
  const std::string_view c_x = ctx.builder.FreshName("x");
  const std::string_view c_acc = ctx.builder.FreshName("acc");
  Statements cons_body;
  cons_body.push_back(mk::Let(t, c_acc, mk::Num(t, 0)));
  const int ops = 1 + static_cast<int>(r.Index(
                          static_cast<size_t>(kHigherOrderMaxOps.AsInt())));
  const bool same_key = r.Chance(kHigherOrderSameKeyChance());
  auto pick_method = [&]() {
    return r.Pick({"toString", "valueOf", "pop", "at", "slice"});
  };
  auto pick_prop = [&]() {
    return r.Pick({"length", "size", "byteLength", "a", "x", "constructor",
                   "name", "value"});
  };
  const bool fixed_is_method = same_key && r.Chance(kHigherOrderMethodChance());
  const std::string_view fixed_key =
      same_key ? (fixed_is_method ? pick_method() : pick_prop())
               : std::string_view();
  for (int i = 0; i < ops; ++i) {
    if (!same_key && r.Chance(kHigherOrderProbeChance())) {
      Expression* probe = r.Coin()
                              ? static_cast<Expression*>(mk::Unary(
                                    t, UnaryOp::kTypeof, mk::Id(t, c_x)))
                              : static_cast<Expression*>(mk::Call(
                                    t, mk::Id(t, "Boolean"), {mk::Id(t, c_x)}));
      cons_body.push_back(mk::ExprStmt(
          t, mk::Assign(t, mk::Id(t, c_acc), probe, AssignOp::kAddAssign)));
      continue;
    }
    const bool is_method =
        same_key ? fixed_is_method : r.Chance(kHigherOrderMethodChance());
    const std::string_view key =
        same_key ? fixed_key : (is_method ? pick_method() : pick_prop());
    if (is_method) {
      std::vector<Expression*> margs;
      if (key == "at") {
        margs.push_back(mk::Num(t, 0));
      }
      cons_body.push_back(Guarded(
          ctx, mk::ExprStmt(t, mk::Assign(t, mk::Id(t, c_acc),
                                          mk::CallMethod(t, mk::Id(t, c_x), key,
                                                         margs)))));
    } else {
      cons_body.push_back(mk::ExprStmt(
          t, mk::Assign(t, mk::Id(t, c_acc), mk::Member(t, mk::Id(t, c_x), key),
                        AssignOp::kAddAssign)));
    }
  }
  if (ctx.depth < ctx.max_depth && r.Chance(kHigherOrderBodyChance())) {
    GenContext u_ctx = ctx.Nested(true, false, false, false);
    u_ctx.Declare(c_x, JsType::kUnknown);
    u_ctx.Declare(c_acc, JsType::kUnknown);
    CodeGen ucg(u_ctx);
    Statements extra = ucg.Body(u_ctx, 1);
    if (!extra.empty()) {
      // Keep the generated statements in one try block so bindings stay linked.
      cons_body.push_back(
          mk::Try(t, std::move(extra), ctx.builder.FreshName("e"), {}));
    }
  }
  cons_body.push_back(mk::Return(t, mk::Id(t, c_acc)));
  Push(out, mk::FunctionDecl(t, cons_name, {c_x}, std::move(cons_body)));
  ctx.Declare(cons_name, JsType::kFunction);
  ctx.builder.RecordInfo(cons_name).parameters = {JsType::kUnknown};

  const std::string_view run_name = ctx.builder.FreshName("run");
  const int num_calls =
      1 + static_cast<int>(
              r.Index(static_cast<size_t>(kHigherOrderMaxCalls.AsInt())));
  const int forced_wrap =
      static_cast<int>(r.Index(static_cast<size_t>(num_calls)));
  Statements run_body;
  std::vector<std::string_view> arg_names;
  std::vector<bool> arg_nullish;
  arg_names.reserve(static_cast<size_t>(num_calls));
  arg_nullish.reserve(static_cast<size_t>(num_calls));
  for (int i = 0; i < num_calls; ++i) {
    const std::string_view vname = ctx.builder.FreshName("v");
    bool nullish = false;
    Expression* init = nullptr;
    if (i == forced_wrap || r.Chance(kHigherOrderWrapArgChance())) {
      const size_t pi = r.Index(producers.size());
      init = call_wrap(mk::Id(t, producers[pi]), true);
      nullish = producer_nullish[pi];
    } else {
      init = GeneralProducedValue(cg, r, t, &nullish);
    }
    run_body.push_back(mk::Const(t, vname, init));
    arg_names.push_back(vname);
    arg_nullish.push_back(nullish);
  }
  for (size_t i = 0; i + 1 < arg_names.size(); ++i) {
    Statement* call = mk::ExprStmt(
        t, mk::Call(t, mk::Id(t, cons_name), {mk::Id(t, arg_names[i])}));
    run_body.push_back(arg_nullish[i] ? Guarded(ctx, call) : call);
  }
  Statement* last_ret = mk::Return(
      t, mk::Call(t, mk::Id(t, cons_name), {mk::Id(t, arg_names.back())}));
  run_body.push_back(arg_nullish.back() ? Guarded(ctx, last_ret) : last_ret);
  Push(out, mk::FunctionDecl(t, run_name, {}, std::move(run_body)));
  ctx.Declare(run_name, JsType::kFunction);
  ctx.builder.RecordInfo(run_name).parameters = {};

  if (ctx.natives) {
    auto prep = [&](std::string_view fn_name, bool allow_disable) {
      Push(out, mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                           {mk::Id(t, fn_name)})));
      if (allow_disable && r.Chance(kHigherOrderDisableEagerChance())) {
        Push(out, mk::ExprStmt(t, mk::Native(t, "DisableEagerInlining",
                                             {mk::Id(t, fn_name)})));
      }
    };
    prep(wrap_name, true);
    for (std::string_view pname : producers) {
      prep(pname, true);
    }
    prep(cons_name, true);
    prep(run_name, false);
  }

  if (r.Chance(kHigherOrderWarmAltChance())) {
    Expression* alt_cb = wrap_kind == 3
                             ? static_cast<Expression*>(mk::Null(t))
                             : static_cast<Expression*>(mk::Arrow(
                                   t, {}, {mk::Throw(t, mk::Num(t, 0))}));
    Push(out, Guarded(ctx, mk::ExprStmt(t, call_wrap(alt_cb, false))));
  }

  const int warmup = 1 + r.SmallCount(kHigherOrderMaxWarmup.AsInt() - 1);
  for (int i = 0; i < warmup; ++i) {
    Push(out,
         Guarded(ctx, mk::ExprStmt(t, mk::Call(t, mk::Id(t, run_name), {}))));
  }

  return true;
}

// --- AsyncControlFlow ----------------------------------------------------

REDLINE_TUNABLE(kAsyncFlowGeneratorChance,
                "generators.AsyncControlFlow.generator_chance", 0.15, 0, 1,
                "probability of an async generator function");
REDLINE_TUNABLE(kAsyncFlowMaxLimit, "generators.AsyncControlFlow.max_limit", 3,
                1, 8, "largest iteration bound of each loop");
REDLINE_TUNABLE(kAsyncFlowGuardChance,
                "generators.AsyncControlFlow.guard_chance", 0.35, 0, 1,
                "probability that an inner loop or branch sits in a try block");
REDLINE_TUNABLE(kAsyncFlowPropChance, "generators.AsyncControlFlow.prop_chance",
                0.6, 0, 1,
                "probability of reading a property of the parameter");
REDLINE_TUNABLE(kAsyncFlowMaxBodyStatements,
                "generators.AsyncControlFlow.max_body_statements", 3, 1, 8,
                "most generated statements in the general body shape");

// Makes a small bounded iterable for `for await`.
Expression* SmallAsyncIterable(CodeGen& cg, Random& r, Tree* t) {
  switch (r.Index(3)) {
    case 0:
      return mk::Array(t, {cg.Integer(), cg.Integer()});
    case 1:
      return cg.String();
    default:
      return mk::New(t, mk::Id(t, "Uint8Array"), {mk::Num(t, 2)});
  }
}

// Makes a bounded `while`, `for` or `for await` loop around `body`.
Statement* MakeAsyncLoop(GenContext& ctx, CodeGen& cg, Random& r, Tree* t,
                         std::string_view p_arg, int kind, Statements body,
                         Statements* prefix) {
  BlockStatement* block = mk::Block(t, std::move(body));
  if (kind == 2) {
    return mk::ForOf(t, VariableKind::kConst, ctx.builder.FreshName("e"),
                     SmallAsyncIterable(cg, r, t), block, /*is_await=*/true);
  }
  const int limit = static_cast<int>(r.Range(1, kAsyncFlowMaxLimit.AsInt()));
  if (kind == 0) {
    const std::string_view idx = ctx.builder.FreshName("n");
    prefix->push_back(mk::Let(t, idx, mk::Num(t, 0)));
    Expression* test = mk::Logical(
        t, LogicalOp::kAnd, mk::Id(t, p_arg),
        mk::Binary(t, BinaryOp::kLessThan,
                   mk::Update(t, UpdateOp::kIncrement, false, mk::Id(t, idx)),
                   mk::Num(t, static_cast<double>(limit))));
    return mk::While(t, test, block);
  }
  return mk::CountedLoop(t, ctx.builder.FreshName("i"),
                         mk::Num(t, static_cast<double>(limit)), block);
}

// Makes a named `async` function or `async` generator with varied control flow
// and suspension points. It calls the function once and leaves optimization to
// other generators.
GEN(AsyncControlFlow) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);

  const bool is_gen = r.Chance(kAsyncFlowGeneratorChance());
  const std::string_view fn_name = ctx.builder.FreshName("af");
  const std::string_view p_arg = ctx.builder.FreshName("a");

  auto make_await = [&]() -> Statement* {
    Expression* val =
        r.Coin() ? static_cast<Expression*>(cg.Integer())
                 : static_cast<Expression*>(mk::CallMethod(
                       t, mk::Id(t, "Promise"), "resolve", {cg.Integer()}));
    return mk::ExprStmt(t, mk::Await(t, val));
  };
  auto maybe_prop = [&](Statements* into) {
    if (r.Chance(kAsyncFlowPropChance())) {
      const std::string_view prop = r.Pick({"a", "b", "x", "length", "size"});
      into->push_back(mk::ExprStmt(t, mk::Member(t, mk::Id(t, p_arg), prop)));
    }
  };
  auto maybe_yield = [&](Statements* into) {
    if (is_gen && r.Coin()) {
      into->push_back(mk::ExprStmt(t, mk::Yield(t, mk::Id(t, p_arg))));
    }
  };

  Statements fn_body;
  const int shape = static_cast<int>(r.Index(4));
  if (shape == 0) {
    const int kind = static_cast<int>(r.Index(3));
    Statements loop_body;
    if (kind != 2) {
      loop_body.push_back(make_await());
    }
    maybe_yield(&loop_body);
    maybe_prop(&loop_body);
    Statement* loop = MakeAsyncLoop(ctx, cg, r, t, p_arg, kind,
                                    std::move(loop_body), &fn_body);
    fn_body.push_back(r.Chance(kAsyncFlowGuardChance()) ? Guarded(ctx, loop)
                                                        : loop);
  } else if (shape == 1) {
    const int outer_kind = static_cast<int>(r.Index(3));
    const int inner_kind = static_cast<int>(r.Index(3));
    Statements inner_body;
    if (inner_kind != 2) {
      inner_body.push_back(make_await());
    }
    maybe_yield(&inner_body);
    maybe_prop(&inner_body);
    Statements outer_body;
    maybe_prop(&outer_body);
    Statement* inner_loop = MakeAsyncLoop(ctx, cg, r, t, p_arg, inner_kind,
                                          std::move(inner_body), &outer_body);
    outer_body.push_back(r.Chance(kAsyncFlowGuardChance())
                             ? Guarded(ctx, inner_loop)
                             : inner_loop);
    fn_body.push_back(MakeAsyncLoop(ctx, cg, r, t, p_arg, outer_kind,
                                    std::move(outer_body), &fn_body));
  } else if (shape == 2) {
    Statements then_body = {make_await()};
    maybe_yield(&then_body);
    maybe_prop(&then_body);
    Statements else_body;
    if (r.Coin()) {
      else_body.push_back(make_await());
    }
    maybe_prop(&else_body);
    Statement* branch =
        mk::If(t, mk::Id(t, p_arg), mk::Block(t, std::move(then_body)),
               mk::Block(t, std::move(else_body)));
    fn_body.push_back(r.Chance(kAsyncFlowGuardChance()) ? Guarded(ctx, branch)
                                                        : branch);
  } else {
    GenContext nested = ctx.Nested(true, false, true, is_gen);
    nested.Declare(p_arg, JsType::kUnknown);
    CodeGen icg(nested);
    fn_body = icg.Body(
        nested, 1 + r.SmallCount(kAsyncFlowMaxBodyStatements.AsInt() - 1));
    fn_body.push_back(make_await());
    maybe_yield(&fn_body);
  }

  Push(out, mk::FunctionDecl(t, fn_name, {p_arg}, std::move(fn_body),
                             /*is_async=*/true, /*is_generator=*/is_gen));
  ctx.Declare(fn_name, JsType::kFunction);
  ctx.builder.RecordInfo(fn_name).parameters = {JsType::kUnknown};

  Expression* arg = nullptr;
  switch (r.Index(6)) {
    case 0:
      arg = mk::Bool(t, false);
      break;
    case 1:
      arg = mk::Bool(t, true);
      break;
    case 2:
      arg = mk::Object(
          t, {mk::Prop(t, "a", cg.Integer()), mk::Prop(t, "b", cg.Integer())});
      break;
    case 3:
      arg = cg.Integer();
      break;
    case 4:
      arg = mk::Array(t, {cg.Integer()});
      break;
    default:
      arg = cg.String();
      break;
  }
  Expression* call = mk::Call(t, mk::Id(t, fn_name), {arg});
  if (is_gen) {
    call = mk::CallMethod(t, call, "next", {});
  }
  call = mk::CallMethod(t, call, "catch", {mk::Arrow(t, {}, {})});
  Push(out, mk::ExprStmt(t, call));
  return true;
}

// --- CollectionProtoContext -------------------------------------------------

REDLINE_TUNABLE(kCollectionProtoContextLargeCount,
                "generators.CollectionProtoContext.large_count", 140, 129, 512,
                "element count for large collection loops");
REDLINE_TUNABLE(kCollectionProtoContextPromiseOsrIters,
                "generators.CollectionProtoContext.promise_osr_iters", 32, 4,
                512, "loop iterations inside the Promise executor");
REDLINE_TUNABLE(kCollectionProtoContextMicrotaskChance,
                "generators.CollectionProtoContext.microtask_chance", 0.5, 0, 1,
                "probability to schedule a bounded queueMicrotask callback");

// Exercises holey arrays with `Array.prototype` elements during `unshift` and
// `splice`, non-empty `Map` arguments to `Set` methods, large collections with
// `Promise` OSR and `queueMicrotask`, and interceptor objects in builtins.
GEN(CollectionProtoContext) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  auto push_all = [&](const Statements& stmts) {
    out->insert(out->end(), stmts.begin(), stmts.end());
  };
  auto emit_guarded = [&](Expression* expr, JsType type,
                          std::string_view prefix) -> std::string_view {
    push_all(cg.DeclareGuarded(expr, type, prefix));
    return ctx.visible.front().name;
  };
  auto emit_try = [&](Expression* expr) {
    Push(out, mk::Try(t, {cg.Stmt(expr)}, ctx.builder.FreshName("e"), {}));
  };

  switch (r.Index(4)) {
    case 0: {
      // Holey array with an indexed element or accessor installed on
      // `Array.prototype` at a hole index and restored in `finally`.
      const double proto_idx = static_cast<double>(r.Pick({1, 2}));
      Expression* proto_val = nullptr;
      switch (r.Index(4)) {
        case 0:
          proto_val = mk::BigInt(t, "1");
          break;
        case 1:
          proto_val = mk::Num(t, 1.5);
          break;
        case 2:
          proto_val = mk::Undefined(t);
          break;
        default:
          proto_val = mk::Object(t, {mk::Prop(t, "a", mk::Num(t, 1))});
          break;
      }
      Expression* arr_proto = mk::Member(t, mk::Id(t, "Array"), "prototype");
      const std::string_view arr = ctx.builder.FreshName("ha");
      Statements work;
      if (r.Coin()) {
        Expression* desc = mk::Object(
            t, {mk::Prop(t, "configurable", mk::Bool(t, true)),
                mk::Method(t, "get",
                           mk::Function(t, "", {}, {mk::Return(t, proto_val)})),
                mk::Method(
                    t, "set",
                    mk::Function(t, "", {ctx.builder.FreshName("v")}, {}))});
        work.push_back(
            cg.Stmt(mk::CallMethod(t, mk::Id(t, "Object"), "defineProperty",
                                   {arr_proto, mk::Num(t, proto_idx), desc})));
      } else {
        work.push_back(cg.Stmt(mk::Assign(
            t, mk::Index(t, arr_proto, mk::Num(t, proto_idx)), proto_val)));
      }
      Expression* init_elem = nullptr;
      switch (r.Index(3)) {
        case 0:
          init_elem = mk::Num(t, 1);
          break;
        case 1:
          init_elem = mk::Num(t, 1.5);
          break;
        default:
          init_elem = mk::Str(t, "a");
          break;
      }
      work.push_back(mk::Const(t, arr, mk::Array(t, {init_elem})));
      work.push_back(cg.Stmt(mk::Assign(
          t, mk::Member(t, mk::Id(t, arr), "length"), mk::Num(t, 4))));
      work.push_back(cg.Stmt(mk::CallMethod(
          t, mk::Id(t, arr), "unshift",
          {r.Coin() ? static_cast<Expression*>(mk::Num(t, 2.5))
                    : static_cast<Expression*>(mk::BigInt(t, "2")),
           mk::Num(t, 3)})));
      const bool use_shift = r.Coin();
      std::vector<Expression*> tail_args;
      if (!use_shift) {
        tail_args = {mk::Num(t, 0), mk::Num(t, 1), mk::Num(t, 9)};
      }
      work.push_back(cg.Stmt(mk::CallMethod(t, mk::Id(t, arr),
                                            use_shift ? "shift" : "splice",
                                            std::move(tail_args))));
      Statements fin = {mk::Try(
          t,
          {cg.Stmt(mk::Unary(
              t, UnaryOp::kDelete,
              mk::Index(t, mk::Member(t, mk::Id(t, "Array"), "prototype"),
                        mk::Num(t, proto_idx))))},
          ctx.builder.FreshName("e"), {})};
      Push(out,
           mk::Try(t, std::move(work), ctx.builder.FreshName("e"), {}, &fin));
      break;
    }
    case 1: {
      // Non-empty `Map` or custom set-like object with varied relative sizes
      // passed into ES2025 `Set` methods.
      const bool larger_set = r.Coin();
      std::vector<Expression*> set_elems = {mk::Num(t, 1), mk::Num(t, 2),
                                            mk::Str(t, "a")};
      if (larger_set) {
        set_elems.push_back(mk::Num(t, 3));
        set_elems.push_back(mk::Num(t, 4));
        set_elems.push_back(mk::Num(t, 5));
        set_elems.push_back(mk::Str(t, "b"));
      }
      const std::string_view s = emit_guarded(
          mk::New(t, mk::Id(t, "Set"), {mk::Array(t, std::move(set_elems))}),
          JsType::kSet, "st");
      std::string_view other;
      if (r.Index(3) == 0) {
        // Custom set-like record with `size`, `has`, and `keys`.
        const std::string_view kp = ctx.builder.FreshName("k");
        Expression* set_like = mk::Object(
            t,
            {mk::Prop(t, "size", mk::Num(t, larger_set ? 3 : 6)),
             mk::Method(
                 t, "has",
                 mk::Function(t, "", {kp},
                              {mk::Return(t, mk::Binary(t, BinaryOp::kStrictEq,
                                                        mk::Id(t, kp),
                                                        mk::Num(t, 2)))})),
             mk::Method(
                 t, "keys",
                 mk::Function(
                     t, "", {},
                     {mk::Return(t,
                                 mk::CallMethod(
                                     t,
                                     mk::Array(t, {mk::Num(t, 1), mk::Num(t, 2),
                                                   mk::Str(t, "a")}),
                                     "values", {}))}))});
        other = emit_guarded(set_like, JsType::kObject, "sl");
      } else {
        std::vector<Expression*> map_pairs = {
            mk::Array(t, {mk::Num(t, 1), mk::Str(t, "x")}),
            mk::Array(t, {mk::Str(t, "a"), mk::Num(t, 4)}),
        };
        if (!larger_set) {
          map_pairs.push_back(mk::Array(t, {mk::Num(t, 6), mk::Num(t, 60)}));
          map_pairs.push_back(mk::Array(t, {mk::Num(t, 7), mk::Num(t, 70)}));
          map_pairs.push_back(mk::Array(t, {mk::Num(t, 8), mk::Num(t, 80)}));
        }
        other = emit_guarded(
            mk::New(t, mk::Id(t, "Map"), {mk::Array(t, std::move(map_pairs))}),
            JsType::kMap, "mp");
        emit_try(mk::CallMethod(t, mk::Id(t, other), "set",
                                {mk::Num(t, 2), mk::Num(t, 20)}));
        emit_try(mk::CallMethod(t, mk::Id(t, other), "getOrInsert",
                                {mk::Num(t, 5), mk::Num(t, 50)}));
        if (r.Coin()) {
          std::string_view kp = ctx.builder.FreshName("k");
          Statements has_body;
          if (r.Coin()) {
            has_body.push_back(cg.Stmt(mk::CallMethod(
                t, mk::Id(t, other), "delete", {mk::Id(t, kp)})));
          }
          has_body.push_back(mk::Return(
              t, mk::CallMethod(
                     t,
                     mk::Member(t, mk::Member(t, mk::Id(t, "Map"), "prototype"),
                                "has"),
                     "call", {mk::Id(t, other), mk::Id(t, kp)})));
          emit_try(mk::Assign(t, mk::Member(t, mk::Id(t, other), "has"),
                              mk::Function(t, "", {kp}, std::move(has_body))));
        }
      }
      const std::string_view op =
          r.Pick({"intersection", "union", "difference", "symmetricDifference",
                  "isSubsetOf", "isSupersetOf", "isDisjointFrom"});
      emit_guarded(mk::CallMethod(t, mk::Id(t, s), op, {mk::Id(t, other)}),
                   JsType::kUnknown, "sr");
      break;
    }
    case 2: {
      // Large collection (`>= 129` entries), `Promise` executor with
      // `%OptimizeOsr()`, and optional bounded `queueMicrotask`.
      const int n = kCollectionProtoContextLargeCount.AsInt();
      const std::string_view idx = ctx.builder.FreshName("i");
      const int kind = static_cast<int>(r.Index(3));
      if (kind == 0) {
        const std::string_view arr =
            emit_guarded(mk::Array(t, {}), JsType::kArray, "la");
        Statement* fill = mk::CountedLoop(
            t, idx, mk::Num(t, static_cast<double>(n)),
            mk::Block(t, {cg.Stmt(mk::CallMethod(t, mk::Id(t, arr), "push",
                                                 {mk::Id(t, idx)}))}));
        Push(out, mk::Try(t, {fill}, ctx.builder.FreshName("e"), {}));
        std::string_view vp = ctx.builder.FreshName("v");
        emit_guarded(
            mk::CallMethod(
                t, mk::Id(t, arr), r.Coin() ? "map" : "filter",
                {mk::ArrowExpr(t, {vp},
                               mk::Binary(t, BinaryOp::kAdd, mk::Id(t, vp),
                                          mk::Num(t, 1)))}),
            JsType::kArray, "lr");
      } else if (kind == 1) {
        const std::string_view mp =
            emit_guarded(mk::New(t, mk::Id(t, "Map"), {}), JsType::kMap, "lm");
        Statement* fill = mk::CountedLoop(
            t, idx, mk::Num(t, static_cast<double>(n)),
            mk::Block(t, {cg.Stmt(mk::CallMethod(
                             t, mk::Id(t, mp), "set",
                             {mk::Id(t, idx), mk::Id(t, idx)}))}));
        Push(out, mk::Try(t, {fill}, ctx.builder.FreshName("e"), {}));
        emit_guarded(
            mk::CallMethod(
                t,
                mk::New(t, mk::Id(t, "Set"),
                        {mk::Array(t, {mk::Num(t, 1), mk::Num(t, 100)})}),
                "intersection", {mk::Id(t, mp)}),
            JsType::kSet, "ls");
      } else {
        const std::string_view st =
            emit_guarded(mk::New(t, mk::Id(t, "Set"), {}), JsType::kSet, "ls");
        Statement* fill = mk::CountedLoop(
            t, idx, mk::Num(t, static_cast<double>(n)),
            mk::Block(t, {cg.Stmt(mk::CallMethod(t, mk::Id(t, st), "add",
                                                 {mk::Id(t, idx)}))}));
        Push(out, mk::Try(t, {fill}, ctx.builder.FreshName("e"), {}));
        emit_try(mk::CallMethod(
            t, mk::Id(t, st), "forEach",
            {mk::ArrowExpr(t, {ctx.builder.FreshName("v")}, mk::Num(t, 0))}));
      }

      const std::string_view res_p = ctx.builder.FreshName("res");
      const std::string_view acc = ctx.builder.FreshName("acc");
      const std::string_view pi = ctx.builder.FreshName("j");
      const int iters = kCollectionProtoContextPromiseOsrIters.AsInt();
      Statements loop_body;
      if (ctx.natives) {
        loop_body.push_back(
            mk::If(t,
                   mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, pi),
                              mk::Num(t, static_cast<double>(iters / 2))),
                   mk::Block(t, {cg.Stmt(mk::Native(t, "OptimizeOsr", {}))})));
      }
      loop_body.push_back(cg.Stmt(mk::Assign(
          t, mk::Id(t, acc),
          mk::Binary(t, BinaryOp::kAdd, mk::Id(t, acc), mk::Id(t, pi)))));
      Statements exec_body = {
          mk::Let(t, acc, mk::Num(t, 0)),
          mk::CountedLoop(t, pi, mk::Num(t, static_cast<double>(iters)),
                          mk::Block(t, std::move(loop_body))),
          cg.Stmt(mk::Call(t, mk::Id(t, res_p), {mk::Id(t, acc)})),
      };
      Expression* pr =
          mk::CallMethod(t,
                         mk::New(t, mk::Id(t, "Promise"),
                                 {mk::Arrow(t, {res_p}, std::move(exec_body))}),
                         "catch", {mk::Arrow(t, {}, {})});
      emit_guarded(pr, JsType::kPromise, "pr");

      if (r.Chance(kCollectionProtoContextMicrotaskChance())) {
        Expression* qm_guard = mk::Binary(
            t, BinaryOp::kStrictEq,
            mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "queueMicrotask")),
            mk::Str(t, "function"));
        std::string_view qv = ctx.builder.FreshName("qv");
        Push(out,
             mk::If(
                 t, qm_guard,
                 mk::Block(
                     t, {mk::Try(
                            t,
                            {cg.Stmt(mk::Call(
                                t, mk::Id(t, "queueMicrotask"),
                                {mk::Arrow(t, {},
                                           {mk::Let(t, qv, mk::Num(t, 1))})}))},
                            ctx.builder.FreshName("e"), {})})));
      }
      break;
    }
    default: {
      // Interceptor object passed into string, object, and array builtins.
      auto is_object = [&](Expression* expr, Expression* copy) {
        return mk::Logical(
            t, LogicalOp::kAnd,
            mk::Binary(t, BinaryOp::kStrictEq,
                       mk::Unary(t, UnaryOp::kTypeof, expr),
                       mk::Str(t, "object")),
            mk::Binary(t, BinaryOp::kStrictNotEq, copy, mk::Null(t)));
      };
      auto d8_test = [&]() { return mk::Member(t, mk::Id(t, "d8"), "test"); };
      Expression* guard = mk::Logical(
          t, LogicalOp::kAnd,
          mk::Logical(t, LogicalOp::kAnd,
                      is_object(mk::Id(t, "d8"), mk::Id(t, "d8")),
                      is_object(d8_test(), d8_test())),
          mk::Binary(
              t, BinaryOp::kStrictEq,
              mk::Unary(t, UnaryOp::kTypeof,
                        mk::Member(t, d8_test(), "createInterceptorObject")),
              mk::Str(t, "function")));

      std::string_view kp = ctx.builder.FreshName("k");
      FunctionExpression* cb = mk::Function(
          t, "", {kp},
          {mk::Return(t, r.Coin() ? static_cast<Expression*>(mk::Str(t, "x"))
                                  : static_cast<Expression*>(mk::Id(t, kp)))});
      const std::string_view io = ctx.builder.FreshName("io");
      Statements blk;
      blk.push_back(mk::Const(
          t, io,
          mk::CallMethod(t, d8_test(), "createInterceptorObject", {cb})));
      blk.push_back(
          mk::Try(t,
                  {cg.Stmt(mk::CallMethod(t, mk::Id(t, "Object"),
                                          r.Pick({"keys", "entries", "values"}),
                                          {mk::Id(t, io)}))},
                  ctx.builder.FreshName("e"), {}));
      blk.push_back(
          mk::Try(t,
                  {cg.Stmt(mk::CallMethod(t, mk::Id(t, "Object"), "assign",
                                          {mk::Object(t, {}), mk::Id(t, io)}))},
                  ctx.builder.FreshName("e"), {}));
      blk.push_back(
          mk::Try(t,
                  {cg.Stmt(mk::CallMethod(t, mk::Str(t, "abc"), "replace",
                                          {mk::Str(t, "a"), mk::Id(t, io)}))},
                  ctx.builder.FreshName("e"), {}));
      blk.push_back(
          mk::Try(t,
                  {cg.Stmt(mk::CallMethod(t, mk::Id(t, "JSON"), "stringify",
                                          {mk::Id(t, io)}))},
                  ctx.builder.FreshName("e"), {}));
      blk.push_back(
          mk::Try(t,
                  {cg.Stmt(mk::CallMethod(t, mk::Array(t, {mk::Num(t, 1)}),
                                          "concat", {mk::Id(t, io)}))},
                  ctx.builder.FreshName("e"), {}));
      Push(out, mk::If(t, guard, mk::Block(t, std::move(blk))));
      break;
    }
  }
  return true;
}

#undef GEN

}  // namespace

REDLINE_TUNABLE(kAnyIterableVariableChance,
                "codegen.any_iterable.variable_chance", 0.5, 0, 1,
                "probability that an iterable is a visible variable of an "
                "iterable type");
REDLINE_TUNABLE(kAnyIterableMaxPairs, "codegen.any_iterable.max_pairs", 3, 0,
                16, "most entries of a new Map");

fast::Expression* AnyIterable(CodeGen& cg) {
  Random& r = cg.rng();
  Tree* t = cg.tree();
  if (r.Chance(kAnyIterableVariableChance())) {
    static const JsType kTypes[] = {JsType::kArray, JsType::kString,
                                    JsType::kMap, JsType::kSet,
                                    JsType::kTypedArray};
    if (Identifier* id =
            cg.Variable(kTypes[r.Index(sizeof(kTypes) / sizeof(kTypes[0]))])) {
      return id;
    }
  }
  switch (r.Index(7)) {
    case 0:
      return cg.String();
    case 1:
      return mk::New(t, mk::Id(t, "Set"), {cg.ArrayLiteral(1)});
    case 2: {
      std::vector<Expression*> pairs;
      const int n = r.SmallCount(kAnyIterableMaxPairs.AsInt());
      for (int i = 0; i < n; i++) {
        pairs.push_back(mk::Array(
            t, {cg.Value(JsType::kUnknown, 1), cg.Value(JsType::kUnknown, 1)}));
      }
      return mk::New(t, mk::Id(t, "Map"), {mk::Array(t, std::move(pairs))});
    }
    case 3: {
      Expression* base = cg.Variable(JsType::kArray);
      if (base == nullptr) {
        base = cg.ArrayLiteral(1);
      }
      return mk::CallMethod(t, base, r.Pick({"keys", "values", "entries"}), {});
    }
    case 4: {
      // A generator object of a new generator function.
      FunctionExpression* fn =
          mk::Function(t, "", {},
                       {cg.Stmt(mk::Yield(t, cg.Value(JsType::kUnknown, 1))),
                        cg.Stmt(mk::Yield(t, cg.ArrayLiteral(1), true))},
                       false, true);
      return mk::Call(t, fn, {});
    }
    case 5:
      return mk::New(
          t, mk::Id(t, r.Pick({"Uint8Array", "Float64Array", "Int16Array"})),
          {cg.ArrayLiteral(1)});
    default:
      return cg.ArrayLiteral(1);
  }
}

std::vector<ShapesGenerator> ShapesGenerators() {
  return {
      {"Imitation",
       "a stand-in for a value: valueOf/toString/toPrimitive hook, proxy, "
       "subclass instance or __proto__ literal",
       1.5, kRecursive, GenImitation},
      {"LiteralFactory",
       "function mk(a) { ...; return {x: a}; } called 5-10 times in a loop", 1,
       kRecursive, GenLiteralFactory},
      {"ObjectFlow",
       "function f(a) { let o = mk(a); o.x = v; o = other; ... return o.y; } "
       "with inlined makers and accessors, sometimes with identity tests on "
       "aliases, warmed up and optimized",
       1, kRecursive, GenObjectFlow},
      {"NumberChain",
       "3-7 dependent let statements with arithmetic, bitwise, shift and "
       "Math operations",
       2, kNoRequirement, GenNumberChain},
      {"TryFinally",
       "try { try {...} finally {...} } catch {}: a catch-less try/finally "
       "in a guard",
       1, kRecursive, GenTryFinally},
      {"ComplexForLoop",
       "for (let i = 0, j = n; ; i++, j--) with several variables or an "
       "empty part",
       1, kRecursive, GenComplexForLoop},
      {"LabeledLoops",
       "L1: for (...) { L2: while (...) { if (c) continue L1; } } and "
       "break L from nested blocks",
       1, kRecursive, GenLabeledLoops},
      {"LoopCarriedValues",
       "locals of many kinds before nested loops whose guarded paths keep "
       "or change them, then stores into places with facts and typed uses, "
       "in an optimized function",
       1, kRecursive, GenLoopCarriedValues},
      {"SymbolHook",
       "o[Symbol.split] = function(s, l) {...} for the 15 well-known symbols, "
       "then a use",
       1, kRecursive, GenSymbolHook},
      {"IteratorChain",
       "Iterator.from(x).map(f).take(n).toArray(), Iterator.zip([a, b], "
       "{mode})",
       1, kRecursive, GenIteratorChain},
      {"CalleeInlining",
       "function f(p) { let v = ..; const g = () => v; ..; return g(); }; "
       "f(..); then f(x), f.call(..) or [..].map(f) in an optimized function, "
       "a loop or a statement",
       1, kRecursive, GenCalleeInlining},
      {"SharedCallee",
       "function h(k, x) with a branch for each caller, callers f(k, x) "
       "with values of different kinds, warmed up, most callers optimized",
       1, kRecursive, GenSharedCallee},
      {"KeyedIc",
       "keyed load, store, or in across mixed receivers, keys, and "
       "re-entrant hooks",
       1, kRecursive, GenKeyedIc},
      {"ValuePredicates",
       "built-in predicates, conversions, and typeof guards over varied value "
       "families, consumed in branches or expressions, often optimized",
       1, kNoRequirement, GenValuePredicates},
      {"SharedPropertyFeedback",
       "objects with distinct maps and one shared property offset, paired with "
       "a contrasting receiver via a helper or reassignment",
       1, kRecursive, GenSharedPropertyFeedback},
      {"LoopDeoptValues",
       "short counted loop with logical and numeric ops, literal or variable "
       "sink, and allocation or deopt site in an optimized function",
       1, kRecursive, GenLoopDeoptValues},
      {"IndirectCallDispatch",
       "reflective call dispatch through Function.prototype with optional "
       "method shadowing in an optimized wrapper",
       1, kRecursive, GenIndirectCallDispatch},
      {"HigherOrderWrapper",
       "callback wrapper, small producers, shared consumer with property reads "
       "or method calls and warmed polymorphic driver",
       1, kRecursive, GenHigherOrderWrapper},
      {"AsyncControlFlow",
       "named async function or generator with loops, branches or guarded "
       "blocks and suspension points",
       1, kRecursive, GenAsyncControlFlow},
      {"CollectionProtoContext",
       "holey Array.prototype unshift, non-empty Map in Set methods, large "
       "collections with Promise OSR and queueMicrotask, and interceptor "
       "builtins",
       1, kNoRequirement, GenCollectionProtoContext},
  };
}

}  // namespace redline
