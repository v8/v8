// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/call_generators.h"

#include <algorithm>
#include <iterator>
#include <string_view>
#include <utility>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/generators/api_generators.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/members.h"

namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

CallForm RandomCallForm(Random& r, bool construct) {
  return construct
             ? r.Pick({CallForm::kNew, CallForm::kReflectConstruct,
                       CallForm::kReflectNewTarget})
             : r.Pick({CallForm::kDirect, CallForm::kOptional, CallForm::kCall,
                       CallForm::kApply, CallForm::kReflectApply});
}

Expression* CallInForm(CodeGen& cg, CallForm form, Expression* callee,
                       Expression* receiver, std::vector<Expression*> args) {
  Tree* t = cg.tree();
  switch (form) {
    case CallForm::kDirect:
      return mk::Call(t, callee, std::move(args));
    case CallForm::kOptional: {
      CallExpression* call = mk::Call(t, callee, std::move(args));
      call->optional = true;
      return mk::Chain(t, call);
    }
    case CallForm::kCall:
      args.insert(args.begin(), receiver);
      return mk::CallMethod(t, callee, "call", std::move(args));
    case CallForm::kApply:
      return mk::CallMethod(t, callee, "apply",
                            {receiver, mk::Array(t, std::move(args))});
    case CallForm::kReflectApply:
      return mk::CallMethod(t, mk::Id(t, "Reflect"), "apply",
                            {callee, receiver, mk::Array(t, std::move(args))});
    case CallForm::kNew:
      return mk::New(t, callee, std::move(args));
    case CallForm::kReflectConstruct:
      return mk::CallMethod(t, mk::Id(t, "Reflect"), "construct",
                            {callee, mk::Array(t, std::move(args))});
    case CallForm::kReflectNewTarget: {
      // `callee` is only the new.target. A visible class or a builtin
      // constructor makes the object.
      Expression* target = cg.HasVariable(JsType::kClass)
                               ? cg.Variable(JsType::kClass)
                               : nullptr;
      if (target == nullptr) {
        target = cg.BuiltinConstructor();
      }
      return mk::CallMethod(t, mk::Id(t, "Reflect"), "construct",
                            {target, mk::Array(t, std::move(args)), callee});
    }
  }
  return mk::Call(t, callee, std::move(args));
}

void EmitRounds(GenContext& ctx, CodeGen& cg, const RoundSettings& settings,
                std::string_view function,
                const std::vector<std::string_view>& prepared,
                const std::function<void()>& emit_calls,
                std::vector<Statement*>* out) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  const bool optimize = ctx.natives && settings.max_rounds > 1 &&
                        r.Chance(settings.optimize_chance);
  const int min_rounds = optimize ? 2 : 1;
  const int rounds =
      min_rounds + r.SmallCount(settings.max_rounds - min_rounds);
  const int optimized_round =
      optimize ? 1 + static_cast<int>(r.Index(static_cast<size_t>(rounds - 1)))
               : -1;
  if (optimize) {
    for (std::string_view name : prepared) {
      out->push_back(cg.Stmt(
          mk::Native(t, "PrepareFunctionForOptimization", {mk::Id(t, name)})));
    }
  }
  for (int round = 0; round < rounds; round++) {
    if (round == optimized_round) {
      out->push_back(cg.Stmt(mk::Native(t,
                                        r.Chance(settings.turbofan_chance)
                                            ? "OptimizeFunctionOnNextCall"
                                            : "OptimizeMaglevOnNextCall",
                                        {mk::Id(t, function)})));
    }
    emit_calls();
  }
}

namespace {

using Statements = std::vector<Statement*>;

#define GEN(name)                                  \
  bool Gen##name([[maybe_unused]] GenContext& ctx, \
                 [[maybe_unused]] CodeGen& cg, Statements* out)

Statement* Guarded(GenContext& ctx, Statement* statement) {
  return mk::Try(ctx.tree(), {statement}, ctx.builder.FreshName("e"), {});
}

// --- closures of one function
// -------------------------------------------------------

