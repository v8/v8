// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/typing_generators.h"

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/known_keys.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/generators/api_generators.h"
#include "experimental/redline/generators/call_generators.h"

namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

// --- helpers
// -------------------------------------------------------------------

ArgumentLists::ArgumentLists(CodeGen& cg, Maker make, int max_lists)
    : cg_(cg),
      make_(std::move(make)),
      max_lists_(static_cast<size_t>(std::max(max_lists, 1))) {}

std::vector<Expression*> ArgumentLists::Copy(
    const std::vector<Expression*>& list) {
  std::vector<Expression*> copy;
  copy.reserve(list.size());
  for (const Expression* e : list) {
    copy.push_back(cg_.tree()->Clone(e));
  }
  return copy;
}

std::vector<Expression*> ArgumentLists::Next(double reuse_chance) {
  Random& r = cg_.rng();
  if (lists_.empty() ||
      (lists_.size() < max_lists_ && !r.Chance(reuse_chance))) {
    lists_.push_back(make_());
    // The stored list stays unused in the tree: each call gets a copy.
    return Copy(lists_.back());
  }
  return Copy(lists_[r.Index(lists_.size())]);
}

std::vector<Expression*> ArgumentLists::OtherTypes() {
  std::vector<Expression*> result;
  if (lists_.empty()) {
    return result;
  }
  static const JsType kTypes[] = {
      JsType::kNumber, JsType::kString,  JsType::kBoolean, JsType::kObject,
      JsType::kArray,  JsType::kNullish, JsType::kBigInt,  JsType::kFunction};
  Random& r = cg_.rng();
  for (const Expression* arg : lists_.front()) {
    const JsType old_type = ArgumentType(cg_.ctx(), arg);
    JsType type = old_type;
    while (type == old_type) {
      type = kTypes[r.Index(sizeof(kTypes) / sizeof(kTypes[0]))];
    }
    result.push_back(cg_.Value(type, 1));
  }
  return result;
}

JsType ArgumentType(const GenContext& ctx, const Expression* argument) {
  if (auto* id = argument->As<Identifier>()) {
    for (const Variable& v : ctx.visible) {
      if (v.name == id->name) {
        return v.type;
      }
    }
  }
  return ctx.builder.GuessExpressionType(argument);
}

Expression* JitTarget::Call(Tree* t, std::vector<Expression*> args) const {
  if (max_args >= 0 && args.size() > static_cast<size_t>(max_args)) {
    args.resize(static_cast<size_t>(max_args));
  }
  if (construct) {
    return mk::New(t, mk::Id(t, name), std::move(args));
  }
  if (!method.empty()) {
    Expression* object = mk::Id(t, receiver);
    Expression* callee =
        IsIdentifierName(method)
            ? static_cast<Expression*>(mk::Member(t, object, method))
            : mk::Index(t, object, mk::Str(t, method));
    return mk::Call(t, callee, std::move(args));
  }
  if (!receiver.empty()) {
    args.insert(args.begin(), mk::Id(t, receiver));
    return mk::CallMethod(t, mk::Id(t, name), "call", std::move(args));
  }
  return mk::Call(t, mk::Id(t, name), std::move(args));
}

namespace {

// A function with a receiver that ReceiverJitTarget can pick.
struct ReceiverCandidate {
  enum class Kind { kMethod, kGetter, kSetter, kConstructor };
  std::string_view object;
  std::string_view key;  // empty for a constructor
  Kind kind = Kind::kMethod;
  bool on_prototype = false;  // an accessor of the prototype of `object`
};

// The class that `binding` names, or nullptr.
const ClassData* ClassOf(const Binding* binding) {
  Node* declaration = binding->declaration;
  if (declaration == nullptr) {
    return nullptr;
  }
  if (auto* cls = declaration->As<ClassDeclaration>()) {
    return cls;
  }
  if (auto* cls = declaration->As<ClassExpression>()) {
    return cls;
  }
  if (auto* declarator = declaration->As<VariableDeclarator>();
      declarator != nullptr && declarator->target == binding->identifier &&
      declarator->init != nullptr) {
    return declarator->init->As<ClassExpression>();
  }
  return nullptr;
}

// Adds the getters and setters among `members` (Property or
// MethodDefinition nodes) with a known key. For a class, only the static
// ones or only the ones of the instances.
void AddAccessors(Tree* t, std::string_view object,
                  const std::vector<Node*>& members, bool is_static,
                  bool on_prototype, std::vector<ReceiverCandidate>* out) {
  using Kind = ReceiverCandidate::Kind;
  for (const Node* member : members) {
    std::string_view key;
    Kind kind = Kind::kMethod;
    if (const auto* m = member->As<MethodDefinition>()) {
      if (m->is_static != is_static || (m->method_kind != MethodKind::kGet &&
                                        m->method_kind != MethodKind::kSet)) {
        continue;
      }
      key = KeyName(t, m->key, m->computed);
      kind = m->method_kind == MethodKind::kGet ? Kind::kGetter : Kind::kSetter;
    } else if (const auto* p = member->As<Property>()) {
      if (p->property_kind == PropertyKind::kInit) {
        continue;
      }
      key = KeyName(t, p->key, p->computed);
      kind = p->property_kind == PropertyKind::kGet ? Kind::kGetter
                                                    : Kind::kSetter;
    }
    if (!key.empty() && kind != Kind::kMethod) {
      out->push_back({object, key, kind, on_prototype});
    }
  }
}

}  // namespace

bool ReceiverJitTarget(GenContext& ctx, std::vector<Statement*>* out,
                       JitTarget* target) {
  using Kind = ReceiverCandidate::Kind;
  Tree* t = ctx.tree();
  Builder& b = ctx.builder;
  std::vector<ReceiverCandidate> candidates;
  for (const Variable& v : ctx.visible) {
    // The value of an assigned variable may have none of these functions.
    if (v.name == "arguments" || v.name == "eval" ||
        (v.binding != nullptr && v.binding->assigned)) {
      continue;
    }
    if (v.type == JsType::kClass) {
      candidates.push_back({v.name, {}, Kind::kConstructor, false});
    }
    // Methods: of an object literal, static methods of a class, methods of
    // an instance of a known class.
    if (const BindingInfo* info = b.InfoOf(v)) {
      for (const KnownKey& key : info->keys) {
        if (!key.on_instance && key.arity >= 0) {
          candidates.push_back({v.name, key.name, Kind::kMethod, false});
        }
      }
    }
    if (v.binding == nullptr) {
      continue;
    }
    if (const ClassData* cls = ClassOf(v.binding)) {
      AddAccessors(t, v.name, cls->body->members, /*is_static=*/true, false,
                   &candidates);
      continue;
    }
    const auto* declarator =
        v.binding->declaration != nullptr
            ? v.binding->declaration->As<VariableDeclarator>()
            : nullptr;
    const Expression* init =
        declarator != nullptr && declarator->target == v.binding->identifier
            ? declarator->init
            : nullptr;
    if (init == nullptr) {
      continue;
    }
    if (const auto* object = init->As<ObjectExpression>()) {
      AddAccessors(t, v.name, object->properties, false, false, &candidates);
    } else if (const auto* construct = init->As<NewExpression>()) {
      const auto* callee = construct->callee->As<Identifier>();
      const Binding* binding =
          callee != nullptr ? b.scopes().BindingOf(callee) : nullptr;
      if (const ClassData* cls =
              binding != nullptr ? ClassOf(binding) : nullptr) {
        AddAccessors(t, v.name, cls->body->members, /*is_static=*/false,
                     /*on_prototype=*/true, &candidates);
      }
    }
  }
  if (candidates.empty()) {
    return false;
  }
  const ReceiverCandidate& c = candidates[ctx.rng().Index(candidates.size())];
  *target = JitTarget();
  if (c.kind == Kind::kConstructor) {
    target->name = c.object;
    target->construct = true;
    return true;
  }
  Expression* object = mk::Id(t, c.object);
  Expression* function = nullptr;
  if (c.kind == Kind::kMethod) {
    function = IsIdentifierName(c.key)
                   ? static_cast<Expression*>(mk::Member(t, object, c.key))
                   : mk::Index(t, object, mk::Str(t, c.key));
    target->method = c.key;
  } else {
    // Object.getOwnPropertyDescriptor(o, "k").get, with the prototype of o
    // for an accessor of a class instance.
    Expression* holder =
        c.on_prototype
            ? mk::CallMethod(t, mk::Id(t, "Object"), "getPrototypeOf", {object})
            : object;
    function = mk::Member(
        t,
        mk::CallMethod(t, mk::Id(t, "Object"), "getOwnPropertyDescriptor",
                       {holder, mk::Str(t, c.key)}),
        c.kind == Kind::kGetter ? "get" : "set");
    target->max_args = c.kind == Kind::kGetter ? 0 : 1;
  }
  target->name = b.FreshName("jit");
  target->receiver = c.object;
  out->push_back(mk::Const(t, target->name, function));
  // Not a plain function: a call without the receiver can throw.
  ctx.Declare(target->name, JsType::kUnknown, /*is_constant=*/true);
  return true;
}

