// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/wasm_drive_helpers.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/wasm/values.h"

namespace redline {
namespace wasm_drive {

namespace {

using fast::AssignmentExpression;
using fast::BinaryOp;
using fast::BlockStatement;
using fast::CallExpression;
using fast::Expression;
using fast::ExpressionStatement;
using fast::Identifier;
using fast::MemberExpression;
using fast::NewExpression;
using fast::Node;
using fast::Program;
using fast::Statement;
using fast::Tree;
using fast::TryStatement;
using fast::UnaryOp;
using fast::UpdateExpression;
using fast::VariableDeclaration;
using fast::VariableDeclarator;
using fast::VariableKind;
using fast::WasmBytesLiteral;

bool PatternWritesIdentifier(const Node* pat, std::string_view name) {
  if (pat == nullptr) {
    return false;
  }
  if (auto* id = pat->As<Identifier>()) {
    return id->name == name;
  }
  if (auto* ap = pat->As<fast::AssignmentPattern>()) {
    return PatternWritesIdentifier(ap->left, name);
  }
  if (auto* rest = pat->As<fast::RestElement>()) {
    return PatternWritesIdentifier(rest->argument, name);
  }
  if (auto* arr = pat->As<fast::ArrayPattern>()) {
    for (const Expression* elem : arr->elements) {
      if (PatternWritesIdentifier(elem, name)) {
        return true;
      }
    }
    return false;
  }
  if (auto* obj = pat->As<fast::ObjectPattern>()) {
    for (const Node* prop_node : obj->properties) {
      if (auto* prop = prop_node->As<fast::Property>()) {
        if (PatternWritesIdentifier(prop->value, name)) {
          return true;
        }
      } else if (auto* r = prop_node->As<fast::RestElement>()) {
        if (PatternWritesIdentifier(r->argument, name)) {
          return true;
        }
      }
    }
    return false;
  }
  return false;
}

bool IdentifierWrittenInList(const std::vector<Statement*>& list,
                             size_t start_index, std::string_view name) {
  bool written = false;
  for (size_t i = start_index; i < list.size() && !written; ++i) {
    if (list[i] == nullptr) {
      continue;
    }
    fast::Walk(list[i], [&](Node* n) {
      if (written) {
        return false;
      }
      if (auto* assign = n->As<AssignmentExpression>()) {
        if (PatternWritesIdentifier(assign->left, name)) {
          written = true;
          return false;
        }
      } else if (auto* upd = n->As<UpdateExpression>()) {
        if (PatternWritesIdentifier(upd->argument, name)) {
          written = true;
          return false;
        }
      } else if (auto* fi = n->As<fast::ForInStatement>()) {
        if (fi->left != nullptr && !fi->left->Is<VariableDeclaration>() &&
            PatternWritesIdentifier(fi->left, name)) {
          written = true;
          return false;
        }
      } else if (auto* fo = n->As<fast::ForOfStatement>()) {
        if (fo->left != nullptr && !fo->left->Is<VariableDeclaration>() &&
            PatternWritesIdentifier(fo->left, name)) {
          written = true;
          return false;
        }
      } else if (auto* vd = n->As<VariableDeclaration>();
                 vd != nullptr && vd->declaration_kind == VariableKind::kVar) {
        for (const VariableDeclarator* d : vd->declarations) {
          if (PatternWritesIdentifier(d->target, name)) {
            written = true;
            return false;
          }
        }
      }
      return true;
    });
  }
  return written;
}

std::string_view FindVisibleExportsVar(const std::vector<Statement*>& list,
                                       size_t limit_index,
                                       const std::vector<Variable>& visible) {
  auto is_visible = [&](std::string_view name) {
    for (const Variable& v : visible) {
      if (v.name == name) {
        return true;
      }
    }
    return false;
  };
  auto is_exports_member = [](const Expression* expr) {
    if (expr == nullptr) {
      return false;
    }
    auto* mem = expr->As<MemberExpression>();
    if (mem == nullptr || mem->computed || mem->property == nullptr) {
      return false;
    }
    auto* prop = mem->property->As<Identifier>();
    return prop != nullptr && prop->name == "exports";
  };

  std::string_view found;
  auto scan_stmt = [&](const Statement* stmt) {
    if (stmt == nullptr) {
      return;
    }
    if (auto* vd = stmt->As<VariableDeclaration>()) {
      for (const VariableDeclarator* d : vd->declarations) {
        if (d->target != nullptr && d->target->Is<Identifier>() &&
            is_exports_member(d->init)) {
          std::string_view name = d->target->Cast<Identifier>()->name;
          if (is_visible(name)) {
            found = name;
          }
        }
      }
      return;
    }
    if (auto* es = stmt->As<ExpressionStatement>()) {
      if (auto* assign = es->expression != nullptr
                             ? es->expression->As<AssignmentExpression>()
                             : nullptr;
          assign != nullptr && assign->op == fast::AssignOp::kAssign &&
          assign->left != nullptr && assign->left->Is<Identifier>() &&
          is_exports_member(assign->right)) {
        std::string_view name = assign->left->Cast<Identifier>()->name;
        if (is_visible(name)) {
          found = name;
        }
      }
    }
  };

  const size_t end = std::min(limit_index, list.size());
  for (size_t i = 0; i < end; ++i) {
    const Statement* stmt = list[i];
    scan_stmt(stmt);
    if (auto* tr = stmt->As<TryStatement>(); tr != nullptr && tr->block) {
      for (const Statement* inner : tr->block->body) {
        scan_stmt(inner);
      }
    }
  }
  return found;
}

std::string_view FindMatchingCapturedRef(const JsValuePool& pool, Random& r,
                                         const wasm::ValueType& target) {
  std::vector<std::string_view> matches;
  for (const CapturedRef& ref : pool.gc_refs) {
    if (pool.analysis.IsSubtypeOf(ref.type, target)) {
      matches.push_back(ref.var_name);
    }
  }
  if (matches.empty()) {
    return {};
  }
  return matches[r.Index(matches.size())];
}

std::string_view FindMatchingWasmFunc(const JsValuePool& pool, Random& r,
                                      const wasm::ValueType& target) {
  if (target.IsIndexedRef()) {
    for (const auto& [sig_idx, name] : pool.typed_wasm_funcs) {
      if (sig_idx == target.type_index) {
        return name;
      }
    }
    return {};
  }
  if (!pool.bound_wasm_funcs.empty()) {
    return pool.bound_wasm_funcs[r.Index(pool.bound_wasm_funcs.size())];
  }
  return {};
}

enum class BuiltinCollection {
  kNone,
  kJsString,
  kTextEncoder,
  kTextDecoder,
  kJsPrototypes,
};

BuiltinCollection CollectionForKind(wasm::BuiltinImportKind kind) {
  using K = wasm::BuiltinImportKind;
  switch (kind) {
    case K::kStringCast:
    case K::kStringTest:
    case K::kStringFromCharCode:
    case K::kStringFromCodePoint:
    case K::kStringCharCodeAt:
    case K::kStringCodePointAt:
    case K::kStringLength:
    case K::kStringConcat:
    case K::kStringSubstring:
    case K::kStringEquals:
    case K::kStringCompare:
    case K::kStringFromCharCodeArray:
    case K::kStringIntoCharCodeArray:
      return BuiltinCollection::kJsString;
    case K::kTextMeasureStringAsUtf8:
    case K::kTextEncodeStringIntoUtf8Array:
    case K::kTextEncodeStringToUtf8Array:
      return BuiltinCollection::kTextEncoder;
    case K::kTextDecodeStringFromUtf8Array:
      return BuiltinCollection::kTextDecoder;
    case K::kJsPrototypesConfigureAll:
      return BuiltinCollection::kJsPrototypes;
    case K::kNone:
      return BuiltinCollection::kNone;
  }
}

BuiltinCollection ReservedBuiltinCollection(const wasm::ImportInfo& imp) {
  if (imp.kind != wasm::ImportExportKind::kFunction) {
    return BuiltinCollection::kNone;
  }
  if (imp.module_name == "wasm:js-string") {
    static constexpr std::string_view kJsStringNames[] = {
        "cast",
        "test",
        "fromCharCode",
        "fromCodePoint",
        "charCodeAt",
        "codePointAt",
        "length",
        "concat",
        "substring",
        "equals",
        "compare",
        "fromCharCodeArray",
        "intoCharCodeArray",
    };
    for (std::string_view n : kJsStringNames) {
      if (imp.field_name == n) {
        return BuiltinCollection::kJsString;
      }
    }
  } else if (imp.module_name == "wasm:text-encoder") {
    static constexpr std::string_view kTextEncoderNames[] = {
        "measureStringAsUTF8",
        "encodeStringIntoUTF8Array",
        "encodeStringToUTF8Array",
    };
    for (std::string_view n : kTextEncoderNames) {
      if (imp.field_name == n) {
        return BuiltinCollection::kTextEncoder;
      }
    }
  } else if (imp.module_name == "wasm:text-decoder") {
    if (imp.field_name == "decodeStringFromUTF8Array") {
      return BuiltinCollection::kTextDecoder;
    }
  } else if (imp.module_name == "wasm:js-prototypes") {
    if (imp.field_name == "configureAll") {
      return BuiltinCollection::kJsPrototypes;
    }
  }
  return BuiltinCollection::kNone;
}

bool IsImmutableExternRefGlobal(const wasm::ImportInfo& imp,
                                const wasm::ModuleAnalysis& analysis) {
  if (imp.kind != wasm::ImportExportKind::kGlobal ||
      imp.index >= analysis.globals.size()) {
    return false;
  }
  const wasm::GlobalInfo& g = analysis.globals[imp.index];
  return !g.mut && g.type.kind == wasm::ValueTypeKind::kExternRef &&
         !g.type.shared;
}

}  // namespace

bool IsTerminatorStatement(const fast::Statement* s) {
  if (s == nullptr) {
    return false;
  }
  return s->Is<fast::ReturnStatement>() || s->Is<fast::ThrowStatement>() ||
         s->Is<fast::BreakStatement>() || s->Is<fast::ContinueStatement>();
}

bool CompileOptionsInfo::IsCompileTimeImport(
    const wasm::ImportInfo& imp, const wasm::ModuleAnalysis& analysis) const {
  if (imp.kind == wasm::ImportExportKind::kFunction) {
    switch (CollectionForKind(imp.builtin_kind)) {
      case BuiltinCollection::kJsString:
        return needs_js_string;
      case BuiltinCollection::kTextEncoder:
        return needs_text_encoder;
      case BuiltinCollection::kTextDecoder:
        return needs_text_decoder;
      case BuiltinCollection::kJsPrototypes:
        return needs_js_prototypes;
      case BuiltinCollection::kNone:
        break;
    }
  }
  if (!string_constants_module.empty() &&
      imp.module_name == string_constants_module &&
      IsImmutableExternRefGlobal(imp, analysis)) {
    return true;
  }
  return false;
}

bool IsJsReservedWord(std::string_view s) {
  static constexpr std::string_view kKeywords[] = {
      "await",      "break",     "case",     "catch",      "class",
      "const",      "continue",  "debugger", "default",    "delete",
      "do",         "else",      "enum",     "export",     "extends",
      "false",      "finally",   "for",      "function",   "if",
      "implements", "import",    "in",       "instanceof", "interface",
      "let",        "new",       "null",     "package",    "private",
      "protected",  "public",    "return",   "static",     "super",
      "switch",     "this",      "throw",    "true",       "try",
      "typeof",     "var",       "void",     "while",      "with",
      "yield",      "__proto__",
  };
  for (std::string_view kw : kKeywords) {
    if (s == kw) {
      return true;
    }
  }
  return false;
}

bool IsSafePropertyIdent(std::string_view s) {
  if (s.empty() || IsJsReservedWord(s)) {
    return false;
  }
  auto is_start = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
           c == '$';
  };
  auto is_part = [&](char c) { return is_start(c) || (c >= '0' && c <= '9'); };
  if (!is_start(s[0])) {
    return false;
  }
  for (size_t i = 1; i < s.size(); ++i) {
    if (!is_part(s[i])) {
      return false;
    }
  }
  return true;
}

Expression* PropAccess(Tree* t, Expression* obj, std::string_view name) {
  if (IsSafePropertyIdent(name)) {
    return mk::Member(t, obj, name);
  }
  return mk::Index(t, obj, mk::Str(t, name));
}

Expression* MakeNullProtoObject(Tree* t) {
  return mk::CallMethod(t, mk::Id(t, "Object"), "create", {mk::Null(t)});
}

Expression* OwnPropAccess(Tree* t, std::string_view obj_var,
                          std::string_view name) {
  Expression* has = mk::CallMethod(t, mk::Id(t, "Object"), "hasOwn",
                                   {mk::Id(t, obj_var), mk::Str(t, name)});
  return mk::Cond(t, has, PropAccess(t, mk::Id(t, obj_var), name),
                  mk::Id(t, "undefined"));
}

fast::Property* SafeProp(Tree* t, std::string_view key, Expression* value) {
  if (IsSafePropertyIdent(key)) {
    return mk::Prop(t, key, value);
  }
  const bool computed = (key == "__proto__");
  return mk::Prop(t, mk::Str(t, key), value, computed);
}

Expression* MakeNum(Tree* t, double value) {
  if (std::isnan(value)) {
    return mk::Id(t, "NaN");
  }
  if (std::isinf(value)) {
    if (value < 0.0) {
      return mk::Unary(t, UnaryOp::kMinus, mk::Id(t, "Infinity"));
    }
    return mk::Id(t, "Infinity");
  }
  if (std::signbit(value)) {
    return mk::Unary(t, UnaryOp::kMinus, mk::Num(t, -value));
  }
  return mk::Num(t, value);
}

Expression* MakeI64(Tree* t, int64_t value) {
  if (value < 0) {
    const uint64_t mag = static_cast<uint64_t>(-(value + 1)) + 1u;
    return mk::Unary(t, UnaryOp::kMinus, mk::BigInt(t, std::to_string(mag)));
  }
  return mk::BigInt(t, std::to_string(static_cast<uint64_t>(value)));
}

Expression* MakeU64BigInt(Tree* t, uint64_t value) {
  return mk::BigInt(t, std::to_string(value));
}

Expression* MakeLimitValue(Tree* t, uint64_t value, bool is_64) {
  if (is_64) {
    return MakeU64BigInt(t, value);
  }
  return mk::Num(t, static_cast<double>(value));
}

Statement* GuardedTry(Builder& b, std::vector<Statement*> body) {
  return mk::Try(b.tree(), std::move(body), b.FreshName("e"), {});
}

Statement* MaybeGcStmt(Builder& b) {
  Tree* t = b.tree();
  Expression* is_fn = mk::Binary(
      t, BinaryOp::kStrictEq, mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "gc")),
      mk::Str(t, "function"));
  return mk::If(
      t, is_fn,
      mk::Block(t, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, "gc"), {}))}));
}