REDLINE_TUNABLE(kClosureMaxParams, "codegen.closure.max_params", 2, 0, 16,
                "most parameters of a closure or a constructor that a factory "
                "function returns");
REDLINE_TUNABLE(kClosureMaxStatements, "codegen.closure.max_statements", 2, 0,
                16,
                "most generated statements in the body of a closure that a "
                "factory function returns");
REDLINE_TUNABLE(kClosureReturnCapturedChance,
                "codegen.closure.return_captured_chance", 0.5, 0, 1,
                "probability that such a closure returns the variable that it "
                "captures");
REDLINE_TUNABLE(kClosureClassConstructorChance,
                "codegen.closure.class_constructor_chance", 0.7, 0, 1,
                "probability that a class that a factory function returns has "
                "a constructor of its own");
REDLINE_TUNABLE(kClosureClassMaxMembers, "codegen.closure.class_max_members", 2,
                0, 16,
                "most methods, accessors and fields of a class that a factory "
                "function returns");
REDLINE_TUNABLE(kClosureClassStaticChance,
                "codegen.closure.class_static_chance", 0.2, 0, 1,
                "probability that a member of such a class is static");
REDLINE_TUNABLE(kClosureVisibleSuperChance,
                "codegen.closure.visible_super_chance", 0.5, 0, 1,
                "probability that such a derived class extends a visible class "
                "instead of a builtin class");

// The kinds of functions that a factory function can return.
enum class ClosureKind {
  kFunction,
  kArrow,
  kMethod,
  kAsyncFunction,
  kAsyncArrow,
  kGenerator,
  kAsyncGenerator,
  kBaseClass,
  kDerivedClass,
};
constexpr ClosureKind kClosureKinds[] = {
    ClosureKind::kFunction,       ClosureKind::kArrow,
    ClosureKind::kMethod,         ClosureKind::kAsyncFunction,
    ClosureKind::kAsyncArrow,     ClosureKind::kGenerator,
    ClosureKind::kAsyncGenerator, ClosureKind::kBaseClass,
    ClosureKind::kDerivedClass};

bool IsClass(ClosureKind kind) {
  return kind == ClosureKind::kBaseClass || kind == ClosureKind::kDerivedClass;
}

// True if the function has the internal method [[Construct]].
bool HasConstruct(ClosureKind kind) {
  return kind == ClosureKind::kFunction || IsClass(kind);
}

// A class expression that uses the variable `captured`.
Expression* NewClass(GenContext& at, bool derived, std::string_view captured) {
  Random& r = at.rng();
  Tree* t = at.tree();
  CodeGen cg(at);
  Expression* super_class = nullptr;
  if (derived) {
    if (cg.HasVariable(JsType::kClass) &&
        r.Chance(kClosureVisibleSuperChance())) {
      super_class = cg.Variable(JsType::kClass);
    } else {
      super_class = cg.BuiltinConstructor();
    }
  }
  ClassMemberSettings settings;
  settings.count = r.SmallCount(kClosureClassMaxMembers.AsInt());
  settings.has_super_class = derived;
  settings.static_chance = kClosureClassStaticChance();
  settings.method_max_params = kClosureMaxParams.AsInt();
  const ClassMemberPlan plan = PlanClassMembers(at, cg, settings);
  ScopedPrivateNames private_names(at, plan.private_names);
  std::vector<Node*> members;
  if (r.Chance(kClosureClassConstructorChance())) {
    GenContext nested = at.Nested(true, false, false, false);
    nested.syntax.strict = true;
    nested.syntax.in_method = true;
    nested.syntax.in_constructor = true;
    nested.syntax.has_super_class = derived;
    nested.syntax.class_this = true;
    std::vector<Expression*> params = cg.Parameters(
        nested, static_cast<int>(r.Range(0, kClosureMaxParams.AsInt())));
    CodeGen inner(nested);
    Statements body;
    if (derived) {
      body.push_back(inner.Stmt(mk::Call(t, t->New<Super>(), {})));
    }
    body.push_back(inner.Stmt(
        mk::Assign(t, inner.Property(mk::This(t), RandomMemberPropertyName(r)),
                   mk::Id(t, captured))));
    Statements more =
        inner.Body(nested, r.SmallCount(kClosureMaxStatements.AsInt()));
    body.insert(body.end(), more.begin(), more.end());
    FunctionExpression* constructor = mk::Function(t, "", {}, std::move(body));
    constructor->params = std::move(params);
    members.push_back(mk::ClassMethod(t, "constructor", constructor,
                                      MethodKind::kConstructor));
  }
  BuildClassMembers(at, cg, settings, plan, &members);
  return mk::Class(t, "", super_class, std::move(members));
}

