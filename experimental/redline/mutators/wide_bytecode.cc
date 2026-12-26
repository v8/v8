// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/wide_bytecode.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/generators/codegen.h"

namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

namespace {

REDLINE_TUNABLE(kWideBytecodeWideCount,
                "mutators.WideBytecodeWrapper.wide_count", 300, 260, 1024,
                "padding count for Wide Ignition operand scale");
REDLINE_TUNABLE(kWideBytecodeExtraWideCount,
                "mutators.WideBytecodeWrapper.extra_wide_count", 65600, 65536,
                70000, "padding count for ExtraWide Ignition operand scale");
REDLINE_TUNABLE(kWideBytecodeExtraWideChance,
                "mutators.WideBytecodeWrapper.extra_wide_chance", 0.4, 0, 1,
                "probability to use ExtraWide operand padding instead of Wide");
REDLINE_TUNABLE(kWideBytecodeMaxBodyBytes,
                "mutators.WideBytecodeWrapper.max_body_bytes", 2048, 64, 16384,
                "largest printed function body length wrapped by the mutator");

// Returns true when `node` contains syntax that `new Function` cannot compile.
bool HasDisallowedFunctionSyntax(Node* root) {
  bool disallowed = false;
  Walk(root, [&](Node* n) {
    if (disallowed) {
      return false;
    }
    if (n->Is<Super>() || n->Is<PrivateIdentifier>() ||
        n->Is<YieldExpression>() || n->Is<AwaitExpression>() ||
        n->Is<MetaProperty>() || n->Is<ImportDeclaration>() ||
        n->Is<ExportNamedDeclaration>() || n->Is<ExportDefaultDeclaration>() ||
        n->Is<ExportAllDeclaration>()) {
      disallowed = true;
      return false;
    }
    if (const auto* for_of = n->As<ForOfStatement>();
        for_of != nullptr && for_of->is_await) {
      disallowed = true;
      return false;
    }
    if (const auto* decl = n->As<VariableDeclaration>();
        decl != nullptr &&
        decl->declaration_kind == VariableKind::kAwaitUsing) {
      disallowed = true;
      return false;
    }
    return true;
  });
  return disallowed;
}

bool ExtractSimpleParams(const std::vector<Expression*>& params,
                         std::vector<std::string>* out) {
  out->clear();
  for (const Expression* p : params) {
    const auto* id = p == nullptr ? nullptr : p->As<Identifier>();
    if (id == nullptr || id->name.starts_with("__rl_")) {
      return false;
    }
    out->emplace_back(id->name);
  }
  return true;
}

std::string PrintStatements(const std::vector<Statement*>& stmts) {
  fast::PrintOptions opts;
  opts.pretty = false;
  std::string out;
  for (const Statement* s : stmts) {
    if (s == nullptr) {
      continue;
    }
    if (!out.empty()) {
      out += ' ';
    }
    out += fast::Print(s, opts);
  }
  return out;
}

struct CandidateBody {
  std::vector<std::string> params;
  std::string body_src;
};

}  // namespace

WideBytecodeWrapperMutator::WideBytecodeWrapperMutator()
    : Mutator("WideBytecodeWrapper",
              "wraps a function body with Wide or ExtraWide Ignition operand "
              "padding",
              /*weight=*/0.1, /*needs_partner=*/false) {}