Statement* IfFunctionGuard(Tree* t, std::string_view fn_name,
                           std::vector<Statement*> body) {
  Expression* is_fn =
      mk::Binary(t, BinaryOp::kStrictEq,
                 mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, fn_name)),
                 mk::Str(t, "function"));
  return mk::If(t, is_fn, mk::Block(t, std::move(body)));
}

bool IsJsCompatibleValueType(const wasm::ValueType& vt,
                             const wasm::ModuleAnalysis& analysis) {
  using K = wasm::ValueTypeKind;
  switch (vt.kind) {
    case K::kV128:
    case K::kI8:
    case K::kI16:
    case K::kF16:
    case K::kExnRef:
    case K::kNoExnRef:
    case K::kContRef:
    case K::kNoContRef:
    case K::kWaitqueueRef:
    case K::kNoWaitqueueRef:
    case K::kStringViewWtf8:
    case K::kStringViewWtf16:
    case K::kStringViewIter:
    case K::kVoid:
    case K::kTop:
    case K::kBottom:
      return false;
    case K::kIndexedRef:
      return vt.type_index < analysis.types.size() &&
             analysis.types[vt.type_index].kind != wasm::TypeDefKind::kCont;
    default:
      return true;
  }
}

std::string_view JsApiTypeName(const wasm::ValueType& vt, bool for_table) {
  using K = wasm::ValueTypeKind;
  switch (vt.kind) {
    case K::kI32:
      return for_table ? "" : "i32";
    case K::kI64:
      return for_table ? "" : "i64";
    case K::kF32:
      return for_table ? "" : "f32";
    case K::kF64:
      return for_table ? "" : "f64";
    case K::kFuncRef:
      return "anyfunc";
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
    case K::kStringRef:
      return "stringref";
    case K::kExnRef:
      return for_table ? "" : "exnref";
    default:
      return "";
  }
}