// A new function of `kind` for code at `at`. It can use the variable
// `captured`, thus each evaluation of the expression gives another closure of
// the same code.
Expression* NewClosure(GenContext& at, ClosureKind kind,
                       std::string_view captured) {
  if (IsClass(kind)) {
    return NewClass(at, kind == ClosureKind::kDerivedClass, captured);
  }
  Random& r = at.rng();
  Tree* t = at.tree();
  const bool arrow =
      kind == ClosureKind::kArrow || kind == ClosureKind::kAsyncArrow;
  const bool is_async = kind == ClosureKind::kAsyncFunction ||
                        kind == ClosureKind::kAsyncArrow ||
                        kind == ClosureKind::kAsyncGenerator;
  const bool is_generator =
      kind == ClosureKind::kGenerator || kind == ClosureKind::kAsyncGenerator;
  GenContext nested = at.Nested(true, arrow, is_async, is_generator);
  if (kind == ClosureKind::kMethod) {
    nested.syntax.in_method = true;
  }
  std::vector<Expression*> params = CodeGen(at).Parameters(
      nested, static_cast<int>(r.Range(0, kClosureMaxParams.AsInt())));
  CodeGen inner(nested);
  Statements body =
      inner.Body(nested, r.SmallCount(kClosureMaxStatements.AsInt()));
  if (is_generator) {
    body.push_back(inner.Stmt(mk::Yield(t, mk::Id(t, captured))));
  }
  body.push_back(
      mk::Return(t, r.Chance(kClosureReturnCapturedChance())
                        ? static_cast<Expression*>(mk::Id(t, captured))
                        : inner.Value(JsType::kUnknown, 1)));
  if (arrow) {
    ArrowFunctionExpression* fn = mk::Arrow(t, {}, std::move(body), is_async);
    fn->params = std::move(params);
    return fn;
  }
  FunctionExpression* fn =
      mk::Function(t, "", {}, std::move(body), is_async, is_generator);
  fn->params = std::move(params);
  if (kind != ClosureKind::kMethod) {
    return fn;
  }
  // `({m() {...}}).m`: a method has no [[Construct]].
  std::string_view name = RandomMemberMethodName(r);
  bool computed = false;
  Expression* key = LiteralKey(t, name, &computed);
  Property* method = mk::Prop(t, key, fn, computed);
  method->method = true;
  return inner.Property(mk::Object(t, {method}), name);
}

// --- ClosureCalls
// -------------------------------------------------------------------

REDLINE_TUNABLE(kClosureCallsMaxFactories,
                "generators.ClosureCalls.max_factories", 2, 1, 8,
                "most factory functions whose closures reach one call site");
REDLINE_TUNABLE(kClosureCallsMaxFactoryStatements,
                "generators.ClosureCalls.max_factory_statements", 1, 0, 16,
                "most generated statements in a factory function before the "
                "return");
REDLINE_TUNABLE(kClosureCallsMaxClosures,
                "generators.ClosureCalls.max_closures", 3, 1, 16,
                "most closures that one factory function makes");
REDLINE_TUNABLE(kClosureCallsMaxSites, "generators.ClosureCalls.max_sites", 2,
                1, 8, "most calls of the closure in the function that gets it");
REDLINE_TUNABLE(kClosureCallsMaxArguments,
                "generators.ClosureCalls.max_arguments", 2, 0, 16,
                "most arguments of a call of a closure");