bool WideBytecodeWrapperMutator::Mutate(Builder& builder,
                                        MutationContext& ctx) {
  if (ctx.env == nullptr || ctx.generators == nullptr) {
    return false;
  }
  Random& r = builder.rng();
  Tree* t = builder.tree();
  const size_t max_bytes =
      static_cast<size_t>(std::max(64, kWideBytecodeMaxBodyBytes.AsInt()));

  std::vector<CandidateBody> candidates;
  auto maybe_add_fn = [&](const std::vector<Expression*>& params,
                          BlockStatement* body, bool is_async,
                          bool is_generator) {
    if (is_async || is_generator || body == nullptr || body->body.empty() ||
        HasDisallowedFunctionSyntax(body)) {
      return;
    }
    std::vector<std::string> names;
    if (!ExtractSimpleParams(params, &names)) {
      return;
    }
    std::string printed = PrintStatements(body->body);
    if (printed.empty() || printed.size() > max_bytes) {
      return;
    }
    candidates.push_back({std::move(names), std::move(printed)});
  };

  for (Node* n : builder.Collect([](Node* node) {
         return node->Is<FunctionDeclaration>() ||
                node->Is<FunctionExpression>() ||
                node->Is<ArrowFunctionExpression>();
       })) {
    if (auto* fn_decl = n->As<FunctionDeclaration>()) {
      maybe_add_fn(fn_decl->params, fn_decl->body, fn_decl->is_async,
                   fn_decl->is_generator);
    } else if (auto* fn_expr = n->As<FunctionExpression>()) {
      maybe_add_fn(fn_expr->params, fn_expr->body, fn_expr->is_async,
                   fn_expr->is_generator);
    } else if (auto* arrow = n->As<ArrowFunctionExpression>()) {
      if (arrow->body != nullptr && arrow->body->Is<BlockStatement>()) {
        maybe_add_fn(arrow->params, arrow->body->As<BlockStatement>(),
                     arrow->is_async, false);
      }
    }
  }

  if (candidates.empty()) {
    // Fall back to a slice of top-level statements when no function exists.
    std::vector<Statement*> slice;
    for (Statement* s : builder.root()->body) {
      if (s == nullptr || s->Is<BundleModule>() ||
          HasDisallowedFunctionSyntax(s)) {
        continue;
      }
      slice.push_back(s);
      if (slice.size() >= 4) {
        break;
      }
    }
    std::string printed = PrintStatements(slice);
    if (printed.empty() || printed.size() > max_bytes) {
      printed = "let a = {x: 1, y: [2, 3]}; a.x = a.y[0] + 1; return a.x;";
    }
    candidates.push_back({{}, std::move(printed)});
  }

  Builder::Slot slot = builder.RandomInsertionSlot();
  if (!slot.valid()) {
    return false;
  }

  const CandidateBody& picked = r.Pick(candidates);
  GenContext gen = MakeGenContext(builder, slot, *ctx.generators, *ctx.env);
  CodeGen cg(gen);

  const int mode = static_cast<int>(r.Index(3));
  const bool extra_wide = mode != 2 && r.Chance(kWideBytecodeExtraWideChance());
  const int count = extra_wide ? kWideBytecodeExtraWideCount.AsInt()
                               : kWideBytecodeWideCount.AsInt();

  const std::string_view parts = builder.FreshName("wp");
  const std::string_view idx = builder.FreshName("wi");
  const std::string_view wf = builder.FreshName("wf");
  std::vector<Statement*> try_body;

  std::vector<Expression*> call_args;
  for (size_t i = 0; i < picked.params.size(); ++i) {
    call_args.push_back(cg.Value(JsType::kUnknown, 1));
  }

  if (mode == 0) {
    // Register-scale padding: shift local registers past 256 or 65536.
    try_body.push_back(mk::Let(t, parts, mk::Array(t, {})));
    Expression* decl_str = mk::Binary(
        t, BinaryOp::kAdd,
        mk::Binary(t, BinaryOp::kAdd, mk::Str(t, "let __rl_w"), mk::Id(t, idx)),
        mk::Str(t, "=0;"));
    try_body.push_back(mk::CountedLoop(
        t, idx, mk::Num(t, static_cast<double>(count)),
        mk::Block(t, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, parts),
                                                     "push", {decl_str}))})));
    try_body.push_back(
        mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, parts), "push",
                                       {mk::Str(t, picked.body_src)})));
    std::vector<Expression*> fn_args;
    for (const std::string& p : picked.params) {
      fn_args.push_back(mk::Str(t, p));
    }
    fn_args.push_back(
        mk::CallMethod(t, mk::Id(t, parts), "join", {mk::Str(t, "")}));
    try_body.push_back(mk::Const(
        t, wf, mk::New(t, mk::Id(t, "Function"), std::move(fn_args))));
    try_body.push_back(
        mk::ExprStmt(t, mk::Call(t, mk::Id(t, wf), std::move(call_args))));
    ctx.detail =
        extra_wide ? "wide-bytecode regs ExtraWide" : "wide-bytecode regs Wide";
  } else if (mode == 1) {
    // Constant-pool padding inside a runtime-false branch so all constant-pool
    // references in the wrapped body compile with Wide or ExtraWide indices.
    try_body.push_back(mk::Let(
        t, parts, mk::Array(t, {mk::Str(t, "if (__rl_o === null) {")})));
    Expression* prop_str = mk::Binary(
        t, BinaryOp::kAdd,
        mk::Binary(t, BinaryOp::kAdd, mk::Str(t, "__rl_o.p"), mk::Id(t, idx)),
        mk::Str(t, ";"));
    try_body.push_back(mk::CountedLoop(
        t, idx, mk::Num(t, static_cast<double>(count)),
        mk::Block(t, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, parts),
                                                     "push", {prop_str}))})));
    try_body.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Id(t, parts), "push",
                          {mk::Str(t, "}"), mk::Str(t, picked.body_src)})));
    std::vector<Expression*> fn_args = {mk::Str(t, "__rl_o")};
    for (const std::string& p : picked.params) {
      fn_args.push_back(mk::Str(t, p));
    }
    fn_args.push_back(
        mk::CallMethod(t, mk::Id(t, parts), "join", {mk::Str(t, "")}));
    try_body.push_back(mk::Const(
        t, wf, mk::New(t, mk::Id(t, "Function"), std::move(fn_args))));
    call_args.insert(call_args.begin(), mk::Object(t, {}));
    try_body.push_back(
        mk::ExprStmt(t, mk::Call(t, mk::Id(t, wf), std::move(call_args))));
    ctx.detail = extra_wide ? "wide-bytecode const-pool ExtraWide"
                            : "wide-bytecode const-pool Wide";
  } else {
    // Context-slot padding: capture >256 outer `let` bindings in a closure so
    // V8 allocates every binding in a Wide function context.
    try_body.push_back(mk::Let(t, parts, mk::Array(t, {})));
    Expression* ctx_str = mk::Binary(
        t, BinaryOp::kAdd,
        mk::Binary(t, BinaryOp::kAdd,
                   mk::Binary(t, BinaryOp::kAdd, mk::Str(t, "let __rl_c"),
                              mk::Id(t, idx)),
                   mk::Str(t, "=")),
        mk::Binary(t, BinaryOp::kAdd, mk::Id(t, idx), mk::Str(t, ";")));
    try_body.push_back(mk::CountedLoop(
        t, idx, mk::Num(t, static_cast<double>(count)),
        mk::Block(t, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, parts),
                                                     "push", {ctx_str}))})));
    std::string param_list = "__rl_g";
    for (const std::string& p : picked.params) {
      param_list += ", ";
      param_list += p;
    }
    try_body.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Id(t, parts), "push",
                          {mk::Str(t, "let __rl_fn = function(" + param_list +
                                          ") { if (__rl_g === null) {")})));
    const std::string_view idx2 = builder.FreshName("wi");
    Expression* ref_str = mk::Binary(
        t, BinaryOp::kAdd,
        mk::Binary(t, BinaryOp::kAdd, mk::Str(t, "__rl_c"), mk::Id(t, idx2)),
        mk::Str(t, ";"));
    try_body.push_back(mk::CountedLoop(
        t, idx2, mk::Num(t, static_cast<double>(count)),
        mk::Block(t, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, parts),
                                                     "push", {ref_str}))})));
    const std::string tail =
        "} __rl_c" + std::to_string(count - 1) + " = __rl_c" +
        std::to_string(count - 2) + " + 1; " + picked.body_src + " }; __rl_c" +
        std::to_string(count - 1) + " = 5; return __rl_fn;";
    try_body.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Id(t, parts), "push", {mk::Str(t, tail)})));
    Expression* factory = mk::New(
        t, mk::Id(t, "Function"),
        {mk::CallMethod(t, mk::Id(t, parts), "join", {mk::Str(t, "")})});
    try_body.push_back(mk::Const(t, wf, mk::Call(t, factory, {})));
    call_args.insert(call_args.begin(), mk::Num(t, 1));
    try_body.push_back(
        mk::ExprStmt(t, mk::Call(t, mk::Id(t, wf), std::move(call_args))));
    ctx.detail = "wide-bytecode context-slots Wide";
  }

  Statement* wrapped =
      mk::Try(t, std::move(try_body), builder.FreshName("e"), {});
  builder.Insert(slot, wrapped);
  return true;
}

}  // namespace redline