CompileOptionsInfo DetectCompileOptions(const wasm::ModuleAnalysis& analysis) {
  CompileOptionsInfo info;
  bool valid_js_string = false;
  bool conflict_js_string = false;
  bool valid_text_encoder = false;
  bool conflict_text_encoder = false;
  bool valid_text_decoder = false;
  bool conflict_text_decoder = false;
  bool valid_js_prototypes = false;
  bool conflict_js_prototypes = false;

  for (const wasm::ImportInfo& imp : analysis.imports) {
    if (imp.kind != wasm::ImportExportKind::kFunction) {
      continue;
    }
    const BuiltinCollection col = CollectionForKind(imp.builtin_kind);
    if (col == BuiltinCollection::kJsString) {
      valid_js_string = true;
    } else if (col == BuiltinCollection::kTextEncoder) {
      valid_text_encoder = true;
    } else if (col == BuiltinCollection::kTextDecoder) {
      valid_text_decoder = true;
    } else if (col == BuiltinCollection::kJsPrototypes) {
      valid_js_prototypes = true;
    } else {
      const BuiltinCollection bad = ReservedBuiltinCollection(imp);
      if (bad == BuiltinCollection::kJsString) {
        conflict_js_string = true;
      } else if (bad == BuiltinCollection::kTextEncoder) {
        conflict_text_encoder = true;
      } else if (bad == BuiltinCollection::kTextDecoder) {
        conflict_text_decoder = true;
      } else if (bad == BuiltinCollection::kJsPrototypes) {
        conflict_js_prototypes = true;
      }
    }
  }
  info.needs_js_string = valid_js_string && !conflict_js_string;
  info.needs_text_encoder = valid_text_encoder && !conflict_text_encoder;
  info.needs_text_decoder = valid_text_decoder && !conflict_text_decoder;
  info.needs_js_prototypes = valid_js_prototypes && !conflict_js_prototypes;
  info.string_constants_module = std::string(analysis.StringConstantsModule());
  return info;
}

Expression* BuildCompileOptionsExpr(Tree* t, const CompileOptionsInfo& opts,
                                    bool force_extra_builtins) {
  const bool add_builtins = opts.needs_js_string || opts.needs_text_decoder ||
                            opts.needs_text_encoder ||
                            opts.needs_js_prototypes || force_extra_builtins;
  const bool add_str_const = !opts.string_constants_module.empty();
  if (!add_builtins && !add_str_const) {
    return nullptr;
  }
  std::vector<Node*> props;
  if (add_builtins) {
    std::vector<Expression*> names;
    if (opts.needs_js_string || force_extra_builtins) {
      names.push_back(mk::Str(t, "js-string"));
    }
    if (opts.needs_text_decoder || force_extra_builtins) {
      names.push_back(mk::Str(t, "text-decoder"));
    }
    if (opts.needs_text_encoder || force_extra_builtins) {
      names.push_back(mk::Str(t, "text-encoder"));
    }
    if (opts.needs_js_prototypes) {
      names.push_back(mk::Str(t, "js-prototypes"));
    }
    props.push_back(mk::Prop(t, "builtins", mk::Array(t, std::move(names))));
  }
  if (add_str_const) {
    props.push_back(mk::Prop(t, "importedStringConstants",
                             mk::Str(t, opts.string_constants_module)));
  }
  return mk::Object(t, std::move(props));
}

bool IsInsideWorkerCallback(Builder& b, Node* node) {
  Node* cur = node;
  while (cur != nullptr) {
    Node* parent = b.ParentOf(cur);
    if (parent != nullptr) {
      Expression* callee = nullptr;
      if (auto* call = parent->As<CallExpression>()) {
        callee = call->callee;
      } else if (auto* nw = parent->As<NewExpression>()) {
        callee = nw->callee;
      }
      if (auto* id = callee != nullptr ? callee->As<Identifier>() : nullptr;
          id != nullptr && id->name == "Worker") {
        return true;
      }
    }
    cur = parent;
  }
  return false;
}

size_t SafeAppendIndex(const std::vector<Statement*>& list,
                       size_t after_index) {
  size_t idx = std::min(after_index, list.size());
  while (idx < list.size() && !IsTerminatorStatement(list[idx])) {
    ++idx;
  }
  return idx;
}

bool ResolveTargetBinding(Builder& b, WasmBytesLiteral* lit,
                          bool single_module_in_program,
                          int max_inline_clone_bytes, TargetBinding* out) {
  Tree* t = b.tree();
  Node* parent = b.ParentOf(lit);
  // Check `const bytes = new Uint8Array([WasmBytesLiteral])`.
  if (auto* nw = parent != nullptr ? parent->As<NewExpression>() : nullptr;
      nw != nullptr && nw->callee != nullptr && nw->callee->Is<Identifier>() &&
      nw->callee->Cast<Identifier>()->name == "Uint8Array" &&
      nw->arguments.size() == 1 && nw->arguments[0] == lit) {
    Node* nw_parent = b.ParentOf(nw);
    if (auto* decl = nw_parent != nullptr ? nw_parent->As<VariableDeclarator>()
                                          : nullptr;
        decl != nullptr && decl->init == nw && decl->target != nullptr &&
        decl->target->Is<Identifier>()) {
      Node* vdecl_node = b.ParentOf(decl);
      if (auto* vdecl = vdecl_node != nullptr
                            ? vdecl_node->As<VariableDeclaration>()
                            : nullptr) {
        Builder::Slot vslot = b.SlotOf(vdecl);
        if (vslot.valid() &&
            (vslot.owner->Is<Program>() || vslot.owner->Is<BlockStatement>())) {
          std::string_view name = decl->target->Cast<Identifier>()->name;
          const bool can_append =
              vdecl->declaration_kind == VariableKind::kConst ||
              !IdentifierWrittenInList(*vslot.list, vslot.index + 1, name);
          size_t ins_idx = can_append
                               ? SafeAppendIndex(*vslot.list, vslot.index + 1)
                               : vslot.index + 1;
          out->lit = lit;
          out->bytes_var = name;
          out->insert_slot = Builder::Slot{vslot.list, ins_idx, vslot.owner};
          if (single_module_in_program) {
            out->existing_exports_var = FindVisibleExportsVar(
                *vslot.list, ins_idx, b.VisibleAtSlot(out->insert_slot));
          }
          return true;
        }
      }
    }
    // Inline `new Uint8Array(lit)` inside a statement: hoist when safe.
    Statement* enc = b.EnclosingStatement(nw);
    Builder::Slot eslot = enc != nullptr ? b.SlotOf(enc) : Builder::Slot{};
    if (eslot.valid() &&
        (eslot.owner->Is<Program>() || eslot.owner->Is<BlockStatement>()) &&
        (enc->Is<VariableDeclaration>() || enc->Is<ExpressionStatement>())) {
      // When `enc` sits inside a `try` block, hoist above the `try` so the
      // new statements still run if the `try` block throws.
      Builder::Slot target_slot = eslot;
      if (eslot.owner->Is<BlockStatement>()) {
        Node* blk_parent = b.ParentOf(eslot.owner);
        if (auto* tr = blk_parent != nullptr ? blk_parent->As<TryStatement>()
                                             : nullptr;
            tr != nullptr && tr->block == eslot.owner) {
          Builder::Slot try_slot = b.SlotOf(tr);
          if (try_slot.valid() && (try_slot.owner->Is<Program>() ||
                                   try_slot.owner->Is<BlockStatement>())) {
            target_slot = try_slot;
          }
        }
      }
      std::string_view name = b.FreshName("wb");
      out->lit = lit;
      out->bytes_var = name;
      out->hoist_before_stmt = true;
      out->hoist_slot = target_slot;
      out->hoist_replace_node = nw;
      out->hoist_decl_stmt = mk::Const(t, name, nw);
      const size_t ins_idx =
          SafeAppendIndex(*target_slot.list, target_slot.index + 1);
      out->insert_slot =
          Builder::Slot{target_slot.list, ins_idx, target_slot.owner};
      return true;
    }
  }

  // Check `const arr = [WasmBytesLiteral]`.
  if (auto* decl =
          parent != nullptr ? parent->As<VariableDeclarator>() : nullptr;
      decl != nullptr && decl->init == lit && decl->target != nullptr &&
      decl->target->Is<Identifier>()) {
    Node* vdecl_node = b.ParentOf(decl);
    if (auto* vdecl = vdecl_node != nullptr
                          ? vdecl_node->As<VariableDeclaration>()
                          : nullptr) {
      Builder::Slot vslot = b.SlotOf(vdecl);
      if (vslot.valid() &&
          (vslot.owner->Is<Program>() || vslot.owner->Is<BlockStatement>())) {
        std::string_view arr_name = decl->target->Cast<Identifier>()->name;
        const bool can_append =
            vdecl->declaration_kind == VariableKind::kConst ||
            !IdentifierWrittenInList(*vslot.list, vslot.index + 1, arr_name);
        const size_t ins_idx =
            can_append ? SafeAppendIndex(*vslot.list, vslot.index + 1)
                       : vslot.index + 1;
        std::string_view bytes_name = b.FreshName("wb");
        out->lit = lit;
        out->bytes_var = bytes_name;
        out->bytes_setup_stmt = mk::Const(
            t, bytes_name,
            mk::New(t, mk::Id(t, "Uint8Array"), {mk::Id(t, arr_name)}));
        out->insert_slot = Builder::Slot{vslot.list, ins_idx, vslot.owner};
        if (single_module_in_program) {
          out->existing_exports_var = FindVisibleExportsVar(
              *vslot.list, ins_idx, b.VisibleAtSlot(out->insert_slot));
        }
        return true;
      }
    }
  }

  // Fallback for any other inline literal inside a block or program statement.
  if (lit->bytes.size() >
      static_cast<size_t>(std::max(0, max_inline_clone_bytes))) {
    return false;
  }
  Statement* enc = b.EnclosingStatement(lit);
  while (enc != nullptr) {
    Builder::Slot eslot = b.SlotOf(enc);
    if (eslot.valid() &&
        (eslot.owner->Is<Program>() || eslot.owner->Is<BlockStatement>())) {
      const size_t ins_idx =
          IsTerminatorStatement(enc)
              ? eslot.index
              : SafeAppendIndex(*eslot.list, eslot.index + 1);
      std::string_view bytes_name = b.FreshName("wb");
      out->lit = lit;
      out->bytes_var = bytes_name;
      out->cloned_lit = mk::WasmBytes(t, lit->bytes);
      out->bytes_setup_stmt =
          mk::Const(t, bytes_name,
                    mk::New(t, mk::Id(t, "Uint8Array"), {out->cloned_lit}));
      out->insert_slot = Builder::Slot{eslot.list, ins_idx, eslot.owner};
      return true;
    }
    Node* enc_parent = b.ParentOf(enc);
    enc = enc_parent != nullptr ? b.EnclosingStatement(enc_parent) : nullptr;
  }
  return false;
}