REDLINE_TUNABLE(kClosureCallsMismatchChance,
                "generators.ClosureCalls.mismatch_chance", 0.6, 0, 1,
                "probability that a call uses the internal method that the "
                "closure lacks: a class without new, or new on an arrow");
REDLINE_TUNABLE(kClosureCallsInnerGuardChance,
                "generators.ClosureCalls.inner_guard_chance", 0.5, 0, 1,
                "probability that the try statement is around the call of the "
                "closure and not around the call of its caller");
REDLINE_TUNABLE(kClosureCallsMaxStatements,
                "generators.ClosureCalls.max_statements", 1, 0, 16,
                "most generated statements in the function that calls the "
                "closures");
REDLINE_TUNABLE(kClosureCallsMaxRounds, "generators.ClosureCalls.max_rounds", 2,
                1, 64, "most rounds of calls with all closures");
REDLINE_TUNABLE(kClosureCallsLoopChance, "generators.ClosureCalls.loop_chance",
                0.5, 0, 1,
                "probability that a for-of loop over the closures makes the "
                "calls instead of one statement for each closure");
REDLINE_TUNABLE(kClosureCallsOptimizeChance,
                "generators.ClosureCalls.optimize_chance", 0.5, 0, 1,
                "probability that the function that calls the closures is "
                "optimized between two rounds");
