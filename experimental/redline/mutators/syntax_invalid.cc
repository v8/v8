// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/syntax_invalid.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/lexer.h"
#include "experimental/redline/fast/printer.h"

namespace redline {

namespace {

using fast::ArrowFunctionExpression;
using fast::CallExpression;
using fast::EmptyStatement;
using fast::Expression;
using fast::ExpressionStatement;
using fast::FunctionDeclaration;
using fast::FunctionExpression;
using fast::Identifier;
using fast::ImportExpression;
using fast::MemberExpression;
using fast::MethodDefinition;
using fast::NewExpression;
using fast::Node;
using fast::PropertyDefinition;
using fast::SequenceExpression;
using fast::SpreadElement;
using fast::Statement;
using fast::StaticBlock;
using fast::StringLiteral;
using fast::Tok;
using fast::Tree;
using fast::TryStatement;

constexpr std::string_view kStrictPrefix = "'use strict'; ";
constexpr std::string_view kDataUrlPrefix = "data:text/javascript,";
constexpr std::string_view kEditChars =
    "abcxyz0189 _-.,;:/\\'\"`$#@!?%&*+=<>()[]{}|~^\n";

REDLINE_TUNABLE(kEditExistingChance,
                "mutators.SyntaxInvalid.edit_existing_chance", 0.65, 0.0, 1.0,
                "probability of editing an existing guarded parse string "
                "instead of inserting a new one");
REDLINE_TUNABLE(kMaxEdits, "mutators.SyntaxInvalid.max_edits", 3, 1, 16,
                "maximum token edits applied in one mutation");
REDLINE_TUNABLE(kMaxSpanTokens, "mutators.SyntaxInvalid.max_span_tokens", 3, 1,
                16,
                "maximum contiguous tokens deleted, duplicated, wrapped, or "
                "spliced in one edit");
REDLINE_TUNABLE(kMaxSourceBytes, "mutators.SyntaxInvalid.max_source_bytes",
                2048, 64, 32768,
                "maximum byte length of one lifted or mutated source string");
REDLINE_TUNABLE(kMaxTokens, "mutators.SyntaxInvalid.max_tokens", 256, 16, 4096,
                "maximum tokens scanned from one source string");
REDLINE_TUNABLE(kMaxParseCalls, "mutators.SyntaxInvalid.max_parse_calls", 8, 1,
                64,
                "maximum guarded parse calls allowed before skipping "
                "insertion");
REDLINE_TUNABLE(kStrictChance, "mutators.SyntaxInvalid.strict_chance", 0.25,
                0.0, 1.0,
                "probability of prepending or toggling a strict mode "
                "directive");
REDLINE_TUNABLE(kUnbalancedWrapChance,
                "mutators.SyntaxInvalid.unbalanced_wrap_chance", 0.15, 0.0, 1.0,
                "probability of omitting the closing delimiter in a wrap edit");
REDLINE_TUNABLE(kNewlineToggleChance,
                "mutators.SyntaxInvalid.newline_toggle_chance", 0.1, 0.0, 1.0,
                "probability of toggling a line terminator instead of "
                "inserting a token");
REDLINE_TUNABLE(kCharEditChance, "mutators.SyntaxInvalid.char_edit_chance",
                0.15, 0.0, 1.0,
                "probability of applying one ASCII character edit after token "
                "edits");
REDLINE_TUNABLE(kParamsArgChance, "mutators.SyntaxInvalid.params_arg_chance",
                0.25, 0.0, 1.0,
                "probability of passing a separate parameter string to a "
                "function constructor");
REDLINE_TUNABLE(kModuleImportWeight,
                "mutators.SyntaxInvalid.module_import_weight", 1.0, 0.0, 16.0,
                "selection weight for guarded dynamic import of a data URL "
                "module");

constexpr std::string_view kKeywords[] = {
#define KEYWORD_TEXT(name, text) text,
    FAST_KEYWORD_LIST(KEYWORD_TEXT)
#undef KEYWORD_TEXT
};

constexpr std::string_view kPunctuators[] = {
#define PUNCTUATOR_TEXT(name, text) text,
    FAST_PUNCTUATOR_LIST(PUNCTUATOR_TEXT)
#undef PUNCTUATOR_TEXT
};

constexpr std::array<std::string_view, 17> kContextualKeywords = {
    "async",  "await", "let",       "yield", "of",         "static",
    "get",    "set",   "from",      "as",    "using",      "accessor",
    "target", "meta",  "arguments", "eval",  "constructor"};

struct LexToken {
  std::string text;
  // Synthetic tokens use representative `Tok` values for class checks.
  Tok type = Tok::kIllegal;
  bool newline_before = false;
};

struct ParseTarget {
  StringLiteral* literal = nullptr;
  bool is_data_url = false;
};

enum class ParseSink {
  kDirectEval,
  kIndirectEval,
  kFunction,
  kAsyncFunction,
  kGeneratorFunction,
  kAsyncGeneratorFunction,
  kModuleImport,
};

bool IsPunctuatorTok(Tok tok) {
  switch (tok) {
#define CASE_PUNCTUATOR(name, text) \
  case Tok::name:                   \
    return true;
    FAST_PUNCTUATOR_LIST(CASE_PUNCTUATOR)
#undef CASE_PUNCTUATOR
    default:
      return false;
  }
}

bool IsContextualKeyword(std::string_view text) {
  return std::find(kContextualKeywords.begin(), kContextualKeywords.end(),
                   text) != kContextualKeywords.end();
}

bool IsUtf8Boundary(std::string_view text, size_t pos) {
  return pos >= text.size() ||
         (static_cast<unsigned char>(text[pos]) & 0xC0) != 0x80;
}

bool IsIdNamed(const Expression* expr, std::string_view name) {
  if (expr == nullptr) {
    return false;
  }
  const auto* id = expr->As<Identifier>();
  return id != nullptr && id->name == name;
}

bool IsMemberNamed(const Expression* expr, std::string_view name) {
  if (expr == nullptr) {
    return false;
  }
  const auto* member = expr->As<MemberExpression>();
  return member != nullptr && !member->computed && !member->optional &&
         IsIdNamed(member->property, name);
}

bool IsEvalCallee(const Expression* callee) {
  if (IsIdNamed(callee, "eval")) {
    return true;
  }
  const auto* seq =
      callee != nullptr ? callee->As<SequenceExpression>() : nullptr;
  return seq != nullptr && !seq->expressions.empty() &&
         IsIdNamed(seq->expressions.back(), "eval");
}

bool IsFunctionCtorCallee(const Expression* callee) {
  if (IsIdNamed(callee, "Function")) {
    return true;
  }
  if (!IsMemberNamed(callee, "constructor")) {
    return false;
  }
  const auto* member = callee->Cast<MemberExpression>();
  return member->object != nullptr && member->object->Is<FunctionExpression>();
}

bool IsExecutionBoundary(const Node* node) {
  return node->Is<FunctionExpression>() || node->Is<FunctionDeclaration>() ||
         node->Is<ArrowFunctionExpression>() || node->Is<MethodDefinition>() ||
         node->Is<PropertyDefinition>() || node->Is<StaticBlock>();
}

// Returns true when an enclosing `try` block with a `catch` clause catches
// synchronous throws from `node` before an execution boundary.
bool IsGuardedByTryCatch(Builder& b, Node* node) {
  Node* cur = node;
  while (Node* parent = b.ParentOf(cur)) {
    if (IsExecutionBoundary(parent)) {
      return false;
    }
    if (const auto* ts = parent->As<TryStatement>()) {
      if (ts->block == cur && ts->handler != nullptr) {
        return true;
      }
    }
    cur = parent;
  }
  return false;
}

bool IsImportRejectCall(const CallExpression* call) {
  if (call == nullptr || call->optional || call->callee == nullptr) {
    return false;
  }
  const auto* member = call->callee->As<MemberExpression>();
  if (member == nullptr || member->object == nullptr ||
      !member->object->Is<ImportExpression>()) {
    return false;
  }
  if (IsMemberNamed(member, "catch")) {
    return !call->arguments.empty() && call->arguments[0] != nullptr &&
           !call->arguments[0]->Is<SpreadElement>() &&
           call->arguments[0]->IsFunction();
  }
  if (IsMemberNamed(member, "then")) {
    return call->arguments.size() >= 2 && call->arguments[0] != nullptr &&
           call->arguments[1] != nullptr &&
           !call->arguments[0]->Is<SpreadElement>() &&
           !call->arguments[1]->Is<SpreadElement>() &&
           call->arguments[1]->IsFunction();
  }
  return false;
}

// Temporarily clears the focus subtree on `builder` to query the full tree.
struct FocusClearGuard {
  explicit FocusClearGuard(Builder& builder)
      : builder(builder), saved(builder.focus_subtree()) {
    builder.SetFocusSubtree(nullptr);
  }
  ~FocusClearGuard() { builder.SetFocusSubtree(saved); }
  Builder& builder;
  const Node* saved;
};

bool IsGuardedImport(Builder& b, ImportExpression* imp) {
  Node* p1 = b.ParentOf(imp);
  const auto* member = p1 != nullptr ? p1->As<MemberExpression>() : nullptr;
  if (member == nullptr || member->object != imp) {
    return false;
  }
  Node* p2 = b.ParentOf(p1);
  auto* call = p2 != nullptr ? p2->As<CallExpression>() : nullptr;
  return call != nullptr && call->callee == member &&
         IsImportRejectCall(call) && IsGuardedByTryCatch(b, call);
}

void RecordUniqueCall(Node* call_node, std::vector<Node*>* seen) {
  if (std::find(seen->begin(), seen->end(), call_node) == seen->end()) {
    seen->push_back(call_node);
  }
}

void CollectGuardedParseTargets(Builder& b, std::vector<ParseTarget>* targets,
                                size_t* parse_call_count) {
  // Pass nullptr for `targets` to count parse calls without collecting them.
  std::vector<Node*> seen_calls;
  std::vector<Node*> literals =
      b.Collect([](Node* n) { return n->Is<StringLiteral>(); });
  for (Node* node : literals) {
    auto* lit = node->Cast<StringLiteral>();
    Node* parent = b.ParentOf(lit);
    if (parent == nullptr) {
      continue;
    }
    if (auto* call = parent->As<CallExpression>()) {
      if (IsEvalCallee(call->callee)) {
        if (!call->arguments.empty() && call->arguments[0] == lit &&
            IsGuardedByTryCatch(b, call)) {
          if (targets != nullptr) {
            targets->push_back({lit, false});
          }
          RecordUniqueCall(call, &seen_calls);
        }
      } else if (IsFunctionCtorCallee(call->callee)) {
        const bool is_arg =
            std::find(call->arguments.begin(), call->arguments.end(), lit) !=
            call->arguments.end();
        if (is_arg && IsGuardedByTryCatch(b, call)) {
          if (targets != nullptr) {
            targets->push_back({lit, false});
          }
          RecordUniqueCall(call, &seen_calls);
        }
      }
    } else if (auto* ne = parent->As<NewExpression>()) {
      if (IsFunctionCtorCallee(ne->callee)) {
        const bool is_arg =
            std::find(ne->arguments.begin(), ne->arguments.end(), lit) !=
            ne->arguments.end();
        if (is_arg && IsGuardedByTryCatch(b, ne)) {
          if (targets != nullptr) {
            targets->push_back({lit, false});
          }
          RecordUniqueCall(ne, &seen_calls);
        }
      }
    } else if (auto* imp = parent->As<ImportExpression>()) {
      if (imp->source == lit && lit->value.starts_with(kDataUrlPrefix) &&
          IsGuardedImport(b, imp)) {
        if (targets != nullptr) {
          targets->push_back({lit, true});
        }
        RecordUniqueCall(imp, &seen_calls);
      }
    }
  }
  if (parse_call_count != nullptr) {
    *parse_call_count = seen_calls.size();
  }
}

bool IsParseCallStatement(const Statement* stmt) {
  const auto* es = stmt != nullptr ? stmt->As<ExpressionStatement>() : nullptr;
  if (es == nullptr || es->expression == nullptr) {
    return false;
  }
  if (const auto* call = es->expression->As<CallExpression>()) {
    return IsEvalCallee(call->callee) || IsFunctionCtorCallee(call->callee) ||
           IsImportRejectCall(call);
  }
  if (const auto* ne = es->expression->As<NewExpression>()) {
    return IsFunctionCtorCallee(ne->callee);
  }
  return false;
}

bool IsParseWrapperTry(const Statement* stmt) {
  const auto* ts = stmt != nullptr ? stmt->As<TryStatement>() : nullptr;
  return ts != nullptr && ts->block != nullptr && ts->handler != nullptr &&
         ts->finalizer == nullptr && ts->block->body.size() == 1 &&
         IsParseCallStatement(ts->block->body[0]);
}

bool IsInsideParseWrapper(Builder& b, Node* node) {
  for (Node* cur = b.ParentOf(node); cur != nullptr; cur = b.ParentOf(cur)) {
    if (const auto* ts = cur->As<TryStatement>()) {
      if (IsParseWrapperTry(ts)) {
        return true;
      }
    }
  }
  return false;
}

std::vector<std::string> CollectLiftCandidates(Builder& b, size_t max_bytes) {
  std::vector<std::string> out;
  fast::PrintOptions opts;
  opts.pretty = false;
  for (const Builder::Slot& slot : b.StatementSlots()) {
    Statement* stmt = slot.statement();
    if (stmt == nullptr || stmt->Is<EmptyStatement>() ||
        IsParseCallStatement(stmt) || IsParseWrapperTry(stmt) ||
        IsInsideParseWrapper(b, stmt)) {
      continue;
    }
    std::string text = fast::Print(stmt, opts);
    if (!text.empty() && text.size() <= max_bytes) {
      out.push_back(std::move(text));
    }
  }
  return out;
}

std::vector<LexToken> Tokenize(std::string_view source, size_t max_tokens) {
  std::vector<LexToken> out;
  fast::Lexer lexer(source);
  while (out.size() < max_tokens) {
    const size_t before = lexer.position();
    const fast::Token& tok = lexer.Next();
    if (tok.type == Tok::kEOF || lexer.position() <= before ||
        tok.end <= tok.start) {
      break;
    }
    out.push_back(
        {std::string(lexer.TokenText(tok)), tok.type, tok.newline_before});
  }
  return out;
}

std::string JoinTokens(const std::vector<LexToken>& tokens, size_t max_bytes) {
  std::string out;
  for (const LexToken& tok : tokens) {
    if (tok.text.empty()) {
      continue;
    }
    const size_t sep = out.empty() ? 0 : 1;
    if (out.size() + sep + tok.text.size() > max_bytes) {
      break;
    }
    if (sep == 1) {
      out.push_back(tok.newline_before ? '\n' : ' ');
    }
    out.append(tok.text);
  }
  return out;
}

LexToken PickKeywordToken(Random& r) {
  if (r.Coin()) {
    return {std::string(kKeywords[r.Index(std::size(kKeywords))]), Tok::kFor,
            false};
  }
  return {std::string(kContextualKeywords[r.Index(kContextualKeywords.size())]),
          Tok::kName, false};
}

LexToken PickPunctuatorToken(Random& r) {
  return {std::string(kPunctuators[r.Index(std::size(kPunctuators))]),
          Tok::kComma, false};
}

std::vector<std::string_view> CollectNames(
    const std::vector<LexToken>& tokens) {
  std::vector<std::string_view> names;
  for (const LexToken& tok : tokens) {
    if (tok.type == Tok::kName && !tok.text.empty()) {
      names.push_back(tok.text);
    }
  }
  return names;
}

LexToken PickRandomToken(Random& r, const std::vector<LexToken>& tokens) {
  const size_t kind = r.Index(4);
  if (kind == 0) {
    return {std::string(kKeywords[r.Index(std::size(kKeywords))]), Tok::kFor,
            false};
  }
  if (kind == 1) {
    return {
        std::string(kContextualKeywords[r.Index(kContextualKeywords.size())]),
        Tok::kName, false};
  }
  if (kind == 2) {
    return PickPunctuatorToken(r);
  }
  const std::vector<std::string_view> names = CollectNames(tokens);
  if (!names.empty()) {
    return {std::string(r.Pick(names)), Tok::kName, false};
  }
  if (!tokens.empty()) {
    LexToken copy = r.Pick(tokens);
    copy.newline_before = false;
    return copy;
  }
  return PickKeywordToken(r);
}

size_t PickSpanLength(Random& r, size_t remaining, size_t max_span) {
  const size_t cap = std::min(remaining, max_span);
  if (cap <= 1) {
    return cap;
  }
  return 1 + static_cast<size_t>(r.SmallCount(static_cast<int>(cap - 1)));
}

bool IsAsciiLetter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

void EscapeFirstAsciiLetter(std::string* text) {
  if (text->empty() || !IsAsciiLetter((*text)[0])) {
    return;
  }
  std::string escaped =
      StringPrintf("\\u%04x", static_cast<unsigned char>((*text)[0]));
  escaped.append(text->substr(1));
  *text = std::move(escaped);
}

void ApplyTokenEdit(Random& r, std::vector<LexToken>* tokens,
                    const std::vector<std::string>& donors, size_t max_tokens,
                    size_t max_span) {
  if (tokens->empty()) {
    tokens->push_back(PickRandomToken(r, *tokens));
    return;
  }
  switch (r.Index(9)) {
    case 0: {
      // Remove a contiguous token span.
      const size_t start = r.Index(tokens->size());
      const size_t len = PickSpanLength(r, tokens->size() - start, max_span);
      tokens->erase(tokens->begin() + static_cast<std::ptrdiff_t>(start),
                    tokens->begin() + static_cast<std::ptrdiff_t>(start + len));
      return;
    }
    case 1: {
      // Duplicate a contiguous span with an optional separator token.
      if (tokens->size() >= max_tokens) {
        return;
      }
      const size_t start = r.Index(tokens->size());
      const size_t len = PickSpanLength(r, tokens->size() - start, max_span);
      std::vector<LexToken> copy;
      constexpr std::array<std::string_view, 5> kSeps = {"", ",", "=", ":",
                                                         ";"};
      const std::string_view sep = kSeps[r.Index(kSeps.size())];
      const size_t min_added = sep.empty() ? 1 : 2;
      if (tokens->size() + min_added > max_tokens) {
        return;
      }
      if (!sep.empty()) {
        copy.push_back({std::string(sep), Tok::kComma, false});
      }
      for (size_t i = 0; i < len && tokens->size() + copy.size() < max_tokens;
           ++i) {
        LexToken tok = (*tokens)[start + i];
        tok.newline_before = false;
        copy.push_back(std::move(tok));
      }
      tokens->insert(tokens->begin() + static_cast<std::ptrdiff_t>(start + len),
                     copy.begin(), copy.end());
      return;
    }
    case 2: {
      // Wrap a contiguous span in delimiters or add a spread prefix.
      if (tokens->size() + 1 > max_tokens) {
        return;
      }
      const size_t start = r.Index(tokens->size());
      const size_t len = PickSpanLength(r, tokens->size() - start, max_span);
      constexpr std::array<std::pair<std::string_view, std::string_view>, 4>
          kWraps = {{{"(", ")"}, {"[", "]"}, {"{", "}"}, {"...", ""}}};
      const auto [open, close] = kWraps[r.Index(kWraps.size())];
      if (!close.empty() && tokens->size() + 2 <= max_tokens &&
          !r.Chance(kUnbalancedWrapChance())) {
        tokens->insert(
            tokens->begin() + static_cast<std::ptrdiff_t>(start + len),
            LexToken{std::string(close), Tok::kRightParen, false});
      }
      tokens->insert(tokens->begin() + static_cast<std::ptrdiff_t>(start),
                     LexToken{std::string(open), Tok::kLeftParen, false});
      return;
    }
    case 3: {
      // Insert a token or toggle a line terminator before a token.
      const size_t pos = r.Index(tokens->size() + 1);
      if (pos > 0 && pos < tokens->size() && r.Chance(kNewlineToggleChance())) {
        (*tokens)[pos].newline_before = !(*tokens)[pos].newline_before;
        return;
      }
      if (tokens->size() >= max_tokens) {
        return;
      }
      tokens->insert(tokens->begin() + static_cast<std::ptrdiff_t>(pos),
                     PickRandomToken(r, *tokens));
      return;
    }
    case 4: {
      // Replace 1 token with a token from a similar lexical class.
      const size_t pos = r.Index(tokens->size());
      LexToken& target = (*tokens)[pos];
      const bool nl = target.newline_before;
      if (fast::IsKeyword(target.type) || IsContextualKeyword(target.text)) {
        target = PickKeywordToken(r);
      } else if (IsPunctuatorTok(target.type)) {
        target = PickPunctuatorToken(r);
      } else if (target.type == Tok::kName) {
        const size_t mode = r.Index(4);
        const std::vector<std::string_view> names = CollectNames(*tokens);
        if (mode < 2 && !names.empty()) {
          target = {std::string(r.Pick(names)), Tok::kName, false};
        } else if (mode == 2 && !target.text.starts_with('#')) {
          target = {"#" + target.text, Tok::kPrivateName, false};
        } else {
          target = PickKeywordToken(r);
        }
      } else {
        target = PickRandomToken(r, *tokens);
      }
      target.newline_before = nl;
      return;
    }
    case 5: {
      // Swap 2 adjacent or arbitrary tokens.
      if (tokens->size() < 2) {
        return;
      }
      const size_t i = r.Index(tokens->size());
      size_t j = r.Coin() ? (i + 1 < tokens->size() ? i + 1 : i - 1)
                          : r.Index(tokens->size());
      if (i == j) {
        j = (i + 1) % tokens->size();
      }
      std::swap((*tokens)[i], (*tokens)[j]);
      return;
    }
    case 6: {
      // Truncate the stream at a token boundary.
      if (tokens->size() < 2) {
        return;
      }
      tokens->resize(1 + r.Index(tokens->size() - 1));
      return;
    }
    case 7: {
      // Splice a short token span from another statement in the program.
      if (donors.empty() || tokens->size() >= max_tokens) {
        return;
      }
      const std::vector<LexToken> donor_tokens =
          Tokenize(r.Pick(donors), max_tokens);
      if (donor_tokens.empty()) {
        return;
      }
      const size_t start = r.Index(donor_tokens.size());
      const size_t len =
          std::min(PickSpanLength(r, donor_tokens.size() - start, max_span),
                   max_tokens - tokens->size());
      const size_t pos = r.Index(tokens->size() + 1);
      tokens->insert(
          tokens->begin() + static_cast<std::ptrdiff_t>(pos),
          donor_tokens.begin() + static_cast<std::ptrdiff_t>(start),
          donor_tokens.begin() + static_cast<std::ptrdiff_t>(start + len));
      return;
    }
    default: {
      // Replace the first ASCII letter of a word token with a Unicode escape.
      std::vector<size_t> word_indices;
      for (size_t i = 0; i < tokens->size(); ++i) {
        const Tok type = (*tokens)[i].type;
        if ((type == Tok::kName || fast::IsKeyword(type)) &&
            !(*tokens)[i].text.empty() && IsAsciiLetter((*tokens)[i].text[0])) {
          word_indices.push_back(i);
        }
      }
      if (!word_indices.empty()) {
        EscapeFirstAsciiLetter(&(*tokens)[r.Pick(word_indices)].text);
      }
      return;
    }
  }
}

void ApplyAsciiCharEdit(Random& r, std::string* text, size_t max_bytes) {
  const size_t pos = r.Index(text->size() + 1);
  if (!IsUtf8Boundary(*text, pos)) {
    return;
  }
  const bool can_modify =
      pos < text->size() && static_cast<unsigned char>((*text)[pos]) < 0x80;
  const bool can_insert = text->size() < max_bytes;
  if (can_modify) {
    const size_t action = r.Index(can_insert ? 3 : 2);
    if (action == 0) {
      text->erase(pos, 1);
      return;
    }
    if (action == 1) {
      (*text)[pos] = kEditChars[r.Index(kEditChars.size())];
      return;
    }
  }
  if (can_insert) {
    text->insert(pos, 1, kEditChars[r.Index(kEditChars.size())]);
  }
}

std::string MutateSource(Random& r, std::string_view input,
                         const std::vector<std::string>& donors,
                         bool allow_strict_toggle, size_t max_bytes,
                         size_t max_tokens, int max_edits, size_t max_span,
                         int* applied_edits) {
  bool has_strict = input.starts_with(kStrictPrefix);
  std::string_view body =
      has_strict ? input.substr(kStrictPrefix.size()) : input;
  if (allow_strict_toggle && r.Chance(kStrictChance())) {
    has_strict = !has_strict;
  }
  if (has_strict && max_bytes <= kStrictPrefix.size()) {
    has_strict = false;
  }
  const size_t body_budget =
      has_strict ? max_bytes - kStrictPrefix.size() : max_bytes;

  std::vector<LexToken> tokens = Tokenize(body, max_tokens);
  const int edits = 1 + r.SmallCount(max_edits - 1);
  for (int i = 0; i < edits; ++i) {
    ApplyTokenEdit(r, &tokens, donors, max_tokens, max_span);
  }
  std::string result = JoinTokens(tokens, body_budget);
  if (r.Chance(kCharEditChance())) {
    ApplyAsciiCharEdit(r, &result, body_budget);
  }
  if (has_strict) {
    result.insert(0, kStrictPrefix);
  }
  if (result == input && tokens.size() < max_tokens) {
    // Append 1 token when an edit leaves the source unchanged.
    tokens.push_back(PickRandomToken(r, tokens));
    result = JoinTokens(tokens, body_budget);
    if (has_strict) {
      result.insert(0, kStrictPrefix);
    }
  }
  *applied_edits = edits;
  return result;
}

ParseSink PickParseSink(Random& r) {
  const std::vector<double> weights = {
      1.0, 1.0, 1.0, 1.0, 1.0, 1.0, kModuleImportWeight()};
  return static_cast<ParseSink>(r.Weighted(weights));
}

const char* SinkName(ParseSink sink) {
  switch (sink) {
    case ParseSink::kDirectEval:
      return "eval";
    case ParseSink::kIndirectEval:
      return "indirect-eval";
    case ParseSink::kFunction:
      return "Function";
    case ParseSink::kAsyncFunction:
      return "AsyncFunction";
    case ParseSink::kGeneratorFunction:
      return "GeneratorFunction";
    case ParseSink::kAsyncGeneratorFunction:
      return "AsyncGeneratorFunction";
    case ParseSink::kModuleImport:
      return "import";
  }
  return "eval";
}

Expression* MakeFunctionCtor(Tree* t, bool is_async, bool is_generator) {
  return mk::Member(t, mk::Function(t, "", {}, {}, is_async, is_generator),
                    "constructor");
}

std::vector<Expression*> MakeCtorArgs(Tree* t, const std::string& source,
                                      const std::string* params) {
  std::vector<Expression*> args;
  if (params != nullptr) {
    args.push_back(mk::Str(t, *params));
  }
  args.push_back(mk::Str(t, source));
  return args;
}

Statement* BuildGuardedParseCall(Tree* t, ParseSink sink,
                                 const std::string& source,
                                 const std::string* params) {
  Expression* expr = nullptr;
  switch (sink) {
    case ParseSink::kDirectEval:
      expr = mk::Call(t, mk::Id(t, "eval"), {mk::Str(t, source)});
      break;
    case ParseSink::kIndirectEval:
      expr = mk::Call(t, mk::Seq(t, {mk::Num(t, 0), mk::Id(t, "eval")}),
                      {mk::Str(t, source)});
      break;
    case ParseSink::kFunction:
      expr = mk::New(t, mk::Id(t, "Function"), MakeCtorArgs(t, source, params));
      break;
    case ParseSink::kAsyncFunction:
      expr = mk::Call(t, MakeFunctionCtor(t, true, false),
                      MakeCtorArgs(t, source, params));
      break;
    case ParseSink::kGeneratorFunction:
      expr = mk::Call(t, MakeFunctionCtor(t, false, true),
                      MakeCtorArgs(t, source, params));
      break;
    case ParseSink::kAsyncGeneratorFunction:
      expr = mk::Call(t, MakeFunctionCtor(t, true, true),
                      MakeCtorArgs(t, source, params));
      break;
    case ParseSink::kModuleImport: {
      std::string url(kDataUrlPrefix);
      url.append(source);
      Expression* imp = mk::DynImport(t, mk::Str(t, url));
      expr = mk::CallMethod(t, imp, "catch", {mk::Arrow(t, {}, {})});
      break;
    }
  }
  return mk::Try(t, {mk::ExprStmt(t, expr)}, "", {});
}

bool IsFunctionSink(ParseSink sink) {
  return sink == ParseSink::kFunction || sink == ParseSink::kAsyncFunction ||
         sink == ParseSink::kGeneratorFunction ||
         sink == ParseSink::kAsyncGeneratorFunction;
}

}  // namespace

SyntaxInvalidMutator::SyntaxInvalidMutator()
    : Mutator("SyntaxInvalid",
              "inserts or mutates JavaScript source text inside a guarded "
              "dynamic parse call",
              0, false) {}

bool SyntaxInvalidMutator::Mutate(Builder& b, MutationContext& ctx) {
  Random& r = b.rng();
  const size_t max_bytes = static_cast<size_t>(kMaxSourceBytes.AsInt());
  const size_t max_tokens = static_cast<size_t>(kMaxTokens.AsInt());
  const int max_edits = kMaxEdits.AsInt();
  const size_t max_span = static_cast<size_t>(kMaxSpanTokens.AsInt());
  const size_t max_calls = static_cast<size_t>(kMaxParseCalls.AsInt());

  std::vector<ParseTarget> targets;
  CollectGuardedParseTargets(b, &targets, nullptr);
  size_t parse_call_count = 0;
  {
    FocusClearGuard clear_focus(b);
    CollectGuardedParseTargets(b, nullptr, &parse_call_count);
  }

  const std::vector<std::string> candidates =
      CollectLiftCandidates(b, max_bytes);

  const bool can_edit = !targets.empty();
  const bool can_insert = !candidates.empty() && parse_call_count < max_calls;
  if (!can_edit && !can_insert) {
    return false;
  }

  const bool do_edit =
      can_edit && (!can_insert || r.Chance(kEditExistingChance()));
  if (do_edit) {
    const ParseTarget target = r.Pick(targets);
    std::string_view payload = target.literal->value;
    if (target.is_data_url) {
      payload.remove_prefix(kDataUrlPrefix.size());
    }
    int edits = 0;
    std::string mutated = MutateSource(
        r, payload, candidates, /*allow_strict_toggle=*/!target.is_data_url,
        max_bytes, max_tokens, max_edits, max_span, &edits);
    if (mutated == payload) {
      return false;
    }
    if (target.is_data_url) {
      target.literal->value = std::string(kDataUrlPrefix) + mutated;
    } else {
      target.literal->value = std::move(mutated);
    }
    target.literal->raw = {};
    ctx.detail =
        StringPrintf("edited guarded parse string (%d edit(s))", edits);
    return true;
  }

  const Builder::Slot slot = b.RandomInsertionSlot();
  if (!slot.valid()) {
    return false;
  }
  const std::string& seed = r.Pick(candidates);
  const ParseSink sink = PickParseSink(r);
  int edits = 0;
  std::string body =
      MutateSource(r, seed, candidates,
                   /*allow_strict_toggle=*/sink != ParseSink::kModuleImport,
                   max_bytes, max_tokens, max_edits, max_span, &edits);

  std::string params;
  const std::string* params_ptr = nullptr;
  if (IsFunctionSink(sink) && r.Chance(kParamsArgChance())) {
    const std::vector<LexToken> seed_tokens = Tokenize(seed, max_tokens);
    const std::vector<std::string_view> names = CollectNames(seed_tokens);
    if (!names.empty()) {
      const size_t count = PickSpanLength(r, names.size(), max_span);
      std::string raw_params;
      for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
          raw_params += ", ";
        }
        raw_params.append(r.Pick(names));
      }
      int param_edits = 0;
      params = MutateSource(r, raw_params, candidates,
                            /*allow_strict_toggle=*/false, max_bytes,
                            max_tokens, max_edits, max_span, &param_edits);
      params_ptr = &params;
    }
  }

  Statement* guarded = BuildGuardedParseCall(b.tree(), sink, body, params_ptr);
  b.Insert(slot, guarded);
  ctx.detail = StringPrintf("lifted statement into guarded %s (%d edit(s))",
                            SinkName(sink), edits);
  return true;
}

}  // namespace redline