Expression* MakeDefaultJsResult(Builder& b, const JsValuePool& pool,
                                const wasm::ValueType& vt) {
  Tree* t = b.tree();
  Random& r = b.rng();
  using K = wasm::ValueTypeKind;
  if (vt.kind == K::kI64) {
    return MakeI64(t, 0);
  }
  if (vt.IsNumeric()) {
    return mk::Num(t, 0);
  }
  if (vt.nullable) {
    return mk::Null(t);
  }
  switch (vt.kind) {
    case K::kExternRef:
    case K::kStringRef:
    case K::kExternString:
      return mk::Str(t, "wasm");
    case K::kAnyRef:
    case K::kEqRef:
    case K::kI31Ref:
      return mk::Num(t, 0);
    case K::kStructRef:
      return pool.natives
                 ? static_cast<Expression*>(mk::Native(t, "WasmStruct", {}))
                 : static_cast<Expression*>(mk::Null(t));
    case K::kArrayRef:
      return pool.natives
                 ? static_cast<Expression*>(mk::Native(t, "WasmArray", {}))
                 : static_cast<Expression*>(mk::Null(t));
    case K::kFuncRef: {
      std::string_view fn = FindMatchingWasmFunc(pool, r, vt);
      return !fn.empty() ? static_cast<Expression*>(mk::Id(t, fn))
                         : static_cast<Expression*>(mk::Null(t));
    }
    case K::kIndexedRef: {
      std::string_view ref = FindMatchingCapturedRef(pool, r, vt);
      if (!ref.empty()) {
        return mk::Id(t, ref);
      }
      std::string_view fn = FindMatchingWasmFunc(pool, r, vt);
      if (!fn.empty()) {
        return mk::Id(t, fn);
      }
      return mk::Null(t);
    }
    default:
      return mk::Null(t);
  }
}

Expression* MakeFreshJsRefArg(Builder& b, const JsValuePool& pool,
                              const wasm::ValueType& vt) {
  Tree* t = b.tree();
  Random& r = b.rng();
  using K = wasm::ValueTypeKind;
  switch (vt.kind) {
    case K::kFuncRef: {
      std::string_view fn = FindMatchingWasmFunc(pool, r, vt);
      return !fn.empty() ? static_cast<Expression*>(mk::Id(t, fn))
                         : static_cast<Expression*>(mk::Null(t));
    }
    case K::kIndexedRef: {
      if (vt.type_index < pool.analysis.types.size() &&
          pool.analysis.types[vt.type_index].kind ==
              wasm::TypeDefKind::kFunction) {
        std::string_view fn = FindMatchingWasmFunc(pool, r, vt);
        if (!fn.empty()) {
          return mk::Id(t, fn);
        }
      }
      std::string_view cap = FindMatchingCapturedRef(pool, r, vt);
      if (!cap.empty()) {
        return mk::Id(t, cap);
      }
      return mk::Null(t);
    }
    case K::kStructRef:
      return pool.natives
                 ? static_cast<Expression*>(mk::Native(t, "WasmStruct", {}))
                 : static_cast<Expression*>(mk::Null(t));
    case K::kArrayRef:
      return pool.natives
                 ? static_cast<Expression*>(mk::Native(t, "WasmArray", {}))
                 : static_cast<Expression*>(mk::Null(t));
    case K::kI31Ref: {
      const int bound = pool.arg_range;
      return MakeNum(t, static_cast<double>(r.Range(-bound, bound)));
    }
    case K::kEqRef: {
      const size_t k = r.Index(pool.natives ? 3 : 1);
      if (k == 1) {
        return mk::Native(t, "WasmStruct", {});
      }
      if (k == 2) {
        return mk::Native(t, "WasmArray", {});
      }
      const int bound = pool.arg_range;
      return MakeNum(t, static_cast<double>(r.Range(-bound, bound)));
    }
    case K::kStringRef:
    case K::kExternString:
      return mk::Str(t, r.Pick({"", "wasm", "redline"}));
    case K::kExternRef:
    case K::kAnyRef: {
      const size_t choices = pool.natives ? 7 : 5;
      const size_t k = r.Index(choices);
      if (k == 0) {
        const int bound = pool.arg_range;
        return MakeNum(t, static_cast<double>(r.Range(-bound, bound)));
      }
      if (k == 1) {
        return mk::Str(t, r.Pick({"wasm", "redline", ""}));
      }
      if (k == 2) {
        return mk::Object(t, {mk::Prop(t, "x", mk::Num(t, 1))});
      }
      if (k == 3) {
        return mk::Array(t, {mk::Num(t, 1), mk::Num(t, 2)});
      }
      if (k == 4) {
        return mk::ArrowExpr(t, {}, mk::Num(t, 1));
      }
      if (k == 5) {
        return mk::Native(t, "WasmStruct", {});
      }
      return mk::Native(t, "WasmArray", {});
    }
    default:
      return mk::Null(t);
  }
}