REDLINE_TUNABLE(kClosureCallsTurbofanChance,
                "generators.ClosureCalls.turbofan_chance", 0.5, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");

// Calls of closures with the right and with the wrong internal method, from
// the specification of [[Call]] and [[Construct]] of ECMAScript function
// objects. A [[Call]] of a class constructor throws. Arrows, methods, async
// functions and generators have no [[Construct]]. Factory functions make the
// closures, so that one call site sees several closures of the same code.
GEN(ClosureCalls) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  // The code runs all functions that it makes.
  HideEnclosingFunctionsScope hide(ctx);
  std::vector<std::string_view> closures;
  // The factories and the caller become visible at the end. As an argument, a
  // closure could call them again, and guarded recursion can take very long.
  std::vector<std::string_view> helpers;
  // The kind of the first factory decides which form is wrong.
  ClosureKind first_kind = ClosureKind::kFunction;
  const int factories = 1 + r.SmallCount(kClosureCallsMaxFactories.AsInt() - 1);
  for (int i = 0; i < factories; i++) {
    const ClosureKind kind = kClosureKinds[r.Index(std::size(kClosureKinds))];
    if (i == 0) {
      first_kind = kind;
    }
    const std::string_view factory = ctx.builder.FreshName("make");
    const std::string_view captured = ctx.builder.FreshName("k");
    GenContext nested = ctx.Nested(true, false, false, false);
    nested.Declare(captured, JsType::kUnknown);
    CodeGen inner(nested);
    Statements body = inner.Body(
        nested, r.SmallCount(kClosureCallsMaxFactoryStatements.AsInt()));
    body.push_back(mk::Return(t, NewClosure(nested, kind, captured)));
    out->push_back(mk::FunctionDecl(t, factory, {captured}, std::move(body)));
    helpers.push_back(factory);
    ctx.builder.RecordInfo(factory).returns_function = !IsClass(kind);
    const int count = 1 + r.SmallCount(kClosureCallsMaxClosures.AsInt() - 1);
    for (int c = 0; c < count; c++) {
      Expression* make =
          mk::Call(t, mk::Id(t, factory), {cg.Value(JsType::kUnknown, 1)});
      // The body of the factory can throw. So can a class definition.
      for (Statement* s : cg.DeclareGuarded(
               make, IsClass(kind) ? JsType::kClass : JsType::kFunction, "c")) {
        out->push_back(s);
      }
      closures.push_back(ctx.visible.front().name);
    }
  }

  // The function with the call sites.
  const std::string_view caller = ctx.builder.FreshName("site");
  const std::string_view callee = ctx.builder.FreshName("f");
  const std::string_view value = ctx.builder.FreshName("x");
  GenContext nested = ctx.Nested(true, false, false, false);
  nested.Declare(callee, JsType::kUnknown);
  nested.Declare(value, JsType::kUnknown);
  CodeGen inner(nested);
  Statements body =
      inner.Body(nested, r.SmallCount(kClosureCallsMaxStatements.AsInt()));
  const bool inner_guard = r.Chance(kClosureCallsInnerGuardChance());
  const int sites = 1 + r.SmallCount(kClosureCallsMaxSites.AsInt() - 1);
  for (int i = 0; i < sites; i++) {
    // Without a guard, an exception ends the function. Then only the last
    // call uses the wrong internal method.
    const bool last = i == sites - 1;
    const bool mismatch =
        (inner_guard || last) && r.Chance(kClosureCallsMismatchChance());
    bool construct = r.Coin();
    if (first_kind != ClosureKind::kFunction) {
      construct = HasConstruct(first_kind) != mismatch;
    }
    std::vector<Expression*> args = {mk::Id(t, value)};
    for (Expression* arg : inner.Arguments(
             0, std::max(0, kClosureCallsMaxArguments.AsInt() - 1))) {
      args.push_back(arg);
    }
    Expression* call =
        CallInForm(inner, RandomCallForm(r, construct), mk::Id(t, callee),
                   inner.Value(JsType::kObject, 1), std::move(args));
    Statement* statement =
        last ? static_cast<Statement*>(mk::Return(t, call)) : inner.Stmt(call);
    body.push_back(inner_guard ? Guarded(ctx, statement) : statement);
  }
  out->push_back(mk::FunctionDecl(t, caller, {callee, value}, std::move(body)));
  helpers.push_back(caller);

  auto call_site = [&](std::string_view closure) {
    return cg.Stmt(
        mk::Call(t, mk::Id(t, caller),
                 {mk::Id(t, closure), cg.Value(JsType::kUnknown, 1)}));
  };
  EmitRounds(
      ctx, cg,
      {kClosureCallsOptimizeChance(), kClosureCallsTurbofanChance(),
       kClosureCallsMaxRounds.AsInt()},
      caller, {caller},
      [&]() {
        if (!r.Chance(kClosureCallsLoopChance())) {
          for (std::string_view closure : closures) {
            out->push_back(Guarded(ctx, call_site(closure)));
          }
          return;
        }
        const std::string_view element = ctx.builder.FreshName("c");
        std::vector<Expression*> elements;
        elements.reserve(closures.size());
        for (std::string_view closure : closures) {
          elements.push_back(mk::Id(t, closure));
        }
        out->push_back(mk::ForOf(
            t, VariableKind::kConst, element, mk::Array(t, std::move(elements)),
            mk::Block(t, {Guarded(ctx, call_site(element))})));
      },
      out);
  for (std::string_view helper : helpers) {
    ctx.Declare(helper, JsType::kFunction);
  }
  ctx.builder.RecordInfo(caller).parameters = {JsType::kFunction,
                                               JsType::kUnknown};
  return true;
}

// --- ResultCallee
// -------------------------------------------------------------------

REDLINE_TUNABLE(kResultCalleeClosureWeight,
                "generators.ResultCallee.closure_weight", 3, 0, 100,
                "relative weight of a new closure or class as the function "
                "that the helper returns");
REDLINE_TUNABLE(kResultCalleeBuiltinWeight,
                "generators.ResultCallee.builtin_weight", 3, 0, 100,
                "relative weight of a builtin function as the function that "
                "the helper returns");
REDLINE_TUNABLE(kResultCalleeVisibleWeight,
                "generators.ResultCallee.visible_weight", 1, 0, 100,
                "relative weight of a visible function or method as the "
                "function that the helper returns");
REDLINE_TUNABLE(kResultCalleeClassChance,
                "generators.ResultCallee.class_chance", 0.25, 0, 1,
                "probability that the helper returns a class, which the calls "
                "construct");