REDLINE_TUNABLE(kIterableMaxLength, "generators.Iterable.max_length", 4, 1, 64,
                "most values of a new Map, Set, generator or custom iterable "
                "that a destructuring source makes");

namespace {

// `{[Symbol.iterator]: function() { let i = 0; return {next: function() {
// return {done: i >= n, value: i++}; }}; }}`: a custom iterable with a
// counter (Fuzzilli's IteratorGenerator, CodeGenerators.swift:3550).
// The hooks can be other callables that still run these functions, because
// the user of the iterable is often not in a try statement.
Expression* CustomIterable(GenContext& ctx, CodeGen& cg, int length) {
  Tree* t = ctx.tree();
  std::string_view counter = ctx.builder.FreshName("i");
  Expression* result = mk::Object(
      t, {mk::Prop(t, "done",
                   mk::Binary(t, BinaryOp::kGreaterThanEq, mk::Id(t, counter),
                              mk::Num(t, static_cast<double>(length)))),
          mk::Prop(
              t, "value",
              mk::Update(t, UpdateOp::kIncrement, false, mk::Id(t, counter)))});
  Expression* next =
      cg.HookCallable(mk::Function(t, "", {}, {mk::Return(t, result)}),
                      CodeGen::HookResult("next"), CodeGen::HookWork::kKeep);
  Expression* iterator = mk::Object(t, {mk::Prop(t, "next", next)});
  Expression* method = cg.HookCallable(
      mk::Function(
          t, "", {},
          {mk::Let(t, counter, mk::Num(t, 0)), mk::Return(t, iterator)}),
      CodeGen::HookResult("iterator"), CodeGen::HookWork::kKeep);
  return mk::Object(
      t, {mk::Prop(t, mk::Member(t, mk::Id(t, "Symbol"), "iterator"), method,
                   /*computed=*/true)});
}

}  // namespace

Expression* IterableSource(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  const int length = 1 + r.SmallCount(kIterableMaxLength.AsInt() - 1);
  switch (r.Index(9)) {
    case 0:
      if (Identifier* v = cg.Variable(JsType::kArray)) {
        return v;
      }
      break;
    case 1:
      if (Identifier* v = cg.Variable(JsType::kString)) {
        return v;
      }
      break;
    case 2:
      if (Identifier* v = cg.Variable(r.Coin() ? JsType::kMap : JsType::kSet)) {
        return r.Coin() ? static_cast<Expression*>(v)
                        : mk::CallMethod(
                              t, v, r.Pick({"entries", "keys", "values"}), {});
      }
      break;
    case 3:
      if (Identifier* v = cg.Variable(JsType::kTypedArray)) {
        return v;
      }
      break;
    case 4: {
      // new Map([[k, v], ...])
      std::vector<Expression*> entries;
      for (int i = 0; i < length; i++) {
        entries.push_back(mk::Array(
            t, {cg.Value(JsType::kUnknown, 1), cg.Value(JsType::kUnknown, 1)}));
      }
      return mk::New(t, mk::Id(t, "Map"), {mk::Array(t, std::move(entries))});
    }
    case 5:
      return mk::New(t, mk::Id(t, "Set"), {cg.ArrayLiteral(1)});
    case 6: {
      // A generator object of a function that yields some values.
      std::vector<Statement*> body;
      for (int i = 0; i < length; i++) {
        body.push_back(
            mk::ExprStmt(t, mk::Yield(t, cg.Value(JsType::kUnknown, 1))));
      }
      return mk::Call(t, mk::Function(t, "", {}, std::move(body), false, true),
                      {});
    }
    case 7:
      return CustomIterable(ctx, cg, length);
    default:
      break;
  }
  return cg.ArrayLiteral(1);
}

namespace {

using Statements = std::vector<Statement*>;

// Generators share one signature. Not every generator needs every argument.
#define GEN(name)                                  \
  bool Gen##name([[maybe_unused]] GenContext& ctx, \
                 [[maybe_unused]] CodeGen& cg, Statements* out)

Tree* T(GenContext& ctx) { return ctx.tree(); }

// A visible function, or a new function declaration (appended to `out`)
// if none is visible and the depth allows one. nullptr if neither exists.
// `*is_generator` tells if the function is a new generator function.
Identifier* ExistingOrNewFunction(GenContext& ctx, CodeGen& cg, Statements* out,
                                  bool* is_generator) {
  *is_generator = false;
  if (Identifier* f = cg.Variable(JsType::kFunction)) {
    return f;
  }
  Generator* declare = ctx.generators.Find("FunctionDecl");
  if (declare == nullptr || ctx.depth >= ctx.max_depth) {
    return nullptr;
  }
  Statements decl;
  if (!declare->Generate(ctx, &decl) || decl.empty()) {
    return nullptr;
  }
  auto* fn = decl.front()->As<FunctionDeclaration>();
  if (fn == nullptr || fn->name == nullptr) {
    return nullptr;
  }
  // Only the declaration: the loop makes the calls.
  out->push_back(fn);
  *is_generator = fn->is_generator;
  return mk::Id(T(ctx), fn->name->name);
}

// --- functions and JIT
// ---------------------------------------------------------

REDLINE_TUNABLE(kHotLoopIterations, "generators.HotLoop.iterations", 100, 2,
                10000, "iterations of the loop that calls the function");
REDLINE_TUNABLE(kHotLoopGuardChance, "generators.HotLoop.guard_chance", 0.5, 0,
                1,
                "probability that the call is in a try block whose handler "
                "ends the loop, so that an exception does not end the program");
REDLINE_TUNABLE(kHotLoopReceiverChance, "generators.HotLoop.receiver_chance",
                0.3, 0, 1,
                "probability that the loop calls a method, accessor or class "
                "constructor of a visible variable rather than a function");