Expression* MakeTypedJsArg(Builder& b, const JsValuePool& pool,
                           const wasm::ValueType& vt, bool prefer_alt) {
  Tree* t = b.tree();
  Random& r = b.rng();
  using K = wasm::ValueTypeKind;

  if (vt.IsRef()) {
    if (vt.nullable && !prefer_alt && r.Chance(pool.null_ref_chance)) {
      return mk::Null(t);
    }
    if (r.Chance(pool.gc_reuse_chance)) {
      std::string_view cap = FindMatchingCapturedRef(pool, r, vt);
      if (!cap.empty()) {
        if (!vt.nullable && vt.kind != K::kIndexedRef) {
          return mk::Logical(t, fast::LogicalOp::kNullish, mk::Id(t, cap),
                             MakeFreshJsRefArg(b, pool, vt));
        }
        return mk::Id(t, cap);
      }
    }
    return MakeFreshJsRefArg(b, pool, vt);
  }

  const int bound = pool.arg_range;
  if (vt.kind == K::kI64) {
    if (prefer_alt || r.Chance(pool.edge_arg_chance)) {
      return MakeI64(t, wasm::PickInterestingI64(r, pool.numbers));
    }
    return MakeI64(t, r.Range(-bound, bound));
  }
  if (vt.kind == K::kI32) {
    if (prefer_alt || r.Chance(pool.edge_arg_chance)) {
      return MakeNum(
          t, static_cast<double>(wasm::PickInterestingI32(r, pool.numbers)));
    }
    return MakeNum(t, static_cast<double>(r.Range(-bound, bound)));
  }
  if (vt.kind == K::kF32) {
    if (prefer_alt || r.Chance(pool.edge_arg_chance)) {
      return MakeNum(
          t, static_cast<double>(wasm::PickInterestingF32(r, pool.numbers)));
    }
    return MakeNum(t, r.Double() * static_cast<double>(bound));
  }
  if (prefer_alt || r.Chance(pool.edge_arg_chance)) {
    return MakeNum(t, wasm::PickInterestingF64(r, pool.numbers));
  }
  return MakeNum(t, r.Double() * static_cast<double>(bound));
}

namespace {

Expression* MaybeBuildWellKnownImportExpr(Tree* t, Random& r,
                                          const wasm::FunctionSigInfo& sig) {
  using K = wasm::ValueTypeKind;
  auto is_extern = [](const wasm::ValueType& vt) {
    return vt.kind == K::kExternRef && !vt.shared;
  };
  auto is_stringref = [](const wasm::ValueType& vt) {
    return vt.kind == K::kStringRef && !vt.shared;
  };

  if (sig.params.size() == 1 && sig.results.size() == 1 &&
      sig.params[0].kind == K::kF64 && sig.results[0].kind == K::kF64) {
    const char* name = r.Pick(
        {"sin", "cos", "exp", "log", "sqrt", "tan", "acos", "asin", "atan"});
    return mk::Member(t, mk::Id(t, "Math"), name);
  }
  if (sig.params.size() == 2 && sig.results.size() == 1 &&
      sig.params[0].kind == K::kF64 && sig.params[1].kind == K::kF64 &&
      sig.results[0].kind == K::kF64) {
    return mk::Member(t, mk::Id(t, "Math"), r.Coin() ? "pow" : "atan2");
  }
  if (sig.results.size() == 1 && is_extern(sig.results[0]) &&
      ((sig.params.size() == 2 && sig.params[0].kind == K::kI32 &&
        sig.params[1].kind == K::kI32) ||
       (sig.params.size() == 1 && sig.params[0].kind == K::kF64))) {
    return BindPrototypeCall(
        t, mk::Member(t, mk::Member(t, mk::Id(t, "Number"), "prototype"),
                      "toString"));
  }
  if (sig.params.size() == 1 && sig.results.size() == 1 &&
      is_stringref(sig.params[0]) && sig.results[0].kind == K::kF64) {
    return mk::Id(t, "parseFloat");
  }
  if (sig.params.size() == 1 && sig.results.size() == 1 &&
      ((is_extern(sig.params[0]) && is_extern(sig.results[0])) ||
       (is_stringref(sig.params[0]) && is_stringref(sig.results[0])))) {
    return BindPrototypeCall(
        t, mk::Member(t, mk::Member(t, mk::Id(t, "String"), "prototype"),
                      "toLowerCase"));
  }
  if (sig.params.size() == 3 && sig.results.size() == 1 &&
      is_extern(sig.params[0]) && is_extern(sig.params[1]) &&
      sig.params[2].kind == K::kI32 && sig.results[0].kind == K::kI32) {
    return BindPrototypeCall(
        t, mk::Member(t, mk::Member(t, mk::Id(t, "String"), "prototype"),
                      "indexOf"));
  }
  if (sig.params.size() == 3 && sig.results.size() == 1 &&
      is_extern(sig.params[0]) && sig.params[1].kind == K::kI32 &&
      sig.params[2].kind == K::kI32) {
    const char* name = nullptr;
    if (sig.results[0].kind == K::kI32) {
      name = r.Pick({"getInt32", "getUint32", "getInt16", "getUint16"});
    } else if (sig.results[0].kind == K::kF32) {
      name = "getFloat32";
    } else if (sig.results[0].kind == K::kF64) {
      name = "getFloat64";
    } else if (sig.results[0].kind == K::kI64) {
      name = r.Coin() ? "getBigInt64" : "getBigUint64";
    }
    if (name != nullptr) {
      return BindPrototypeCall(
          t, mk::Member(t, mk::Member(t, mk::Id(t, "DataView"), "prototype"),
                        name));
    }
  }
  if (sig.params.size() == 2 && sig.results.size() == 1 &&
      is_extern(sig.params[0]) && sig.params[1].kind == K::kI32 &&
      sig.results[0].kind == K::kI32) {
    return BindPrototypeCall(
        t, mk::Member(t, mk::Member(t, mk::Id(t, "DataView"), "prototype"),
                      r.Coin() ? "getInt8" : "getUint8"));
  }
  if (sig.params.size() == 3 && sig.results.empty() &&
      is_extern(sig.params[0]) && sig.params[1].kind == K::kI32 &&
      sig.params[2].kind == K::kI32) {
    return BindPrototypeCall(
        t, mk::Member(t, mk::Member(t, mk::Id(t, "DataView"), "prototype"),
                      r.Coin() ? "setInt8" : "setUint8"));
  }
  if (sig.params.size() == 4 && sig.results.empty() &&
      is_extern(sig.params[0]) && sig.params[1].kind == K::kI32 &&
      sig.params[3].kind == K::kI32) {
    const char* name = nullptr;
    if (sig.params[2].kind == K::kI32) {
      name = r.Pick({"setInt32", "setUint32", "setInt16", "setUint16"});
    } else if (sig.params[2].kind == K::kF32) {
      name = "setFloat32";
    } else if (sig.params[2].kind == K::kF64) {
      name = "setFloat64";
    } else if (sig.params[2].kind == K::kI64) {
      name = r.Coin() ? "setBigInt64" : "setBigUint64";
    }
    if (name != nullptr) {
      return BindPrototypeCall(
          t, mk::Member(t, mk::Member(t, mk::Id(t, "DataView"), "prototype"),
                        name));
    }
  }
  if (sig.params.size() == 1 && sig.results.size() == 1 &&
      is_extern(sig.params[0]) && sig.results[0].kind == K::kF64) {
    Expression* desc =
        mk::CallMethod(t, mk::Id(t, "Object"), "getOwnPropertyDescriptor",
                       {mk::Member(t, mk::Id(t, "DataView"), "prototype"),
                        mk::Str(t, "byteLength")});
    return BindPrototypeCall(t, mk::Member(t, desc, "get"));
  }
  return nullptr;
}

}  // namespace

Expression* BindPrototypeCall(Tree* t, Expression* target) {
  Expression* fn_call =
      mk::Member(t, mk::Member(t, mk::Id(t, "Function"), "prototype"), "call");
  return mk::CallMethod(t, fn_call, "bind", {target});
}