REDLINE_TUNABLE(kResultCalleeBoundChance,
                "generators.ResultCallee.bound_chance", 0.15, 0, 1,
                "probability that the helper returns a bound function around "
                "the function");
REDLINE_TUNABLE(kResultCalleeAlternativeChance,
                "generators.ResultCallee.alternative_chance", 0.25, 0, 1,
                "probability that the helper returns one of two functions, "
                "which its argument selects");
REDLINE_TUNABLE(kResultCalleeMaxHelperStatements,
                "generators.ResultCallee.max_helper_statements", 1, 0, 16,
                "most generated statements in the helper before the return");
REDLINE_TUNABLE(kResultCalleeMaxSites, "generators.ResultCallee.max_sites", 2,
                1, 8, "most calls of a result in the function that uses it");
REDLINE_TUNABLE(kResultCalleeMaxStatements,
                "generators.ResultCallee.max_statements", 1, 0, 16,
                "most generated statements before each of these calls");
REDLINE_TUNABLE(kResultCalleeMaxArguments,
                "generators.ResultCallee.max_arguments", 2, 1, 16,
                "most arguments of a call of a result that is not a builtin");
REDLINE_TUNABLE(kResultCalleeParameterChance,
                "generators.ResultCallee.parameter_chance", 0.5, 0, 1,
                "probability that an argument or the receiver of a builtin is "
                "a parameter instead of a new value");
REDLINE_TUNABLE(kResultCalleeNoReceiverChance,
                "generators.ResultCallee.no_receiver_chance", 0.15, 0, 1,
                "probability that a call of a prototype method can use a form "
                "without a receiver, for example f()(x)");
REDLINE_TUNABLE(kResultCalleeInnerGuardChance,
                "generators.ResultCallee.inner_guard_chance", 0.4, 0, 1,
                "probability that each call of a result is in a try statement "
                "of its own");
REDLINE_TUNABLE(kResultCalleeMaxRounds, "generators.ResultCallee.max_rounds", 3,
                1, 64, "most calls of the function that uses the results");
REDLINE_TUNABLE(kResultCalleeOptimizeChance,
                "generators.ResultCallee.optimize_chance", 0.6, 0, 1,
                "probability that the function that uses the results is "
                "optimized between two calls");