// Fuzzilli's ForceJITCompilationThroughLoopGenerator
// (V8CommonProfile.swift:142-151). A loop calls an existing function many
// times with the same arguments. The function then gets stable feedback,
// and the JIT tiers compile it without a %Optimize... call.
GEN(HotLoop) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  JitTarget jit;
  if (!r.Chance(kHotLoopReceiverChance()) ||
      !ReceiverJitTarget(ctx, out, &jit)) {
    Identifier* f = ExistingOrNewFunction(ctx, cg, out, &jit.is_generator);
    if (f == nullptr) {
      return false;
    }
    jit.name = f->name;
  }
  std::string_view counter = ctx.builder.FreshName("i");
  GenContext loop = ctx.Inner(true, false);
  loop.Declare(counter, JsType::kNumber, true);
  CodeGen lcg(loop);
  // One call expression: each iteration evaluates the same arguments.
  Expression* call =
      jit.Call(t, lcg.CallWithArguments(mk::Id(t, jit.name))->arguments);
  if (jit.is_generator) {
    // The call only makes the generator object. next() runs the body.
    call = mk::CallMethod(t, call, "next", {});
  }
  Statement* body = lcg.Stmt(call);
  if (r.Chance(kHotLoopGuardChance())) {
    // A function that throws once usually throws in each iteration, so
    // the handler ends the loop.
    body = mk::Try(t, {body}, ctx.builder.FreshName("e"), {mk::Break(t)});
  }
  out->push_back(mk::CountedLoop(
      t, counter, mk::Num(t, static_cast<double>(kHotLoopIterations.AsInt())),
      mk::Block(t, {body})));
  return true;
}

// --- destructuring
// -------------------------------------------------------------

// True if a variable that code may assign to is visible: Fuzzilli's
// reassigning generators need one (they use randomJsVariable()).
bool HasMutableVariable(const GenContext& ctx) {
  for (const Variable& v : ctx.visible) {
    if (!v.is_constant && v.name != "arguments" && v.name != "eval") {
      return true;
    }
  }
  return false;
}

// A key for an object pattern: a property name of the environment. Names
// like "Symbol.iterator" become computed keys, other names that are not
// identifiers become string keys.
Property* PatternProperty(GenContext& ctx, std::string_view name,
                          Expression* value) {
  Tree* t = ctx.tree();
  if (IsIdentifierName(name)) {
    return mk::Prop(t, name, value);
  }
  if (name.starts_with("Symbol.")) {
    return mk::Prop(t, mk::Member(t, mk::Id(t, "Symbol"), name.substr(7)),
                    value, /*computed=*/true);
  }
  return mk::Prop(t, mk::Str(t, name), value, /*computed=*/false);
}

// Names for the properties of an object pattern: the known keys of the
// source first, if any (Fuzzilli's randomProperty()), then names of the
// environment. No name is used twice.
std::vector<std::string_view> PatternKeys(GenContext& ctx, CodeGen& cg,
                                          const Expression* source, int count) {
  std::vector<std::string_view> known;
  if (auto* id = source->As<Identifier>()) {
    if (const BindingInfo* info = ctx.InfoOf(id->name)) {
      for (const KnownKey& key : info->keys) {
        known.push_back(key.name);
      }
    }
  }
  std::vector<std::string_view> keys;
  for (int i = 0; i < count; i++) {
    std::string_view name = !known.empty() && ctx.rng().Coin()
                                ? ctx.rng().Pick(known)
                                : cg.PropertyName();
    if (name != "__proto__" &&
        std::find(keys.begin(), keys.end(), name) == keys.end()) {
      keys.push_back(name);
    }
  }
  return keys;
}

REDLINE_TUNABLE(
    kDestructuringAssignArrayChance,
    "generators.DestructuringAssign.array_chance", 0.5, 0, 1,
    "probability of an array pattern rather than an object pattern");
REDLINE_TUNABLE(kDestructuringAssignMaxElements,
                "generators.DestructuringAssign.max_elements", 5, 1, 16,
                "most elements and holes of an array pattern");
REDLINE_TUNABLE(kDestructuringAssignElementChance,
                "generators.DestructuringAssign.element_chance", 0.7, 0, 1,
                "probability that an element of an array pattern has a target "
                "rather than a hole");
REDLINE_TUNABLE(kDestructuringAssignMaxProperties,
                "generators.DestructuringAssign.max_properties", 3, 1, 16,
                "most properties of an object pattern");
REDLINE_TUNABLE(kDestructuringAssignRestChance,
                "generators.DestructuringAssign.rest_chance", 0.33, 0, 1,
                "probability that the pattern ends with a ...rest target");
REDLINE_TUNABLE(kDestructuringAssignDefaultChance,
                "generators.DestructuringAssign.default_chance", 0.2, 0, 1,
                "probability that a target gets a default value");

// Fuzzilli's DestructArrayAndReassignGenerator and
// DestructObjectAndReassignGenerator (CodeGenerators.swift:2508, :2547).
// A destructuring assignment stores into existing variables and members:
// `[a, o.p, , ...r] = iterable;` or `({x: a, y: o[k], ...r} = obj);`.
GEN(DestructuringAssign) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  if (!HasMutableVariable(ctx)) {
    return false;
  }
  auto target = [&]() -> Expression* {
    Expression* e = cg.Target();
    if (r.Chance(kDestructuringAssignDefaultChance())) {
      e = mk::WithDefault(t, e, cg.Value(JsType::kUnknown, 1));
    }
    return e;
  };
  bool has_target = false;
  Expression* pattern = nullptr;
  Expression* source = nullptr;
  if (r.Chance(kDestructuringAssignArrayChance())) {
    auto* array = t->New<ArrayPattern>();
    const int count = static_cast<int>(
        r.Index(static_cast<size_t>(kDestructuringAssignMaxElements.AsInt())));
    for (int i = 0; i < count; i++) {
      if (r.Chance(kDestructuringAssignElementChance())) {
        array->elements.push_back(target());
        has_target = true;
      } else {
        array->elements.push_back(nullptr);
      }
    }
    if (has_target && r.Chance(kDestructuringAssignRestChance())) {
      array->elements.push_back(mk::Rest(t, cg.Target()));
    }
    pattern = array;
    source = IterableSource(ctx, cg);
  } else {
    auto* object = t->New<ObjectPattern>();
    source = cg.ObjectLike();
    const int count =
        1 + r.SmallCount(kDestructuringAssignMaxProperties.AsInt() - 1);
    for (std::string_view key : PatternKeys(ctx, cg, source, count)) {
      object->properties.push_back(PatternProperty(ctx, key, target()));
      has_target = true;
    }
    if (r.Chance(kDestructuringAssignRestChance())) {
      object->properties.push_back(mk::Rest(t, cg.Target()));
    }
    pattern = object;
  }
  out->push_back(cg.Stmt(mk::Assign(t, pattern, source)));
  return true;
}

REDLINE_TUNABLE(kForOfPatternMaxStatements,
                "generators.ForOfPattern.max_statements", 3, 1, 64,
                "most statements in the loop body");
REDLINE_TUNABLE(
    kForOfPatternObjectChance, "generators.ForOfPattern.object_chance", 0.4, 0,
    1, "probability of an object pattern rather than an array pattern");
REDLINE_TUNABLE(kForOfPatternAssignChance,
                "generators.ForOfPattern.assign_chance", 0.2, 0, 1,
                "probability that the loop head assigns to existing targets "
                "rather than declaring new variables");
REDLINE_TUNABLE(kForOfPatternForInChance,
                "generators.ForOfPattern.for_in_chance", 0.15, 0, 1,
                "probability of a for-in loop: its array pattern splits each "
                "key string");
REDLINE_TUNABLE(kForOfPatternAwaitChance,
                "generators.ForOfPattern.await_chance", 0.2, 0, 1,
                "probability of for await when in an async function");
REDLINE_TUNABLE(kForOfPatternMaxElements,
                "generators.ForOfPattern.max_elements", 4, 1, 16,
                "most elements and holes of an array pattern");
REDLINE_TUNABLE(kForOfPatternElementChance,
                "generators.ForOfPattern.element_chance", 0.8, 0, 1,
                "probability that an element of an array pattern has a target "
                "rather than a hole");
REDLINE_TUNABLE(kForOfPatternMaxProperties,
                "generators.ForOfPattern.max_properties", 3, 1, 16,
                "most properties of an object pattern");
REDLINE_TUNABLE(kForOfPatternRestChance, "generators.ForOfPattern.rest_chance",
                0.2, 0, 1,
                "probability that the pattern ends with a ...rest target");