BuiltImportObject BuildRuntimeImports(Builder& b, const JsValuePool& pool,
                                      const CompileOptionsInfo& compile_opts,
                                      const RuntimeImportOptions& opts) {
  BuiltImportObject out;
  Tree* t = b.tree();
  Random& r = b.rng();

  // Group non-compile-time imports by module name in deterministic order.
  std::vector<std::pair<std::string, std::vector<size_t>>> by_module;
  for (size_t i = 0; i < pool.analysis.imports.size(); ++i) {
    const wasm::ImportInfo& imp = pool.analysis.imports[i];
    if (compile_opts.IsCompileTimeImport(imp, pool.analysis)) {
      continue;
    }
    auto it = std::ranges::find_if(by_module, [&](const auto& entry) {
      return entry.first == imp.module_name;
    });
    if (it == by_module.end()) {
      by_module.emplace_back(imp.module_name, std::vector<size_t>{i});
    } else {
      it->second.push_back(i);
    }
  }

  std::string_view state_var;
  auto ensure_state = [&]() -> std::string_view {
    if (state_var.empty()) {
      state_var = b.FreshName("wcnt");
      out.setup_stmts.push_back(mk::Let(t, state_var, mk::Num(t, 0)));
    }
    return state_var;
  };

  std::vector<Node*> top_props;
  top_props.reserve(by_module.size());

  for (const auto& [mod_name, indices] : by_module) {
    std::vector<Node*> mod_props;
    mod_props.reserve(indices.size());

    for (size_t idx : indices) {
      const wasm::ImportInfo& imp = pool.analysis.imports[idx];
      Expression* val_expr = nullptr;

      switch (imp.kind) {
        case wasm::ImportExportKind::kFunction: {
          const wasm::FunctionSigInfo& sig =
              pool.analysis.FunctionSig(imp.index);
          if (opts.match_well_known_imports &&
              r.Chance(opts.match_well_known_imports_chance)) {
            if (Expression* wki = MaybeBuildWellKnownImportExpr(t, r, sig)) {
              val_expr = wki;
              break;
            }
          }
          std::vector<std::string_view> params;
          params.reserve(sig.params.size());
          for (size_t p = 0; p < sig.params.size(); ++p) {
            params.push_back(b.FreshName("p"));
          }
          std::vector<Statement*> fn_body;
          const bool use_async =
              opts.suspending && r.Chance(opts.jspi_async_import_chance);
          if (use_async) {
            Expression* resolved = mk::CallMethod(t, mk::Id(t, "Promise"),
                                                  "resolve", {mk::Num(t, 0)});
            fn_body.push_back(mk::ExprStmt(t, mk::Await(t, resolved)));
          }

          std::string_view cnt = ensure_state();
          Expression* inc = mk::Binary(
              t, BinaryOp::kBitOr,
              mk::Binary(t, BinaryOp::kAdd, mk::Id(t, cnt), mk::Num(t, 1)),
              mk::Num(t, 0));
          fn_body.push_back(
              mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cnt), inc)));

          if (!opts.cb_mode_var.empty() &&
              opts.enable_exception_stack_callbacks) {
            // Mode 1: throw a JS Error through live Wasm frames.
            Expression* throw_js =
                mk::New(t, mk::Id(t, "Error"), {mk::Str(t, "wasm_js_err")});
            fn_body.push_back(
                mk::If(t,
                       mk::Binary(t, BinaryOp::kStrictEq,
                                  mk::Id(t, opts.cb_mode_var), mk::Num(t, 1)),
                       mk::Block(t, {mk::Throw(t, throw_js)})));

            // Mode 2: read `Error.stack` while Wasm frames sit on stack.
            std::string_view tr_var = b.FreshName("wtr");
            fn_body.push_back(mk::If(
                t,
                mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, opts.cb_mode_var),
                           mk::Num(t, 2)),
                mk::Block(
                    t, {GuardedTry(
                           b, {mk::Const(t, tr_var,
                                         mk::New(t, mk::Id(t, "Error"),
                                                 {mk::Str(t, "wasm_trace")})),
                               mk::ExprStmt(t, mk::Member(t, mk::Id(t, tr_var),
                                                          "stack"))})})));

            // Mode 3: call a throwing Wasm export or throw a Wasm Exception.
            std::vector<Statement*> wasm_ex_body;
            if (!opts.wasm_throw_fn_var.empty()) {
              wasm_ex_body.push_back(IfFunctionGuard(
                  t, opts.wasm_throw_fn_var,
                  {mk::ExprStmt(
                      t, mk::Call(t, mk::Id(t, opts.wasm_throw_fn_var), {}))}));
            }
            if (!opts.wasm_tag_var.empty()) {
              std::vector<Expression*> tag_vals;
              tag_vals.reserve(opts.wasm_tag_params.size());
              for (const wasm::ValueType& pt : opts.wasm_tag_params) {
                tag_vals.push_back(MakeDefaultJsResult(b, pool, pt));
              }
              Expression* ex_obj = mk::New(
                  t, mk::Member(t, mk::Id(t, "WebAssembly"), "Exception"),
                  {mk::Id(t, opts.wasm_tag_var),
                   mk::Array(t, std::move(tag_vals)),
                   mk::Object(t,
                              {mk::Prop(t, "traceStack", mk::Bool(t, true))})});
              wasm_ex_body.push_back(
                  mk::If(t, mk::Id(t, opts.wasm_tag_var),
                         mk::Block(t, {mk::Throw(t, ex_obj)})));
            }
            if (!wasm_ex_body.empty()) {
              fn_body.push_back(
                  mk::If(t,
                         mk::Binary(t, BinaryOp::kStrictEq,
                                    mk::Id(t, opts.cb_mode_var), mk::Num(t, 3)),
                         mk::Block(t, std::move(wasm_ex_body))));
            }

            // Mode 4: unbounded mutual recursion to trigger stack overflow.
            if (!opts.reenter_fn_var.empty()) {
              fn_body.push_back(mk::If(
                  t,
                  mk::Binary(t, BinaryOp::kStrictEq,
                             mk::Id(t, opts.cb_mode_var), mk::Num(t, 4)),
                  mk::Block(
                      t, {IfFunctionGuard(
                             t, opts.reenter_fn_var,
                             {mk::ExprStmt(
                                 t, mk::Call(t, mk::Id(t, opts.reenter_fn_var),
                                             {}))})})));
            }
          }

          if (!opts.cb_mode_var.empty() && opts.enable_debugger_callback) {
            // Mode 5: break inside debugger and sample profiler in callback.
            std::vector<Statement*> dbg_body = {
                t->New<fast::DebuggerStatement>(),
            };
            if (opts.trigger_profiler_sample) {
              Expression* has_prof = mk::Logical(
                  t, fast::LogicalOp::kAnd,
                  mk::Binary(t, BinaryOp::kStrictEq,
                             mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "d8")),
                             mk::Str(t, "object")),
                  mk::Logical(t, fast::LogicalOp::kAnd, mk::Id(t, "d8"),
                              mk::Member(t, mk::Id(t, "d8"), "profiler")));
              dbg_body.push_back(mk::If(
                  t, has_prof,
                  mk::Block(
                      t,
                      {mk::ExprStmt(
                          t, mk::CallMethod(
                                 t, mk::Member(t, mk::Id(t, "d8"), "profiler"),
                                 "triggerSample", {}))})));
            }
            fn_body.push_back(
                mk::If(t,
                       mk::Binary(t, BinaryOp::kStrictEq,
                                  mk::Id(t, opts.cb_mode_var), mk::Num(t, 5)),
                       mk::Block(t, std::move(dbg_body))));
          }

          if (opts.reentrant && !opts.reenter_fn_var.empty() &&
              !opts.depth_var.empty()) {
            const int max_depth = opts.reentrant_max_depth;
            Expression* cond = mk::Logical(
                t, fast::LogicalOp::kAnd,
                mk::Binary(t, BinaryOp::kStrictEq,
                           mk::Unary(t, UnaryOp::kTypeof,
                                     mk::Id(t, opts.reenter_fn_var)),
                           mk::Str(t, "function")),
                mk::Binary(t, BinaryOp::kLessThan, mk::Id(t, opts.depth_var),
                           mk::Num(t, static_cast<double>(max_depth))));
            std::vector<Statement*> inner;
            inner.push_back(
                mk::ExprStmt(t, mk::Update(t, fast::UpdateOp::kIncrement, false,
                                           mk::Id(t, opts.depth_var))));
            inner.push_back(GuardedTry(
                b, {mk::ExprStmt(
                       t, mk::Call(t, mk::Id(t, opts.reenter_fn_var), {}))}));
            if (opts.gc_in_callback) {
              inner.push_back(MaybeGcStmt(b));
            }
            inner.push_back(
                mk::ExprStmt(t, mk::Update(t, fast::UpdateOp::kDecrement, false,
                                           mk::Id(t, opts.depth_var))));
            fn_body.push_back(mk::If(t, cond, mk::Block(t, std::move(inner))));
          } else if (opts.gc_in_callback) {
            fn_body.push_back(MaybeGcStmt(b));
          }

          if (sig.results.size() == 1) {
            Expression* rv = MakeDefaultJsResult(b, pool, sig.results[0]);
            if (opts.suspending && !use_async) {
              rv = mk::CallMethod(t, mk::Id(t, "Promise"), "resolve", {rv});
            }
            fn_body.push_back(mk::Return(t, rv));
          } else if (sig.results.size() > 1) {
            std::vector<Expression*> elems;
            elems.reserve(sig.results.size());
            for (const wasm::ValueType& rt : sig.results) {
              elems.push_back(MakeDefaultJsResult(b, pool, rt));
            }
            Expression* rv = mk::Array(t, std::move(elems));
            if (opts.suspending && !use_async) {
              rv = mk::CallMethod(t, mk::Id(t, "Promise"), "resolve", {rv});
            }
            fn_body.push_back(mk::Return(t, rv));
          } else if (opts.suspending && !use_async) {
            fn_body.push_back(mk::Return(
                t, mk::CallMethod(t, mk::Id(t, "Promise"), "resolve", {})));
          }

          Expression* arrow =
              mk::Arrow(t, std::move(params), std::move(fn_body), use_async);
          if (opts.suspending) {
            val_expr = mk::New(
                t, mk::Member(t, mk::Id(t, "WebAssembly"), "Suspending"),
                {arrow});
          } else {
            val_expr = arrow;
          }
          break;
        }

        case wasm::ImportExportKind::kMemory: {
          if (imp.index < pool.analysis.memories.size()) {
            const wasm::MemoryInfo& mi = pool.analysis.memories[imp.index];
            if (mi.is_shared && !opts.shared_memory_override_var.empty() &&
                out.shared_memories.empty()) {
              out.shared_memories.push_back(SharedResourceBinding{
                  opts.shared_memory_override_var, imp.index});
              val_expr = mk::Id(t, opts.shared_memory_override_var);
              break;
            }
            const uint32_t max_mem_cap =
                static_cast<uint32_t>(std::max(0, opts.max_memory_pages));
            const uint32_t init_p = std::min(mi.initial_pages, max_mem_cap);
            std::vector<Node*> desc;
            desc.push_back(mk::Prop(t, "initial",
                                    MakeLimitValue(t, init_p, mi.is_memory64)));
            if (mi.has_maximum_pages || mi.is_shared) {
              const uint64_t raw_max =
                  mi.has_maximum_pages
                      ? mi.maximum_pages
                      : static_cast<uint64_t>(init_p) +
                            static_cast<uint64_t>(std::max(0, opts.grow_delta));
              const uint64_t max_p = std::max<uint64_t>(
                  init_p, std::min<uint64_t>(raw_max, max_mem_cap));
              desc.push_back(mk::Prop(
                  t, "maximum", MakeLimitValue(t, max_p, mi.is_memory64)));
            }
            if (mi.is_memory64) {
              desc.push_back(mk::Prop(t, "address", mk::Str(t, "i64")));
            }
            if (mi.is_shared) {
              desc.push_back(mk::Prop(t, "shared", mk::Bool(t, true)));
            }
            std::string_view mvar = b.FreshName("shMem");
            out.setup_stmts.push_back(mk::Let(t, mvar, mk::Null(t)));
            out.setup_stmts.push_back(GuardedTry(
                b, {mk::ExprStmt(
                       t, mk::Assign(
                              t, mk::Id(t, mvar),
                              mk::New(t,
                                      mk::Member(t, mk::Id(t, "WebAssembly"),
                                                 "Memory"),
                                      {mk::Object(t, std::move(desc))})))}));
            out.shared_memories.push_back(
                SharedResourceBinding{mvar, imp.index});
            val_expr = mk::Id(t, mvar);
          } else {
            val_expr = mk::Null(t);
          }
          break;
        }

        case wasm::ImportExportKind::kTable: {
          if (imp.index < pool.analysis.tables.size()) {
            const wasm::TableInfo& ti = pool.analysis.tables[imp.index];
            std::string_view elem_name =
                JsApiTypeName(ti.element_type, /*for_table=*/true);
            if (elem_name.empty()) {
              elem_name = "anyfunc";
            }
            const uint32_t max_tab_cap =
                static_cast<uint32_t>(std::max(0, opts.max_table_size));
            const uint32_t init_sz = std::min(ti.initial_size, max_tab_cap);
            std::vector<Node*> desc;
            desc.push_back(mk::Prop(t, "element", mk::Str(t, elem_name)));
            desc.push_back(mk::Prop(t, "initial",
                                    MakeLimitValue(t, init_sz, ti.is_table64)));
            if (ti.has_maximum_size) {
              const uint64_t max_sz = std::max<uint64_t>(
                  init_sz, std::min<uint64_t>(ti.maximum_size, max_tab_cap));
              desc.push_back(mk::Prop(
                  t, "maximum", MakeLimitValue(t, max_sz, ti.is_table64)));
            }
            if (ti.is_table64) {
              desc.push_back(mk::Prop(t, "address", mk::Str(t, "i64")));
            }
            std::string_view tvar = b.FreshName("shTab");
            out.setup_stmts.push_back(mk::Let(t, tvar, mk::Null(t)));
            out.setup_stmts.push_back(GuardedTry(
                b, {mk::ExprStmt(
                       t, mk::Assign(
                              t, mk::Id(t, tvar),
                              mk::New(t,
                                      mk::Member(t, mk::Id(t, "WebAssembly"),
                                                 "Table"),
                                      {mk::Object(t, std::move(desc))})))}));
            out.shared_tables.push_back(SharedResourceBinding{tvar, imp.index});
            val_expr = mk::Id(t, tvar);
          } else {
            val_expr = mk::Null(t);
          }
          break;
        }

        case wasm::ImportExportKind::kGlobal: {
          if (imp.index < pool.analysis.globals.size()) {
            const wasm::GlobalInfo& gi = pool.analysis.globals[imp.index];
            std::string_view tname =
                JsApiTypeName(gi.type, /*for_table=*/false);
            if (tname.empty()) {
              tname = "i32";
            }
            std::vector<Node*> desc = {
                mk::Prop(t, "value", mk::Str(t, tname)),
                mk::Prop(t, "mutable", mk::Bool(t, gi.mut)),
            };
            std::string_view gvar = b.FreshName("shGlob");
            out.setup_stmts.push_back(mk::Let(t, gvar, mk::Null(t)));
            out.setup_stmts.push_back(GuardedTry(
                b, {mk::ExprStmt(
                       t, mk::Assign(
                              t, mk::Id(t, gvar),
                              mk::New(
                                  t,
                                  mk::Member(t, mk::Id(t, "WebAssembly"),
                                             "Global"),
                                  {mk::Object(t, std::move(desc)),
                                   MakeDefaultJsResult(b, pool, gi.type)})))}));
            out.shared_globals.push_back(
                SharedResourceBinding{gvar, imp.index});
            val_expr = mk::Id(t, gvar);
          } else {
            val_expr = mk::Null(t);
          }
          break;
        }

        case wasm::ImportExportKind::kTag: {
          if (imp.index < pool.analysis.tags.size()) {
            const wasm::TagInfo& tag = pool.analysis.tags[imp.index];
            const bool can_use_jstag =
                tag.params.size() == 1 &&
                tag.params[0].kind == wasm::ValueTypeKind::kExternRef &&
                tag.params[0].nullable;
            if (can_use_jstag && (imp.field_name == "jstag" || r.Coin())) {
              val_expr = mk::Member(t, mk::Id(t, "WebAssembly"), "JSTag");
            } else {
              std::vector<Expression*> pnames;
              pnames.reserve(tag.params.size());
              for (const wasm::ValueType& pt : tag.params) {
                std::string_view pn = JsApiTypeName(pt, /*for_table=*/false);
                pnames.push_back(mk::Str(t, pn.empty() ? "i32" : pn));
              }
              Expression* tdesc = mk::Object(
                  t,
                  {mk::Prop(t, "parameters", mk::Array(t, std::move(pnames)))});
              std::string_view tgvar = b.FreshName("shTag");
              out.setup_stmts.push_back(mk::Let(t, tgvar, mk::Null(t)));
              out.setup_stmts.push_back(GuardedTry(
                  b, {mk::ExprStmt(
                         t, mk::Assign(
                                t, mk::Id(t, tgvar),
                                mk::New(t,
                                        mk::Member(t, mk::Id(t, "WebAssembly"),
                                                   "Tag"),
                                        {tdesc})))}));
              out.shared_tags.push_back(
                  SharedResourceBinding{tgvar, imp.index});
              val_expr = mk::Id(t, tgvar);
            }
          } else {
            val_expr = mk::Null(t);
          }
          break;
        }
      }

      mod_props.push_back(SafeProp(t, imp.field_name, val_expr));
    }
    top_props.push_back(
        SafeProp(t, mod_name, mk::Object(t, std::move(mod_props))));
  }

  out.import_obj_var = b.FreshName("wimp");
  out.setup_stmts.push_back(
      mk::Const(t, out.import_obj_var, mk::Object(t, std::move(top_props))));
  return out;
}