REDLINE_TUNABLE(kResultCalleeTurbofanChance,
                "generators.ResultCallee.turbofan_chance", 0.5, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");

// A function value that a helper returns.
struct ReturnedFunction {
  Expression* value = nullptr;
  bool construct = false;  // a class: a call needs `new`
  // The signature, if the value is a builtin function.
  CodeGen::BuiltinValue builtin;
  bool is_builtin() const { return builtin.expression != nullptr; }
};

// A function value for code at `at`. With `construct`, it is a class.
ReturnedFunction NewReturnedFunction(GenContext& at, std::string_view captured,
                                     bool construct) {
  Random& r = at.rng();
  CodeGen cg(at);
  ReturnedFunction result;
  result.construct = construct;
  enum Source { kClosure, kBuiltin, kVisible };
  Source source = static_cast<Source>(
      r.Weighted({kResultCalleeClosureWeight(), kResultCalleeBuiltinWeight(),
                  kResultCalleeVisibleWeight()}));
  if (construct && source == kBuiltin) {
    source = kClosure;
  }
  if (source == kBuiltin) {
    result.builtin = cg.BuiltinFunctionValue();
    result.value = result.builtin.expression;
  } else if (source == kVisible) {
    const JsType type = construct ? JsType::kClass : JsType::kFunction;
    if (!construct && r.Coin()) {
      result.value = cg.VisibleMethod();
    }
    if (result.value == nullptr && cg.HasVariable(type)) {
      result.value = cg.Variable(type);
    }
  }
  if (result.value == nullptr) {
    std::vector<ClosureKind> kinds;
    for (ClosureKind kind : kClosureKinds) {
      if (IsClass(kind) == construct) {
        kinds.push_back(kind);
      }
    }
    result.value = NewClosure(at, r.Pick(kinds), captured);
  }
  if (r.Chance(kResultCalleeBoundChance())) {
    result.value = cg.BoundFunction(
        result.value, result.is_builtin() ? &result.builtin : nullptr);
  }
  return result;
}

// Calls whose callee is the result of another call: `f()(x)`,
// `o.m().call(r, x)`, `new (f())(x)`. The helper returns a closure, a class, a
// builtin function, a method or a bound function. Thus a compiler learns the
// target of the second call only after it inlines the first one.
GEN(ResultCallee) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  // The code runs all functions that it makes.
  HideEnclosingFunctionsScope hide(ctx);
  // The helper: a function, an arrow function or a method.
  const std::string_view selector = ctx.builder.FreshName("k");
  enum HelperKind { kFunction, kArrow, kMethod };
  const HelperKind helper_kind = r.Pick({kFunction, kArrow, kMethod});
  GenContext helper_ctx = ctx.Nested(true, helper_kind == kArrow, false, false);
  if (helper_kind == kMethod) {
    helper_ctx.syntax.in_method = true;
  }
  helper_ctx.Declare(selector, JsType::kUnknown);
  CodeGen helper_cg(helper_ctx);
  Statements helper_body = helper_cg.Body(
      helper_ctx, r.SmallCount(kResultCalleeMaxHelperStatements.AsInt()));
  const ReturnedFunction target =
      NewReturnedFunction(helper_ctx, selector,
                          /*construct=*/r.Chance(kResultCalleeClassChance()));
  Expression* returned = target.value;
  if (r.Chance(kResultCalleeAlternativeChance())) {
    returned = mk::Cond(
        t, mk::Id(t, selector), returned,
        NewReturnedFunction(helper_ctx, selector, target.construct).value);
  }
  helper_body.push_back(mk::Return(t, returned));

  std::vector<std::string_view> prepared;
  const std::string_view helper =
      ctx.builder.FreshName(helper_kind == kMethod ? "o" : "get");
  std::string_view method;
  if (helper_kind == kFunction) {
    out->push_back(
        mk::FunctionDecl(t, helper, {selector}, std::move(helper_body)));
    prepared.push_back(helper);
  } else if (helper_kind == kArrow) {
    out->push_back(
        mk::Const(t, helper, mk::Arrow(t, {selector}, std::move(helper_body))));
    prepared.push_back(helper);
  } else {
    method = RandomMemberMethodName(r);
    bool computed = false;
    Expression* key = LiteralKey(t, method, &computed);
    Property* property = mk::Prop(
        t, key, mk::Function(t, "", {selector}, std::move(helper_body)),
        computed);
    property->method = true;
    Expression* object = mk::Object(t, {property});
    RecordDeclaredKeys(ctx, helper, object);
    out->push_back(mk::Const(t, helper, object));
  }

  // The function that calls the results.
  const std::string_view user = ctx.builder.FreshName("use");
  const std::string_view receiver = ctx.builder.FreshName("r");
  const std::string_view value = ctx.builder.FreshName("x");
  GenContext nested = ctx.Nested(true, false, false, false);
  nested.Declare(receiver, JsType::kUnknown);
  nested.Declare(value, JsType::kUnknown);
  CodeGen inner(nested);
  const bool inner_guard = r.Chance(kResultCalleeInnerGuardChance());
  Statements body;
  const int sites = 1 + r.SmallCount(kResultCalleeMaxSites.AsInt() - 1);
  for (int i = 0; i < sites; i++) {
    Statements more =
        inner.Body(nested, r.SmallCount(kResultCalleeMaxStatements.AsInt()));
    body.insert(body.end(), more.begin(), more.end());
    std::vector<Expression*> helper_args = {
        r.Coin() ? static_cast<Expression*>(mk::Id(t, value))
                 : inner.Boolean()};
    Expression* callee =
        helper_kind == kMethod
            ? mk::Call(t, inner.Property(mk::Id(t, helper), method),
                       std::move(helper_args))
            : mk::Call(t, mk::Id(t, helper), std::move(helper_args));
    Expression* this_arg = mk::Id(t, receiver);
    std::vector<Expression*> args;
    if (target.is_builtin()) {
      args = inner.Arguments(target.builtin.function);
      if (!args.empty() && !args[0]->Is<SpreadElement>() &&
          r.Chance(kResultCalleeParameterChance())) {
        args[0] = mk::Id(t, value);
      }
      if (target.builtin.receiver != JsType::kUnknown &&
          !r.Chance(kResultCalleeParameterChance())) {
        if (Expression* e = inner.Instance(target.builtin.receiver)) {
          this_arg = e;
        }
      }
    } else {
      args = inner.Arguments(0, kResultCalleeMaxArguments.AsInt() - 1);
      args.insert(args.begin(), mk::Id(t, value));
    }
    CallForm form = RandomCallForm(r, target.construct);
    if (target.builtin.receiver != JsType::kUnknown &&
        !r.Chance(kResultCalleeNoReceiverChance())) {
      form =
          r.Pick({CallForm::kCall, CallForm::kApply, CallForm::kReflectApply});
    }
    Expression* call =
        CallInForm(inner, form, callee, this_arg, std::move(args));
    if (i == sites - 1) {
      Statement* result = mk::Return(t, call);
      body.push_back(inner_guard ? Guarded(ctx, result) : result);
    } else if (inner_guard) {
      for (Statement* s : inner.DeclareGuarded(call, JsType::kUnknown)) {
        body.push_back(s);
      }
    } else {
      body.push_back(inner.Declare(call, JsType::kUnknown));
    }
  }
  out->push_back(mk::FunctionDecl(t, user, {receiver, value}, std::move(body)));
  prepared.push_back(user);

  // The same arguments for each call give stable feedback. They have the types
  // of the signature of a builtin.
  auto declare_argument = [&](Expression* init) {
    for (Statement* s : cg.DeclareGuarded(init, JsType::kUnknown)) {
      out->push_back(s);
    }
    return ctx.visible.front().name;
  };
  Expression* first_argument = nullptr;
  if (target.is_builtin()) {
    std::vector<Expression*> typed = cg.Arguments(target.builtin.function);
    if (!typed.empty() && !typed[0]->Is<SpreadElement>()) {
      first_argument = typed[0];
    }
  }
  const std::string_view argument = declare_argument(
      first_argument != nullptr ? first_argument
                                : cg.Value(JsType::kUnknown, 1));
  Expression* first_receiver = target.builtin.receiver != JsType::kUnknown
                                   ? cg.Instance(target.builtin.receiver)
                                   : nullptr;
  const std::string_view receiver_value = declare_argument(
      first_receiver != nullptr ? first_receiver : cg.ObjectLike());
  EmitRounds(
      ctx, cg,
      {kResultCalleeOptimizeChance(), kResultCalleeTurbofanChance(),
       kResultCalleeMaxRounds.AsInt()},
      user, prepared,
      [&]() {
        out->push_back(Guarded(ctx, cg.Stmt(mk::Call(t, mk::Id(t, user),
                                                     {mk::Id(t, receiver_value),
                                                      mk::Id(t, argument)}))));
      },
      out);
  // The functions become visible here, as in ClosureCalls.
  if (helper_kind == kMethod) {
    ctx.Declare(helper, JsType::kObject, /*is_constant=*/true);
  } else {
    ctx.Declare(helper, JsType::kFunction,
                /*is_constant=*/helper_kind == kArrow);
    ctx.builder.RecordInfo(helper).returns_function = !target.construct;
  }
  ctx.Declare(user, JsType::kFunction);
  return true;
}

#undef GEN

}  // namespace

std::vector<ShapesGenerator> CallGenerators() {
  return {
      {"ClosureCalls",
       "function make(k) { return class {...} }; site(make(1), v) with calls "
       "and new on the closures",
       1, kRecursive, GenClosureCalls},
      {"ResultCallee",
       "f()(x), o.m().call(r, x), new (f())(x): the callee is the result of a "
       "call",
       1, kRecursive, GenResultCallee},
  };
}

}  // namespace redline