REDLINE_TUNABLE(kForOfPatternDefaultChance,
                "generators.ForOfPattern.default_chance", 0.2, 0, 1,
                "probability that a target gets a default value");

// A source whose elements an array pattern can destructure. Its elements
// are iterable themselves: pairs of a Map or of entries(), arrays, or the
// characters of a string.
Expression* PairsSource(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  switch (r.Index(5)) {
    case 0:
      if (Identifier* v = cg.Variable(JsType::kMap)) {
        return v;
      }
      break;
    case 1:
      if (Identifier* v = cg.Variable(JsType::kString)) {
        return v;
      }
      break;
    case 2: {
      Expression* holder = cg.Variable(JsType::kArray);
      if (holder == nullptr) {
        holder = cg.Variable(JsType::kSet);
      }
      if (holder != nullptr) {
        return mk::CallMethod(t, holder, "entries", {});
      }
      break;
    }
    case 3:
      return mk::CallMethod(t, mk::Id(t, "Object"), "entries",
                            {cg.ObjectLike()});
    default:
      break;
  }
  // [[v, v], [v], ...]
  std::vector<Expression*> rows;
  const int length = 1 + r.SmallCount(kIterableMaxLength.AsInt() - 1);
  for (int i = 0; i < length; i++) {
    rows.push_back(cg.ArrayLiteral(1));
  }
  return mk::Array(t, std::move(rows));
}

// A source whose elements an object pattern can destructure: elements that
// are not null or undefined.
Expression* ObjectsSource(GenContext& ctx, CodeGen& cg) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  if (r.Coin()) {
    if (Identifier* v = cg.Variable(JsType::kString)) {
      return v;
    }
  }
  if (r.Coin()) {
    return PairsSource(ctx, cg);
  }
  std::vector<Expression*> objects;
  const int length = 1 + r.SmallCount(kIterableMaxLength.AsInt() - 1);
  for (int i = 0; i < length; i++) {
    objects.push_back(cg.ObjectLiteral(1));
  }
  return mk::Array(t, std::move(objects));
}

// Fuzzilli's ForOfWithArrayDestructLoop and ForOfWithObjectDestructLoop
// generators and their for-await versions (CodeGenerators.swift:2956-2974,
// :194-254). The head of a for-of (sometimes for-in) loop is a pattern: it
// declares new variables, or it assigns to existing variables and members.
GEN(ForOfPattern) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const bool for_in = r.Chance(kForOfPatternForInChance());
  const bool object = !for_in && r.Chance(kForOfPatternObjectChance());
  const bool assign =
      HasMutableVariable(ctx) && r.Chance(kForOfPatternAssignChance());
  const bool is_const = r.Coin();
  GenContext inner = ctx.Inner(true, false);
  // A target of the pattern: a new name for a declaration, or an existing
  // target for an assignment.
  auto target = [&](JsType type) -> Expression* {
    Expression* e = nullptr;
    if (assign) {
      e = cg.Target();
    } else {
      std::string_view name = ctx.builder.FreshName("d");
      inner.Declare(name, type, is_const);
      e = mk::Id(t, name);
    }
    if (r.Chance(kForOfPatternDefaultChance())) {
      e = mk::WithDefault(t, e, cg.Value(JsType::kUnknown, 1));
    }
    return e;
  };
  auto rest = [&](JsType type) -> Expression* {
    if (assign) {
      return mk::Rest(t, cg.Target());
    }
    std::string_view name = ctx.builder.FreshName("rest");
    inner.Declare(name, type, is_const);
    return mk::Rest(t, mk::Id(t, name));
  };
  Expression* pattern = nullptr;
  Expression* source = nullptr;
  if (object) {
    auto* p = t->New<ObjectPattern>();
    source = ObjectsSource(ctx, cg);
    const int count = 1 + r.SmallCount(kForOfPatternMaxProperties.AsInt() - 1);
    for (std::string_view key : PatternKeys(ctx, cg, source, count)) {
      p->properties.push_back(
          PatternProperty(ctx, key, target(JsType::kUnknown)));
    }
    if (r.Chance(kForOfPatternRestChance())) {
      p->properties.push_back(rest(JsType::kObject));
    }
    pattern = p;
  } else {
    auto* p = t->New<ArrayPattern>();
    source = for_in ? cg.ObjectLike() : PairsSource(ctx, cg);
    const int count =
        1 + static_cast<int>(
                r.Index(static_cast<size_t>(kForOfPatternMaxElements.AsInt())));
    bool has_target = false;
    for (int i = 0; i < count; i++) {
      if (r.Chance(kForOfPatternElementChance()) || i == count - 1) {
        p->elements.push_back(
            target(for_in ? JsType::kString : JsType::kUnknown));
        has_target = true;
      } else {
        p->elements.push_back(nullptr);
      }
    }
    if (has_target && r.Chance(kForOfPatternRestChance())) {
      p->elements.push_back(rest(JsType::kArray));
    }
    pattern = p;
  }
  CodeGen icg(inner);
  Statement* body = mk::Block(
      t, icg.Body(inner,
                  1 + r.SmallCount(kForOfPatternMaxStatements.AsInt() - 1)));
  Node* left = pattern;
  if (!assign) {
    VariableDeclaration* decl = mk::Declare(
        t, is_const ? VariableKind::kConst : VariableKind::kLet, "x", nullptr);
    decl->declarations[0]->target = pattern;
    left = decl;
  }
  if (for_in) {
    auto* loop = t->New<ForInStatement>();
    loop->left = left;
    loop->right = source;
    loop->body = body;
    out->push_back(loop);
    return true;
  }
  auto* loop = t->New<ForOfStatement>();
  loop->left = left;
  loop->right = source;
  loop->body = body;
  loop->is_await = ctx.syntax.in_async && !ctx.syntax.in_static_block &&
                   r.Chance(kForOfPatternAwaitChance());
  out->push_back(loop);
  return true;
}

// --- scopes
// ----------------------------------------------------------------------

// Fuzzilli's NamedVariableGenerator (CodeGenerators.swift:1650): let and
// const declarations over a small shared pool of names. At depth 0, there
// are also var declarations and implicit globals, and a declaration can
// shadow or redeclare a variable of the tree. Nested blocks do not shadow
// visible variables.
GEN(SharedNameDecl) {
  Expression* init = cg.Value(JsType::kUnknown, 1);
  Statement* s = cg.SharedNameStatement(init, ArgumentType(ctx, init));
  if (s == nullptr) {
    return false;
  }
  out->push_back(s);
  return true;
}

REDLINE_TUNABLE(kSharedStoreMaxTargets, "generators.SharedStore.max_targets", 4,
                2, 16, "most variables that get the same value");
REDLINE_TUNABLE(kSharedStoreVisibleChance,
                "generators.SharedStore.visible_chance", 0.25, 0, 1,
                "probability that a target is a visible variable of the "
                "script scope instead of a new one");
REDLINE_TUNABLE(kSharedStoreVarWeight, "generators.SharedStore.var_weight", 1,
                0, 100, "relative weight of a new var declaration as a target");
REDLINE_TUNABLE(kSharedStoreLetWeight, "generators.SharedStore.let_weight", 2,
                0, 100, "relative weight of a new let declaration as a target");
REDLINE_TUNABLE(kSharedStoreGlobalWeight,
                "generators.SharedStore.global_weight", 1, 0, 100,
                "relative weight of a new property of globalThis as a target");
REDLINE_TUNABLE(kSharedStoreUninitializedChance,
                "generators.SharedStore.uninitialized_chance", 0.1, 0, 1,
                "probability that a new declaration has no initializer");
REDLINE_TUNABLE(kSharedStoreNumbersChance,
                "generators.SharedStore.numbers_chance", 0.6, 0, 1,
                "probability that all values are numbers");