void EmitFreshInstance(Builder& b, std::string_view bytes_var,
                       const CompileOptionsInfo& compile_opts,
                       bool force_extra_builtins,
                       std::string_view import_obj_var,
                       std::string_view* mod_var, std::string_view* exports_var,
                       std::vector<Statement*>* out) {
  Tree* t = b.tree();
  *mod_var = b.FreshName("wmod");
  *exports_var = b.FreshName("wexp");
  out->push_back(mk::Let(t, *mod_var, mk::Null(t)));
  out->push_back(mk::Let(t, *exports_var, MakeNullProtoObject(t)));

  std::vector<Expression*> mod_args = {mk::Id(t, bytes_var)};
  if (Expression* opts_expr =
          BuildCompileOptionsExpr(t, compile_opts, force_extra_builtins)) {
    mod_args.push_back(opts_expr);
  }
  std::string_view inst_var = b.FreshName("winst");
  Expression* mod_new =
      mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
              std::move(mod_args));
  Expression* inst_new =
      mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
              {mk::Id(t, *mod_var), mk::Id(t, import_obj_var)});
  out->push_back(GuardedTry(
      b, {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, *mod_var), mod_new)),
          mk::Const(t, inst_var, inst_new),
          mk::ExprStmt(
              t, mk::Assign(t, mk::Id(t, *exports_var),
                            mk::Member(t, mk::Id(t, inst_var), "exports")))}));
}