REDLINE_TUNABLE(kSharedStoreSmallIntMax, "generators.SharedStore.small_int_max",
                100, 1, 1 << 29,
                "largest absolute value of a small integer value");
REDLINE_TUNABLE(kSharedStoreChainWeight, "generators.SharedStore.chain_weight",
                2, 0, 100,
                "relative weight of one chained assignment (a = b = v)");
REDLINE_TUNABLE(kSharedStoreSequenceWeight,
                "generators.SharedStore.sequence_weight", 2, 0, 100,
                "relative weight of consecutive assignments (a = v; b = v)");
REDLINE_TUNABLE(kSharedStoreMixedWeight, "generators.SharedStore.mixed_weight",
                1, 0, 100,
                "relative weight of chained assignments after each other");
REDLINE_TUNABLE(kSharedStoreCompoundChance,
                "generators.SharedStore.compound_chance", 0.15, 0, 1,
                "probability that the innermost assignment of a chain is a "
                "compound assignment (a = b += v)");
REDLINE_TUNABLE(kSharedStoreReadChance, "generators.SharedStore.read_chance",
                0.2, 0, 1,
                "probability that the function reads a target between two "
                "assignments");
REDLINE_TUNABLE(kSharedStoreBranchChance,
                "generators.SharedStore.branch_chance", 0.2, 0, 1,
                "probability that the assignments are in an if statement");
REDLINE_TUNABLE(kSharedStoreLoopChance, "generators.SharedStore.loop_chance",
                0.2, 0, 1, "probability that the assignments are in a loop");
REDLINE_TUNABLE(kSharedStoreMaxIterations,
                "generators.SharedStore.max_iterations", 4, 1, 1000,
                "most iterations of the loop around the assignments");
REDLINE_TUNABLE(kSharedStoreMaxStatements,
                "generators.SharedStore.max_statements", 1, 0, 16,
                "most generated statements before the assignments");
REDLINE_TUNABLE(kSharedStoreReaderChance,
                "generators.SharedStore.reader_chance", 0.5, 0, 1,
                "probability of a second function that only reads the targets");
REDLINE_TUNABLE(kSharedStoreMaxRounds, "generators.SharedStore.max_rounds", 4,
                1, 64, "most rounds of calls of the functions");
REDLINE_TUNABLE(kSharedStoreSameKindChance,
                "generators.SharedStore.same_kind_chance", 0.6, 0, 1,
                "probability that the value of a call has the number "
                "representation or type of the first call");
REDLINE_TUNABLE(kSharedStoreOptimizeChance,
                "generators.SharedStore.optimize_chance", 0.6, 0, 1,
                "probability that one of the functions is optimized between "
                "two rounds");
REDLINE_TUNABLE(kSharedStoreTurbofanChance,
                "generators.SharedStore.turbofan_chance", 0.5, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");

// The number representations that V8 tracks for a variable, and all other
// types.
enum class ValueKind {
  kSmallInteger,
  kInt32,
  kLargeInteger,
  kFraction,
  kSpecialNumber,
  kOther,
};

ValueKind RandomValueKind(Random& r, bool numbers_only) {
  return numbers_only ? r.Pick({ValueKind::kSmallInteger, ValueKind::kInt32,
                                ValueKind::kLargeInteger, ValueKind::kFraction,
                                ValueKind::kSpecialNumber})
                      : r.Pick({ValueKind::kSmallInteger, ValueKind::kInt32,
                                ValueKind::kFraction, ValueKind::kOther,
                                ValueKind::kOther});
}

// A literal of the kind.
Expression* ValueOfKind(CodeGen& cg, ValueKind kind) {
  Random& r = cg.rng();
  Tree* t = cg.tree();
  const int64_t small = kSharedStoreSmallIntMax.AsInt();
  switch (kind) {
    case ValueKind::kSmallInteger:
      return mk::Num(t, static_cast<double>(r.Range(-small, small)));
    case ValueKind::kInt32:
      return cg.Int32();
    case ValueKind::kLargeInteger: {
      // An integer without an int32 representation.
      const double magnitude =
          static_cast<double>(r.Range(int64_t{1} << 31, int64_t{1} << 53));
      return mk::Num(t, r.Coin() ? magnitude : -magnitude - 1);
    }
    case ValueKind::kFraction:
      return mk::Num(t, static_cast<double>(r.Range(-small, small)) + 0.5);
    case ValueKind::kSpecialNumber:
      return mk::Num(t, r.Pick({-0.0, std::numeric_limits<double>::quiet_NaN(),
                                std::numeric_limits<double>::infinity(),
                                -std::numeric_limits<double>::infinity()}));
    case ValueKind::kOther:
      return cg.Literal(
          r.Pick({JsType::kString, JsType::kBoolean, JsType::kNullish,
                  JsType::kBigInt, JsType::kObject, JsType::kArray}));
  }
  return cg.Number();
}

// True if a loop of the program reads the variable in its test, or if the head
// of a for statement declares it. A write to such a variable can make the loop
// endless.
bool ControlsLoop(GenContext& ctx, const Binding* binding) {
  auto in_loop_head = [&](Node* node, bool declares) {
    for (Node* parent = ctx.builder.ParentOf(node); parent != nullptr;
         node = parent, parent = ctx.builder.ParentOf(parent)) {
      if (auto* loop = parent->As<ForStatement>()) {
        return node == loop->test || (declares && node == loop->init);
      }
      if (auto* loop = parent->As<WhileStatement>()) {
        return node == loop->test;
      }
      if (auto* loop = parent->As<DoWhileStatement>()) {
        return node == loop->test;
      }
      if (parent->IsStatement() && !parent->Is<VariableDeclaration>()) {
        return false;
      }
    }
    return false;
  };
  return std::any_of(binding->declarations.begin(), binding->declarations.end(),
                     [&](Identifier* id) { return in_loop_head(id, true); }) ||
         std::any_of(binding->references.begin(), binding->references.end(),
                     [&](Identifier* id) { return in_loop_head(id, false); });
}

// The visible let and var variables of the script scope, without the variables
// that control a loop.
std::vector<std::string_view> ScriptVariables(GenContext& ctx) {
  std::vector<std::string_view> names;
  for (const Variable& v : ctx.visible) {
    if (v.binding != nullptr && !v.is_constant && v.binding->scope != nullptr &&
        v.binding->scope->kind == ScopeKind::kScript &&
        (v.binding->kind == BindingKind::kLet ||
         v.binding->kind == BindingKind::kVar) &&
        ctx.FindVisible(v.name) == &v && !ControlsLoop(ctx, v.binding)) {
      names.push_back(v.name);
    }
  }
  return names;
}

// True if a new let or var declaration at the insertion point makes a variable
// of the script scope.
bool AtScriptScope(const GenContext& ctx) {
  if (ctx.depth != 0 || !ctx.slot.valid()) {
    return false;
  }
  if (auto* part = ctx.slot.owner->As<BundleModule>()) {
    return part->part_kind == BundlePartKind::kScript;
  }
  return ctx.slot.owner->Is<Program>();
}

// A function writes one value to several variables of the global environment.
// ECMA-262: the value of an assignment expression is the assigned value, so
// `a = b = v` stores v 2 times. The global environment has a declarative
// record for let and an object record for var and the global object. Fuzzilli's
// NamedVariableGenerator and its reassignment generators write one variable at
// a time. The earlier values of the variables have different number
// representations or types, because V8 tracks both for each variable
// (src/objects/contexts.h, PropertyCellType in src/objects/property-details.h).
GEN(SharedStore) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  // The code runs all functions that it makes.
  HideEnclosingFunctionsScope hide(ctx);
  const bool numbers_only = r.Chance(kSharedStoreNumbersChance());
  const JsType type = numbers_only ? JsType::kNumber : JsType::kUnknown;

  // The targets.
  std::vector<std::string_view> targets;
  std::vector<std::string_view> visible = ScriptVariables(ctx);
  const int count = 2 + r.SmallCount(kSharedStoreMaxTargets.AsInt() - 2);
  for (int i = 0; i < count; i++) {
    if (!visible.empty() && r.Chance(kSharedStoreVisibleChance())) {
      const size_t index = r.Index(visible.size());
      targets.push_back(visible[index]);
      visible.erase(visible.begin() + static_cast<std::ptrdiff_t>(index));
      continue;
    }
    enum Declaration { kVar, kLet, kGlobal };
    Declaration declaration = kGlobal;
    if (AtScriptScope(ctx)) {
      declaration = static_cast<Declaration>(
          r.Weighted({kSharedStoreVarWeight(), kSharedStoreLetWeight(),
                      kSharedStoreGlobalWeight()}));
    }
    const std::string_view name =
        ctx.builder.FreshName(declaration == kGlobal ? "g" : "s");
    Expression* init = ValueOfKind(cg, RandomValueKind(r, numbers_only));
    if (declaration == kGlobal) {
      out->push_back(cg.Stmt(
          mk::Assign(t, mk::Member(t, mk::Id(t, "globalThis"), name), init)));
    } else {
      if (r.Chance(kSharedStoreUninitializedChance())) {
        init = nullptr;
      }
      out->push_back(mk::Declare(
          t, declaration == kVar ? VariableKind::kVar : VariableKind::kLet,
          name, init));
    }
    targets.push_back(name);
  }

  // The function that writes.
  const std::string_view writer = ctx.builder.FreshName("put");
  const std::string_view param = ctx.builder.FreshName("p");
  GenContext nested = ctx.Nested(true, false, false, false);
  nested.Declare(param, type);
  CodeGen inner(nested);
  Statements body =
      inner.Body(nested, r.SmallCount(kSharedStoreMaxStatements.AsInt()));
  // The value: the parameter, a result, a constant or another target.
  Expression* value = nullptr;
  switch (r.Index(4)) {
    case 0:
      value = mk::Binary(t, CodeGen::RandomArithmeticOp(r), mk::Id(t, param),
                         ValueOfKind(cg, RandomValueKind(r, true)));
      break;
    case 1:
      value = r.Coin() ? ValueOfKind(cg, RandomValueKind(r, numbers_only))
                       : static_cast<Expression*>(mk::Id(t, r.Pick(targets)));
      break;
    default:
      break;
  }
  std::string_view source = param;
  if (value != nullptr) {
    source = ctx.builder.FreshName("v");
    body.push_back(mk::Const(t, source, value));
  }
  // The assignments, in groups. Each group is one chain.
  std::vector<std::string_view> order = targets;
  for (size_t i = order.size(); i > 1; i--) {
    std::swap(order[i - 1], order[r.Index(i)]);
  }
  enum Form { kChain, kSequence, kMixed };
  const Form form = static_cast<Form>(
      r.Weighted({kSharedStoreChainWeight(), kSharedStoreSequenceWeight(),
                  kSharedStoreMixedWeight()}));
  Statements stores;
  for (size_t i = 0; i < order.size();) {
    size_t length = 1;
    if (form == kChain) {
      length = order.size();
    } else if (form == kMixed) {
      length = 1 + r.Index(order.size() - i);
    }
    AssignOp op = AssignOp::kAssign;
    if (length > 1 && r.Chance(kSharedStoreCompoundChance())) {
      op = CodeGen::RandomCompoundAssignOp(r);
    }
    Expression* chain = mk::Id(t, source);
    for (size_t k = 0; k < length; k++) {
      chain = mk::Assign(t, mk::Id(t, order[i + k]), chain,
                         k == 0 ? op : AssignOp::kAssign);
    }
    stores.push_back(mk::ExprStmt(t, chain));
    i += length;
    if (i < order.size() && r.Chance(kSharedStoreReadChance())) {
      stores.push_back(
          mk::Const(t, ctx.builder.FreshName("t"), mk::Id(t, r.Pick(targets))));
    }
  }
  if (r.Chance(kSharedStoreBranchChance())) {
    stores = {mk::If(t, inner.Condition(1), mk::Block(t, std::move(stores)))};
  }
  if (r.Chance(kSharedStoreLoopChance())) {
    const int64_t iterations = r.Range(1, kSharedStoreMaxIterations.AsInt());
    stores = {mk::CountedLoop(t, ctx.builder.FreshName("i"),
                              mk::Num(t, static_cast<double>(iterations)),
                              mk::Block(t, std::move(stores)))};
  }
  body.insert(body.end(), stores.begin(), stores.end());
  // An expression that reads all targets.
  auto read_targets = [&]() -> Expression* {
    if (!numbers_only || r.Coin()) {
      std::vector<Expression*> elements;
      elements.reserve(targets.size());
      for (std::string_view name : targets) {
        elements.push_back(mk::Id(t, name));
      }
      return mk::Array(t, std::move(elements));
    }
    Expression* sum = mk::Id(t, targets[0]);
    for (size_t i = 1; i < targets.size(); i++) {
      sum = mk::Binary(t, CodeGen::RandomArithmeticOp(r), sum,
                       mk::Id(t, targets[i]));
    }
    return sum;
  };
  body.push_back(mk::Return(t, read_targets()));
  out->push_back(mk::FunctionDecl(t, writer, {param}, std::move(body)));
  std::vector<std::string_view> functions = {writer};
  if (r.Chance(kSharedStoreReaderChance())) {
    functions.push_back(ctx.builder.FreshName("get"));
    out->push_back(mk::FunctionDecl(t, functions.back(), {},
                                    {mk::Return(t, read_targets())}));
  }

  const ValueKind first_kind = RandomValueKind(r, numbers_only);
  EmitRounds(
      ctx, cg,
      {kSharedStoreOptimizeChance(), kSharedStoreTurbofanChance(),
       kSharedStoreMaxRounds.AsInt()},
      r.Pick(functions), functions,
      [&]() {
        const ValueKind kind = r.Chance(kSharedStoreSameKindChance())
                                   ? first_kind
                                   : RandomValueKind(r, numbers_only);
        for (std::string_view function : functions) {
          std::vector<Expression*> args;
          if (function == writer) {
            args.push_back(ValueOfKind(cg, kind));
          }
          // An operation of a BigInt and a number throws.
          out->push_back(mk::Try(
              t, {cg.Stmt(mk::Call(t, mk::Id(t, function), std::move(args)))},
              ctx.builder.FreshName("e"), {}));
        }
      },
      out);
  for (std::string_view name : targets) {
    if (ctx.FindVisible(name) == nullptr) {
      ctx.Declare(name, type);
    }
  }
  for (std::string_view function : functions) {
    ctx.Declare(function, JsType::kFunction);
  }
  ctx.builder.RecordInfo(writer).parameters = {type};
  return true;
}

REDLINE_TUNABLE(kEvalCodeMaxStatements, "generators.EvalCode.max_statements", 3,
                1, 32, "most generated statements in the evaluated code");
REDLINE_TUNABLE(kEvalCodeIndirectChance, "generators.EvalCode.indirect_chance",
                0.3, 0, 1,
                "probability of an indirect eval: the code runs in the global "
                "scope and sees no local variable");
REDLINE_TUNABLE(kEvalCodeGuardChance, "generators.EvalCode.guard_chance", 0.5,
                0, 1,
                "probability that the eval call is in a try block, so that an "
                "exception does not end the program");