std::string_view MakeSafeExportsVar(Builder& b, std::string_view raw_var,
                                    std::vector<Statement*>* out) {
  Tree* t = b.tree();
  std::string_view safe_var = b.FreshName("wex");
  Expression* is_obj = mk::Logical(
      t, fast::LogicalOp::kAnd,
      mk::Binary(t, BinaryOp::kStrictEq,
                 mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, raw_var)),
                 mk::Str(t, "object")),
      mk::Binary(t, BinaryOp::kStrictNotEq, mk::Id(t, raw_var), mk::Null(t)));
  out->push_back(mk::Const(
      t, safe_var,
      mk::Cond(t, is_obj, mk::Id(t, raw_var), MakeNullProtoObject(t))));
  return safe_var;
}

namespace {

bool IsWebAssemblyMember(const Expression* expr, std::string_view prop) {
  const auto* mem = expr != nullptr ? expr->As<MemberExpression>() : nullptr;
  if (mem == nullptr || mem->computed || mem->object == nullptr ||
      mem->property == nullptr || !mem->object->Is<Identifier>() ||
      !mem->property->Is<Identifier>()) {
    return false;
  }
  return mem->object->Cast<Identifier>()->name == "WebAssembly" &&
         mem->property->Cast<Identifier>()->name == prop;
}

bool IsNamedD8Call(const Expression* expr, std::string_view ns,
                   std::string_view method) {
  const auto* outer = expr != nullptr ? expr->As<MemberExpression>() : nullptr;
  if (outer == nullptr || outer->computed || outer->property == nullptr ||
      !outer->property->Is<Identifier>() ||
      outer->property->Cast<Identifier>()->name != method) {
    return false;
  }
  const auto* inner = outer->object != nullptr
                          ? outer->object->As<MemberExpression>()
                          : nullptr;
  if (inner == nullptr || inner->computed || inner->object == nullptr ||
      inner->property == nullptr || !inner->object->Is<Identifier>() ||
      !inner->property->Is<Identifier>()) {
    return false;
  }
  return inner->object->Cast<Identifier>()->name == "d8" &&
         inner->property->Cast<Identifier>()->name == ns;
}

bool IsSafeExportsWrapper(const fast::ConditionalExpression* cond) {
  if (cond == nullptr || cond->test == nullptr || cond->consequent == nullptr ||
      !cond->consequent->Is<Identifier>()) {
    return false;
  }
  const auto* logic = cond->test->As<fast::LogicalExpression>();
  if (logic == nullptr || logic->op != fast::LogicalOp::kAnd ||
      logic->left == nullptr || logic->right == nullptr) {
    return false;
  }
  const auto* eq = logic->left->As<fast::BinaryExpression>();
  const auto* neq = logic->right->As<fast::BinaryExpression>();
  if (eq == nullptr || eq->op != BinaryOp::kStrictEq || neq == nullptr ||
      neq->op != BinaryOp::kStrictNotEq) {
    return false;
  }
  const auto* tp =
      eq->left != nullptr ? eq->left->As<fast::UnaryExpression>() : nullptr;
  const auto* eq_str =
      eq->right != nullptr ? eq->right->As<fast::StringLiteral>() : nullptr;
  return tp != nullptr && tp->op == UnaryOp::kTypeof &&
         tp->argument != nullptr && tp->argument->Is<Identifier>() &&
         eq_str != nullptr && eq_str->value == "object" &&
         neq->right != nullptr && neq->right->Is<fast::NullLiteral>();
}

}  // namespace

WasmProgramStats CollectWasmProgramStats(Builder& b) {
  WasmProgramStats stats;
  fast::Walk(b.tree()->root(), [&](Node* n) {
    if (const auto* lit = n->As<WasmBytesLiteral>()) {
      if (lit->bytes.size() >= wasm::kWasmHeaderSize) {
        ++stats.module_literals;
        stats.module_bytes += lit->bytes.size();
      }
      return true;
    }
    if (const auto* nw = n->As<NewExpression>()) {
      if (IsWebAssemblyMember(nw->callee, "Instance") ||
          (nw->callee != nullptr && nw->callee->Is<Identifier>() &&
           nw->callee->Cast<Identifier>()->name == "Worker")) {
        ++stats.driver_blocks;
      }
      return true;
    }
    if (const auto* call = n->As<CallExpression>()) {
      if (IsWebAssemblyMember(call->callee, "instantiate") ||
          IsWebAssemblyMember(call->callee, "instantiateStreaming") ||
          IsWebAssemblyMember(call->callee, "compile") ||
          IsWebAssemblyMember(call->callee, "compileStreaming") ||
          IsNamedD8Call(call->callee, "wasm", "deserializeModule") ||
          IsNamedD8Call(call->callee, "profiler", "setOnProfileEndListener")) {
        ++stats.driver_blocks;
      }
      return true;
    }
    if (const auto* cond = n->As<fast::ConditionalExpression>()) {
      if (IsSafeExportsWrapper(cond)) {
        ++stats.driver_blocks;
      }
      return true;
    }
    return true;
  });
  return stats;
}

bool ExceedsWasmProgramLimits(const WasmProgramStats& stats,
                              const WasmProgramLimits& limits) {
  if (limits.max_modules >= 0 &&
      stats.module_literals > static_cast<size_t>(limits.max_modules)) {
    return true;
  }
  if (limits.max_wasm_bytes >= 0 &&
      stats.module_bytes > static_cast<size_t>(limits.max_wasm_bytes)) {
    return true;
  }
  if (limits.max_drivers >= 0 &&
      stats.driver_blocks > static_cast<size_t>(limits.max_drivers)) {
    return true;
  }
  return false;
}

}  // namespace wasm_drive
}  // namespace redline