// Fuzzilli's EvalGenerator (CodeGenerators.swift:3318): eval of generated
// code. The generated statements are printed to a string. A direct eval
// sees the variables of its position. An indirect eval, `(0, eval)(s)`,
// runs the code in the global scope.
GEN(EvalCode) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const bool indirect = r.Chance(kEvalCodeIndirectChance());
  GenContext code = ctx.Inner(false, false);
  // Eval code is a script: no return, yield, await, break, continue or
  // super access, and no enclosing labels.
  Builder::Context& s = code.syntax;
  s.in_function = false;
  s.in_async = false;
  s.in_generator = false;
  s.in_loop = false;
  s.in_switch = false;
  s.in_method = false;
  s.in_constructor = false;
  s.has_super_class = false;
  s.in_static_block = false;
  s.in_class_field = false;
  s.labels.clear();
  if (indirect) {
    s.strict = false;
    s.has_arguments = false;
    code.visible.clear();
  }
  CodeGen ccg(code);
  Statements body =
      ccg.Body(code, 1 + r.SmallCount(kEvalCodeMaxStatements.AsInt() - 1));
  if (body.empty()) {
    return false;
  }
  fast::PrintOptions options;
  options.pretty = false;
  std::string source;
  for (const Statement* statement : body) {
    if (!source.empty()) {
      source += ' ';
    }
    source += fast::Print(statement, options);
  }
  Expression* callee = mk::Id(t, "eval");
  if (indirect) {
    callee = mk::Seq(t, {mk::Num(t, 0), callee});
  }
  Statement* call = cg.Stmt(mk::Call(t, callee, {mk::Str(t, source)}));
  if (r.Chance(kEvalCodeGuardChance())) {
    call = mk::Try(t, {call}, ctx.builder.FreshName("e"), {});
  }
  out->push_back(call);
  return true;
}

REDLINE_TUNABLE(kRealmEvalMaxStatements, "generators.RealmEval.max_statements",
                3, 1, 32, "most generated statements in the realm script");
REDLINE_TUNABLE(kRealmEvalWrapFunctionChance,
                "generators.RealmEval.wrap_function_chance", 0.4, 0, 1,
                "probability to wrap the script in a parenthesized function");
REDLINE_TUNABLE(kRealmEvalCallWrappedChance,
                "generators.RealmEval.call_wrapped_chance", 0.8, 0, 1,
                "probability to call the returned function when wrapped");
REDLINE_TUNABLE(kRealmEvalNewRealmChance,
                "generators.RealmEval.new_realm_chance", 0.25, 0, 1,
                "probability to evaluate in a new realm at top level");
REDLINE_TUNABLE(kRealmEvalReEvalChance, "generators.RealmEval.re_eval_chance",
                0.4, 0, 1,
                "probability to evaluate the same script string again");
REDLINE_TUNABLE(kRealmEvalGcBeforeReEvalChance,
                "generators.RealmEval.gc_before_re_eval_chance", 0.5, 0, 1,
                "probability to call gc() before the second evaluation at top "
                "level");
REDLINE_TUNABLE(kRealmEvalLifecycleChance,
                "generators.RealmEval.lifecycle_chance", 0.25, 0, 1,
                "probability to run a secondary realm lifecycle method after "
                "Realm.eval");
REDLINE_TUNABLE(kRealmEvalSharedChance, "generators.RealmEval.shared_chance",
                0.25, 0, 1,
                "probability to store and read a value on Realm.shared");
REDLINE_TUNABLE(kRealmEvalDetachOptChance,
                "generators.RealmEval.detach_opt_chance", 0.5, 0, 1,
                "probability to start concurrent optimization before detaching "
                "a wrapped realm function");

// Compiles and runs generated code with `Realm.eval` in `d8`.
// `Realm.eval` runs the script compilation pipeline and the script cache.
GEN(RealmEval) {
  static thread_local bool in_realm_eval = false;
  if (in_realm_eval) {
    return false;
  }
  struct DepthGuard {
    explicit DepthGuard(bool* flag) : flag_(flag) { *flag_ = true; }
    ~DepthGuard() { *flag_ = false; }
    bool* flag_;
  } guard(&in_realm_eval);

  Random& r = ctx.rng();
  Tree* t = T(ctx);
  const bool wrap_function = r.Chance(kRealmEvalWrapFunctionChance());
  // Start a fresh script context with no outer bindings, syntax, or AST slot.
  GenContext code(ctx.builder, ctx.generators, ctx.env);
  code.syntax.in_function = wrap_function;
  code.syntax.has_arguments = wrap_function;
  code.depth = ctx.depth + 1;
  code.max_depth = ctx.max_depth;
  code.expr_depth = ctx.expr_depth;
  code.natives = ctx.natives;

  CodeGen ccg(code);
  Statements body =
      ccg.Body(code, 1 + r.SmallCount(kRealmEvalMaxStatements.AsInt() - 1));
  if (body.empty()) {
    return false;
  }

  fast::PrintOptions options;
  options.pretty = false;
  std::string source;
  if (wrap_function) {
    if (!code.visible.empty()) {
      body.push_back(mk::Return(t, mk::Id(t, code.visible.front().name)));
    }
    FunctionExpression* fn = mk::Function(t, "", {}, std::move(body));
    fn->parenthesized = true;
    source = fast::Print(fn, options);
  } else {
    for (const Statement* statement : body) {
      if (!source.empty()) {
        source += ' ';
      }
      source += fast::Print(statement, options);
    }
  }

  auto push_all = [&](const std::vector<Statement*>& stmts) {
    out->insert(out->end(), stmts.begin(), stmts.end());
  };
  auto current_realm = [&]() {
    return mk::CallMethod(t, mk::Id(t, "Realm"), "current", {});
  };
  // Create realms and call `gc()` only at top level.
  const bool top_level =
      ctx.depth == 0 && !ctx.syntax.in_loop && !ctx.syntax.in_function &&
      !ctx.syntax.in_static_block && !ctx.syntax.in_class_field;
  auto maybe_new_realm = [&](std::string_view* realm_var) -> Expression* {
    if (top_level && r.Chance(kRealmEvalNewRealmChance())) {
      std::string_view method =
          r.Coin() ? "create" : "createAllowCrossRealmAccess";
      push_all(
          cg.DeclareGuarded(mk::CallMethod(t, mk::Id(t, "Realm"), method, {}),
                            JsType::kNumber, "rl"));
      std::string_view name = ctx.visible.front().name;
      if (realm_var != nullptr) {
        *realm_var = name;
      }
      return mk::Id(t, name);
    }
    return nullptr;
  };

  std::string_view src_name = ctx.builder.FreshName("src");
  out->push_back(mk::Const(t, src_name, mk::Str(t, source)));
  ctx.Declare(src_name, JsType::kString, true);

  const double shared_chance = kRealmEvalSharedChance();
  const bool use_shared = shared_chance > 0 && r.Chance(shared_chance);
  if (use_shared) {
    Statement* set_shared =
        cg.Stmt(mk::Assign(t, mk::Member(t, mk::Id(t, "Realm"), "shared"),
                           cg.Value(JsType::kUnknown, 1)));
    out->push_back(mk::Try(t, {set_shared}, ctx.builder.FreshName("e"), {}));
  }

  std::string_view realm1_var;
  Expression* realm1 = maybe_new_realm(&realm1_var);
  if (realm1 == nullptr) {
    realm1 = current_realm();
  }
  push_all(cg.DeclareGuarded(mk::CallMethod(t, mk::Id(t, "Realm"), "eval",
                                            {realm1, mk::Id(t, src_name)}),
                             JsType::kUnknown, "r"));
  std::string_view res_name = ctx.visible.front().name;

  if (wrap_function && r.Chance(kRealmEvalCallWrappedChance())) {
    push_all(cg.DeclareGuarded(mk::Call(t, mk::Id(t, res_name), {}),
                               JsType::kUnknown, "v"));
  }

  const double lifecycle_chance = kRealmEvalLifecycleChance();
  if (lifecycle_chance > 0 && !realm1_var.empty() &&
      r.Chance(lifecycle_chance)) {
    if (r.Coin()) {
      push_all(cg.DeclareGuarded(mk::CallMethod(t, mk::Id(t, "Realm"), "global",
                                                {mk::Id(t, realm1_var)}),
                                 JsType::kObject, "rg"));
    }
    // `ValidateRestrictedRealmIndex` refuses realm 0 and active realms, so
    // lifecycle calls on a secondary realm keep the REPRL worker intact.
    const std::string_view lifecycle_op =
        r.Pick({"detachGlobal", "navigate", "navigateSameOrigin", "dispose"});
    const bool opt_across_detach =
        wrap_function && ctx.natives && r.Chance(kRealmEvalDetachOptChance());
    if (opt_across_detach) {
      Statements prep = {
          cg.Stmt(mk::Native(t, "PrepareFunctionForOptimization",
                             {mk::Id(t, res_name)})),
          mk::Try(t, {cg.Stmt(mk::Call(t, mk::Id(t, res_name), {}))},
                  ctx.builder.FreshName("e"), {}),
          cg.Stmt(mk::Native(t, "OptimizeFunctionOnNextCall",
                             {mk::Id(t, res_name), mk::Str(t, "concurrent")})),
          mk::Try(t, {cg.Stmt(mk::Call(t, mk::Id(t, res_name), {}))},
                  ctx.builder.FreshName("e"), {}),
      };
      Expression* is_fn =
          mk::Binary(t, BinaryOp::kStrictEq,
                     mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, res_name)),
                     mk::Str(t, "function"));
      out->push_back(mk::If(t, is_fn, mk::Block(t, std::move(prep))));
    }
    Statement* lifecycle_stmt = cg.Stmt(mk::CallMethod(
        t, mk::Id(t, "Realm"), lifecycle_op, {mk::Id(t, realm1_var)}));
    out->push_back(
        mk::Try(t, {lifecycle_stmt}, ctx.builder.FreshName("e"), {}));
    if (opt_across_detach) {
      out->push_back(cg.Stmt(mk::Native(t, "FinalizeOptimization", {})));
    }
    if (wrap_function) {
      Statement* recall = cg.Stmt(mk::Call(t, mk::Id(t, res_name), {}));
      out->push_back(mk::Try(t, {recall}, ctx.builder.FreshName("e"), {}));
    }
  }
  if (use_shared) {
    push_all(cg.DeclareGuarded(mk::Member(t, mk::Id(t, "Realm"), "shared"),
                               JsType::kUnknown, "rs"));
  }

  if (r.Chance(kRealmEvalReEvalChance())) {
    if (top_level && r.Chance(kRealmEvalGcBeforeReEvalChance())) {
      Statement* gc_stmt = cg.Stmt(mk::Call(t, mk::Id(t, "gc"), {}));
      out->push_back(mk::Try(t, {gc_stmt}, ctx.builder.FreshName("e"), {}));
    }
    Expression* realm2 = maybe_new_realm(nullptr);
    if (realm2 == nullptr) {
      realm2 = !realm1_var.empty() && r.Coin()
                   ? static_cast<Expression*>(mk::Id(t, realm1_var))
                   : current_realm();
    }
    Statement* eval2 = cg.Stmt(mk::CallMethod(t, mk::Id(t, "Realm"), "eval",
                                              {realm2, mk::Id(t, src_name)}));
    out->push_back(mk::Try(t, {eval2}, ctx.builder.FreshName("e"), {}));
  }
  return true;
}

REDLINE_TUNABLE(kBuiltinReassignMaxStatements,
                "generators.BuiltinReassign.max_statements", 3, 0, 32,
                "most generated statements that run while the global has its "
                "new value");
REDLINE_TUNABLE(kBuiltinReassignCallableChance,
                "generators.BuiltinReassign.callable_chance", 0.3, 0, 1,
                "probability that the new value of the global is callable");

// True if `name` refers to the global object at this position. Then no
// variable and no binding of the tree has this name, and no scope is
// dynamic.
bool IsGlobalHere(GenContext& ctx, std::string_view name) {
  for (const Variable& v : ctx.visible) {
    if (v.name == name) {
      return false;
    }
  }
  if (!ctx.slot.valid()) {
    return true;
  }
  fast::ScopeAnalysis& analysis = ctx.builder.scopes();
  for (const fast::Scope* scope = analysis.ScopeOf(ctx.slot.owner);
       scope != nullptr; scope = scope->parent) {
    if (scope->by_name.contains(name) || scope->is_dynamic()) {
      return false;
    }
  }
  return true;
}

// Fuzzilli's BuiltinOverwriteGenerator (CodeGenerators.swift:1667): a
// global builtin binding gets a new value (`Intl = v`), and generated code
// runs with it. A try/finally block gives the global its old value back,
// so that the rest of the program still finds the builtin. The catch
// clause keeps an exception of the generated code inside the block.
GEN(BuiltinReassign) {
  Random& r = ctx.rng();
  Tree* t = T(ctx);
  std::vector<std::string_view> names;
  for (const BuiltinGlobal& g : ctx.env.globals()) {
    if (g.name != "undefined" && g.name != "NaN" && g.name != "Infinity" &&
        IsIdentifierName(g.name) && IsGlobalHere(ctx, g.name)) {
      names.push_back(g.name);
    }
  }
  if (names.empty()) {
    return false;
  }
  std::string_view global = r.Pick(names);
  std::string_view saved = ctx.builder.FreshName("saved");
  GenContext inner = ctx.Inner(false, false);
  CodeGen icg(inner);
  Expression* value = r.Chance(kBuiltinReassignCallableChance())
                          ? icg.Callable()
                          : icg.Value(JsType::kUnknown, 1);
  Statements body = {icg.Stmt(mk::Assign(t, mk::Id(t, global), value))};
  Statements more =
      icg.Body(inner, r.SmallCount(kBuiltinReassignMaxStatements.AsInt()));
  body.insert(body.end(), more.begin(), more.end());
  Statements restore = {
      icg.Stmt(mk::Assign(t, mk::Id(t, global), mk::Id(t, saved)))};
  out->push_back(mk::Block(
      t,
      {mk::Const(t, saved, mk::Id(t, global)),
       mk::Try(t, std::move(body), ctx.builder.FreshName("e"), {}, &restore)}));
  return true;
}

#undef GEN

}  // namespace

void RegisterTypingGenerators(
    const std::function<void(const char*, const char*, double, uint32_t,
                             TypingGeneratorFn)>& add) {
  add("HotLoop", "for (let i = 0; i < 100; i++) f(args); with the same args", 1,
      kNoRequirement, GenHotLoop);
  add("DestructuringAssign", "[a, o.p, ...r] = iterable / ({x: a, ...r} = o)",
      1, kNoRequirement, GenDestructuringAssign);
  add("ForOfPattern", "for (const [a, , b] of pairs) / for ({x: o.p} of objs)",
      0.8, kRecursive, GenForOfPattern);
  add("EvalCode", "eval(\"<generated code>\") / (0, eval)(\"...\")", 0.4,
      kRecursive, GenEvalCode);
  add("SharedNameDecl", "var a = v / let b = v / c = v over a shared name pool",
      1, kNoRequirement, GenSharedNameDecl);
  add("SharedStore",
      "function put(p) { a = b = p; } over let, var and global variables with "
      "other number representations",
      1, kRecursive, GenSharedStore);
  add("BuiltinReassign",
      "{ const s = Intl; try { Intl = v; ... } catch {} finally { Intl = s; } "
      "}",
      0.4, kRecursive, GenBuiltinReassign);
  add("RealmEval",
      "const s = \"<generated code>\"; Realm.eval(realm, s) with optional "
      "re-evaluation",
      0.4, kRecursive, GenRealmEval);
}

}  // namespace redline
