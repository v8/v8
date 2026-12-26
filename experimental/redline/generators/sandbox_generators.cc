// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/sandbox_generators.h"

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"

namespace redline {
namespace {

using namespace fast;  // NOLINT(build/namespaces)

// Size of the 4 GiB sandbox view from Fuzzilli `V8SandboxProfile`.
constexpr double kSandboxViewBytes = 4294967296.0;
// Sentinel that `Sandbox.getInstanceTypeIdOfObjectAt` returns for unknown
// types.
constexpr double kUnknownInstanceTypeId = 65535.0;

REDLINE_TUNABLE(kMaxCorruptions, "generators.SandboxCorrupt.max_corruptions", 3,
                1, 8, "most `Sandbox` mutations in one generated block");
REDLINE_TUNABLE(kMaxDepth, "generators.SandboxCorrupt.max_depth", 9, 0, 16,
                "most traversal steps before one `Sandbox` mutation");
REDLINE_TUNABLE(kNeighborChance, "generators.SandboxCorrupt.neighbor_chance",
                0.25, 0.0, 1.0,
                "probability of a neighbor step instead of a pointer step");
REDLINE_TUNABLE(kMaxNeighborSteps,
                "generators.SandboxCorrupt.max_neighbor_steps", 8, 1, 100,
                "most objects skipped in one neighbor step");
REDLINE_TUNABLE(kCopyReadOnlyChance,
                "generators.SandboxCorrupt.copy_readonly_chance", 1.0, 0.0, 1.0,
                "probability to copy a read-only target before continuing");
REDLINE_TUNABLE(kMaxCopyBytes, "generators.SandboxCorrupt.max_copy_bytes", 4096,
                16, 65536, "largest read-only object size to copy in bytes");
REDLINE_TUNABLE(kBitflipWeight, "generators.SandboxCorrupt.bitflip_weight", 1.0,
                0.0, 20.0, "weight of bitflip field mutations");
REDLINE_TUNABLE(kIncrementWeight, "generators.SandboxCorrupt.increment_weight",
                1.0, 0.0, 20.0, "weight of increment field mutations");
REDLINE_TUNABLE(kReplaceWeight, "generators.SandboxCorrupt.replace_weight", 1.0,
                0.0, 20.0, "weight of replace field mutations");
REDLINE_TUNABLE(kFunctionCodeWeight,
                "generators.SandboxCorrupt.function_code_weight", 0.375, 0.0,
                20.0, "weight of `Sandbox.setFunctionCodeToBuiltin` calls");

enum class StepKind : uint8_t { kNeighbor = 0, kPointer = 1 };

struct TraversalStep {
  StepKind kind = StepKind::kPointer;
  uint32_t value = 0;
};

enum class MutationKind : uint8_t {
  kBitflip = 0,
  kIncrement = 1,
  kReplace = 2,
  kFunctionCode = 3,
};

struct MutationSpec {
  std::vector<TraversalStep> path;
  MutationKind kind = MutationKind::kBitflip;
  int bits = 32;
  int sub_offset = 0;
  uint32_t offset_seed = 0;
  uint32_t operand = 0;
};

uint32_t RandomUint32(Random& r) {
  return static_cast<uint32_t>(r.Uniform(uint64_t{1} << 32));
}

// Draws an unsigned value with uniform bit length from 0 to `bits`.
uint32_t RandomMagnitudeValue(Random& r, int bits) {
  const int magnitude = static_cast<int>(r.Range(0, bits));
  const uint64_t upper = uint64_t{1} << magnitude;
  const uint64_t lower = upper >> 1;
  return static_cast<uint32_t>(
      r.Range(static_cast<int64_t>(lower), static_cast<int64_t>(upper - 1)));
}

Expression* SandboxCall(Tree* t, std::string_view method,
                        std::vector<Expression*> args) {
  return mk::CallMethod(t, mk::Id(t, "Sandbox"), method, std::move(args));
}

Expression* ToUint32Expr(Tree* t, Expression* expr) {
  return mk::Binary(t, BinaryOp::kShiftRightLogical, expr, mk::Num(t, 0));
}

Expression* DivBy4(Tree* t, Expression* expr) {
  return mk::Binary(t, BinaryOp::kDiv, expr, mk::Num(t, 4));
}

// Emits `((seed % size) & ~3) >>> 0`.
Expression* AlignedOffsetExpr(Tree* t, Expression* seed,
                              std::string_view size_name) {
  Expression* rem = mk::Binary(t, BinaryOp::kMod, seed, mk::Id(t, size_name));
  Expression* mask = mk::Unary(t, UnaryOp::kBitNot, mk::Num(t, 3));
  return ToUint32Expr(t, mk::Binary(t, BinaryOp::kBitAnd, rem, mask));
}

// Emits a fresh target expression when no visible candidate exists.
Expression* MakeFreshTarget(Tree* t, Random& r) {
  switch (r.Index(4)) {
    case 0:
      return mk::Object(t, {mk::Prop(t, "a", mk::Num(t, 1))});
    case 1:
      return mk::Array(t, {mk::Num(t, 1), mk::Num(t, 2), mk::Num(t, 3)});
    case 2:
      return mk::ArrowExpr(t, {}, mk::Num(t, 1));
    default:
      return mk::New(t, mk::Id(t, "Uint32Array"), {mk::Num(t, 4)});
  }
}

// Builds the `walk(path)` arrow that follows neighbor and pointer steps.
Statement* BuildWalkHelper(Builder& b, Tree* t, std::string_view walk_name,
                           std::string_view target_name,
                           std::string_view dv_name, std::string_view u32_name,
                           bool allow_copy_ro, int max_copy_bytes) {
  const std::string_view path_name = b.FreshName("sp");
  const std::string_view addr_name = b.FreshName("sa");
  const std::string_view step_idx_name = b.FreshName("sk");
  const std::string_view step_name = b.FreshName("st");
  const std::string_view idx_name = b.FreshName("si");
  const std::string_view sz_name = b.FreshName("ss");
  const std::string_view off_name = b.FreshName("so");
  const std::string_view word_name = b.FreshName("sw");
  const std::string_view nxt_name = b.FreshName("sn");

  auto step_el = [&](int i) {
    return mk::Index(t, mk::Id(t, step_name), mk::Num(t, i));
  };

  // Neighbor step: advance across adjacent heap objects.
  std::vector<Statement*> nb_loop_body = {
      mk::Const(t, sz_name,
                SandboxCall(t, "getSizeOfObjectAt", {mk::Id(t, addr_name)})),
      mk::If(
          t,
          mk::Unary(t, UnaryOp::kNot,
                    mk::Logical(t, LogicalOp::kAnd,
                                mk::Binary(t, BinaryOp::kGreaterThanEq,
                                           mk::Id(t, sz_name), mk::Num(t, 4)),
                                mk::Binary(t, BinaryOp::kLessThan,
                                           mk::Binary(t, BinaryOp::kAdd,
                                                      mk::Id(t, addr_name),
                                                      mk::Id(t, sz_name)),
                                           mk::Num(t, kSandboxViewBytes)))),
          mk::Break(t)),
      mk::Const(
          t, nxt_name,
          ToUint32Expr(t, mk::Binary(t, BinaryOp::kAdd, mk::Id(t, addr_name),
                                     mk::Id(t, sz_name)))),
      mk::If(
          t,
          mk::Logical(t, LogicalOp::kOr,
                      mk::Unary(t, UnaryOp::kNot,
                                SandboxCall(t, "isValidObjectAt",
                                            {mk::Id(t, nxt_name)})),
                      mk::Binary(t, BinaryOp::kStrictEq,
                                 SandboxCall(t, "getInstanceTypeIdOfObjectAt",
                                             {mk::Id(t, nxt_name)}),
                                 mk::Num(t, kUnknownInstanceTypeId))),
          mk::Break(t)),
      mk::ExprStmt(t, mk::Assign(t, mk::Id(t, addr_name), mk::Id(t, nxt_name))),
  };
  Statement* neighbor_branch =
      mk::CountedLoop(t, idx_name, step_el(1), mk::Block(t, nb_loop_body));

  // Pointer step: read a tagged pointer and follow it when valid.
  Statement* ro_stmt = mk::Break(t);
  if (allow_copy_ro) {
    const std::string_view nsz_name = b.FreshName("sr");
    const std::string_view ph_name = b.FreshName("sh");
    const std::string_view dst_name = b.FreshName("sd");
    Expression* copy_ok = mk::Logical(
        t, LogicalOp::kAnd,
        mk::Binary(t, BinaryOp::kGreaterThanEq, mk::Id(t, nsz_name),
                   mk::Num(t, 4)),
        mk::Logical(t, LogicalOp::kAnd,
                    mk::Binary(t, BinaryOp::kLessThanEq, mk::Id(t, nsz_name),
                               mk::Num(t, max_copy_bytes)),
                    mk::Binary(t, BinaryOp::kStrictEq,
                               mk::Binary(t, BinaryOp::kBitAnd,
                                          mk::Id(t, nsz_name), mk::Num(t, 3)),
                               mk::Num(t, 0))));
    Expression* placeholder = mk::CallMethod(
        t,
        mk::CallMethod(t,
                       mk::Call(t, mk::Id(t, "Array"), {mk::Id(t, nsz_name)}),
                       "fill", {mk::Str(t, "a")}),
        "join", {mk::Str(t, "")});
    Expression* dst_ok = mk::Logical(
        t, LogicalOp::kAnd,
        SandboxCall(t, "isWritableObjectAt", {mk::Id(t, dst_name)}),
        mk::Logical(
            t, LogicalOp::kAnd,
            mk::Binary(t, BinaryOp::kLessThanEq,
                       mk::Binary(t, BinaryOp::kAdd, mk::Id(t, dst_name),
                                  mk::Id(t, nsz_name)),
                       mk::Num(t, kSandboxViewBytes)),
            mk::Binary(t, BinaryOp::kLessThanEq,
                       mk::Binary(t, BinaryOp::kAdd, mk::Id(t, nxt_name),
                                  mk::Id(t, nsz_name)),
                       mk::Num(t, kSandboxViewBytes))));
    // Use the hoisted `Uint32Array` and divide by 4 to avoid 4 GiB wrap.
    Expression* copy_call = mk::CallMethod(
        t, mk::Id(t, u32_name), "copyWithin",
        {DivBy4(t, mk::Id(t, dst_name)), DivBy4(t, mk::Id(t, nxt_name)),
         DivBy4(t, mk::Binary(t, BinaryOp::kAdd, mk::Id(t, nxt_name),
                              mk::Id(t, nsz_name)))});
    Expression* link_call = mk::CallMethod(
        t, mk::Id(t, dv_name), "setUint32",
        {mk::Binary(t, BinaryOp::kAdd, mk::Id(t, addr_name),
                    mk::Id(t, off_name)),
         ToUint32Expr(t, mk::Binary(t, BinaryOp::kBitOr, mk::Id(t, dst_name),
                                    mk::Num(t, 1))),
         mk::Bool(t, true)});
    std::vector<Statement*> ro_body = {
        mk::Const(t, nsz_name,
                  SandboxCall(t, "getSizeOfObjectAt", {mk::Id(t, nxt_name)})),
        mk::If(t, mk::Unary(t, UnaryOp::kNot, copy_ok), mk::Break(t)),
        mk::Const(t, ph_name, placeholder),
        mk::Const(t, dst_name,
                  SandboxCall(t, "getAddressOf", {mk::Id(t, ph_name)})),
        mk::If(t, mk::Unary(t, UnaryOp::kNot, dst_ok), mk::Break(t)),
        mk::ExprStmt(t, copy_call),
        // Recheck `addr` after allocation before updating the pointer slot.
        mk::If(t,
               mk::Unary(t, UnaryOp::kNot,
                         SandboxCall(t, "isWritableObjectAt",
                                     {mk::Id(t, addr_name)})),
               mk::Break(t)),
        mk::ExprStmt(t, link_call),
        mk::ExprStmt(t,
                     mk::Assign(t, mk::Id(t, addr_name), mk::Id(t, dst_name))),
    };
    ro_stmt = mk::Block(t, std::move(ro_body));
  }

  std::vector<Statement*> ptr_body = {
      mk::Const(t, sz_name,
                SandboxCall(t, "getSizeOfObjectAt", {mk::Id(t, addr_name)})),
      mk::If(t,
             mk::Unary(t, UnaryOp::kNot,
                       mk::Binary(t, BinaryOp::kGreaterThanEq,
                                  mk::Id(t, sz_name), mk::Num(t, 4))),
             mk::Break(t)),
      mk::Const(t, off_name, AlignedOffsetExpr(t, step_el(1), sz_name)),
      mk::If(t,
             mk::Binary(
                 t, BinaryOp::kGreaterThan,
                 mk::Binary(t, BinaryOp::kAdd,
                            mk::Binary(t, BinaryOp::kAdd, mk::Id(t, addr_name),
                                       mk::Id(t, off_name)),
                            mk::Num(t, 4)),
                 mk::Num(t, kSandboxViewBytes)),
             mk::Break(t)),
      mk::Const(
          t, word_name,
          mk::CallMethod(t, mk::Id(t, dv_name), "getUint32",
                         {mk::Binary(t, BinaryOp::kAdd, mk::Id(t, addr_name),
                                     mk::Id(t, off_name)),
                          mk::Bool(t, true)})),
      mk::If(t,
             mk::Binary(t, BinaryOp::kStrictNotEq,
                        mk::Binary(t, BinaryOp::kBitAnd, mk::Id(t, word_name),
                                   mk::Num(t, 1)),
                        mk::Num(t, 1)),
             mk::Break(t)),
      mk::Const(
          t, nxt_name,
          ToUint32Expr(
              t, mk::Binary(t, BinaryOp::kBitAnd, mk::Id(t, word_name),
                            mk::Unary(t, UnaryOp::kBitNot, mk::Num(t, 3))))),
      mk::If(
          t,
          mk::Unary(t, UnaryOp::kNot,
                    SandboxCall(t, "isValidObjectAt", {mk::Id(t, nxt_name)})),
          mk::Break(t)),
      mk::If(t,
             mk::Unary(
                 t, UnaryOp::kNot,
                 SandboxCall(t, "isWritableObjectAt", {mk::Id(t, nxt_name)})),
             ro_stmt,
             mk::ExprStmt(
                 t, mk::Assign(t, mk::Id(t, addr_name), mk::Id(t, nxt_name)))),
  };

  std::vector<Statement*> loop_body = {
      mk::Const(t, step_name,
                mk::Index(t, mk::Id(t, path_name), mk::Id(t, step_idx_name))),
      mk::If(t,
             mk::Unary(
                 t, UnaryOp::kNot,
                 SandboxCall(t, "isWritableObjectAt", {mk::Id(t, addr_name)})),
             mk::Return(t, mk::Num(t, 0))),
      mk::If(t, mk::Binary(t, BinaryOp::kStrictEq, step_el(0), mk::Num(t, 0)),
             neighbor_branch, mk::Block(t, std::move(ptr_body))),
  };
  // Use an indexed loop to avoid allocating an iterator while holding `addr`.
  std::vector<Statement*> fn_body = {
      mk::Let(t, addr_name,
              SandboxCall(t, "getAddressOf", {mk::Id(t, target_name)})),
      mk::CountedLoop(t, step_idx_name,
                      mk::Member(t, mk::Id(t, path_name), "length"),
                      mk::Block(t, std::move(loop_body))),
      mk::If(t, SandboxCall(t, "isWritableObjectAt", {mk::Id(t, addr_name)}),
             mk::Return(t, mk::Id(t, addr_name))),
      mk::Return(t, mk::Num(t, 0)),
  };
  return mk::Const(t, walk_name, mk::Arrow(t, {path_name}, std::move(fn_body)));
}

Expression* DataViewGet(Tree* t, std::string_view dv_name, int bits,
                        std::string_view pos_name) {
  if (bits == 8) {
    return mk::CallMethod(t, mk::Id(t, dv_name), "getUint8",
                          {mk::Id(t, pos_name)});
  }
  const std::string_view method = bits == 16 ? "getUint16" : "getUint32";
  return mk::CallMethod(t, mk::Id(t, dv_name), method,
                        {mk::Id(t, pos_name), mk::Bool(t, true)});
}

Expression* DataViewSet(Tree* t, std::string_view dv_name, int bits,
                        std::string_view pos_name, Expression* value) {
  if (bits == 8) {
    return mk::CallMethod(
        t, mk::Id(t, dv_name), "setUint8",
        {mk::Id(t, pos_name),
         mk::Binary(t, BinaryOp::kBitAnd, value, mk::Num(t, 255))});
  }
  if (bits == 16) {
    return mk::CallMethod(
        t, mk::Id(t, dv_name), "setUint16",
        {mk::Id(t, pos_name),
         mk::Binary(t, BinaryOp::kBitAnd, value, mk::Num(t, 65535)),
         mk::Bool(t, true)});
  }
  return mk::CallMethod(
      t, mk::Id(t, dv_name), "setUint32",
      {mk::Id(t, pos_name), ToUint32Expr(t, value), mk::Bool(t, true)});
}

Expression* BuildPathArray(Tree* t, const std::vector<TraversalStep>& path) {
  std::vector<Expression*> elems;
  elems.reserve(path.size());
  for (const TraversalStep& step : path) {
    elems.push_back(
        mk::Array(t, {mk::Num(t, static_cast<double>(step.kind)),
                      mk::Num(t, static_cast<double>(step.value))}));
  }
  return mk::Array(t, std::move(elems));
}

Statement* BuildMutationStmt(Builder& b, Tree* t, const MutationSpec& spec,
                             std::string_view target_name,
                             std::string_view walk_name,
                             std::string_view dv_name,
                             std::string_view builtins_name,
                             std::string_view fn_type_name) {
  const std::string_view addr_name = b.FreshName("ma");
  // Read `target` address after path allocation so it stays GC-safe.
  Expression* addr_init =
      spec.path.empty()
          ? SandboxCall(t, "getAddressOf", {mk::Id(t, target_name)})
          : static_cast<Expression*>(mk::Call(t, mk::Id(t, walk_name),
                                              {BuildPathArray(t, spec.path)}));

  std::vector<Statement*> inner;
  if (spec.kind == MutationKind::kFunctionCode) {
    const std::string_view fn_name = b.FreshName("mf");
    Expression* is_fn = mk::Binary(
        t, BinaryOp::kStrictEq,
        SandboxCall(t, "getInstanceTypeIdOfObjectAt", {mk::Id(t, addr_name)}),
        mk::Id(t, fn_type_name));
    Expression* idx = mk::Binary(
        t, BinaryOp::kMod, mk::Num(t, static_cast<double>(spec.operand)),
        mk::Member(t, mk::Id(t, builtins_name), "length"));
    std::vector<Statement*> fn_body = {
        mk::Const(t, fn_name,
                  SandboxCall(t, "getObjectAt", {mk::Id(t, addr_name)})),
        mk::If(t,
               mk::Logical(
                   t, LogicalOp::kAnd, mk::Id(t, fn_name),
                   mk::Binary(t, BinaryOp::kGreaterThan,
                              mk::Member(t, mk::Id(t, builtins_name), "length"),
                              mk::Num(t, 0))),
               mk::ExprStmt(t, SandboxCall(t, "setFunctionCodeToBuiltin",
                                           {mk::Id(t, fn_name), idx}))),
    };
    inner.push_back(mk::If(t, is_fn, mk::Block(t, std::move(fn_body))));
  } else {
    const std::string_view sz_name = b.FreshName("ms");
    const std::string_view pos_name = b.FreshName("mp");
    const int byte_size = spec.bits / 8;
    Expression* offset = AlignedOffsetExpr(
        t, mk::Num(t, static_cast<double>(spec.offset_seed)), sz_name);
    if (spec.sub_offset != 0) {
      offset =
          mk::Binary(t, BinaryOp::kAdd, offset, mk::Num(t, spec.sub_offset));
    }
    Expression* new_val = nullptr;
    if (spec.kind == MutationKind::kBitflip) {
      Expression* old_val = DataViewGet(t, dv_name, spec.bits, pos_name);
      Expression* bit =
          mk::Binary(t, BinaryOp::kShiftLeft, mk::Num(t, 1),
                     mk::Num(t, static_cast<double>(spec.operand)));
      new_val = mk::Binary(t, BinaryOp::kBitXor, old_val, bit);
    } else if (spec.kind == MutationKind::kIncrement) {
      Expression* old_val = DataViewGet(t, dv_name, spec.bits, pos_name);
      new_val = mk::Binary(t, BinaryOp::kAdd, old_val,
                           mk::Num(t, static_cast<double>(spec.operand)));
    } else {
      new_val = mk::Num(t, static_cast<double>(spec.operand));
    }
    std::vector<Statement*> write_body = {
        mk::Const(t, pos_name,
                  mk::Binary(t, BinaryOp::kAdd, mk::Id(t, addr_name), offset)),
        mk::If(t,
               mk::Binary(t, BinaryOp::kLessThanEq,
                          mk::Binary(t, BinaryOp::kAdd, mk::Id(t, pos_name),
                                     mk::Num(t, byte_size)),
                          mk::Num(t, kSandboxViewBytes)),
               mk::ExprStmt(
                   t, DataViewSet(t, dv_name, spec.bits, pos_name, new_val))),
    };
    inner.push_back(
        mk::Const(t, sz_name,
                  SandboxCall(t, "getSizeOfObjectAt", {mk::Id(t, addr_name)})));
    inner.push_back(mk::If(t,
                           mk::Binary(t, BinaryOp::kGreaterThanEq,
                                      mk::Id(t, sz_name), mk::Num(t, 4)),
                           mk::Block(t, std::move(write_body))));
  }

  std::vector<Statement*> block = {
      mk::Const(t, addr_name, addr_init),
      mk::If(t,
             mk::Logical(
                 t, LogicalOp::kAnd, mk::Id(t, addr_name),
                 SandboxCall(t, "isWritableObjectAt", {mk::Id(t, addr_name)})),
             mk::Block(t, std::move(inner))),
  };
  return mk::Block(t, std::move(block));
}

}  // namespace

bool IsSandboxTargetVariable(const Variable& variable, bool has_arguments) {
  if (variable.name == "arguments" && !has_arguments) {
    return false;
  }
  switch (variable.type) {
    case JsType::kNumber:
    case JsType::kString:
    case JsType::kBoolean:
    case JsType::kBigInt:
    case JsType::kSymbol:
    case JsType::kNullish:
      return false;
    default:
      return true;
  }
}

bool GenSandboxCorrupt(GenContext& ctx, CodeGen& /*cg*/,
                       std::vector<Statement*>* out) {
  Random& r = ctx.rng();
  Builder& b = ctx.builder;
  Tree* t = b.tree();

  const std::vector<double> weights = {
      kBitflipWeight(),
      kIncrementWeight(),
      kReplaceWeight(),
      kFunctionCodeWeight(),
  };
  double total_weight = 0.0;
  for (double w : weights) {
    total_weight += w;
  }
  if (total_weight <= 0.0) {
    return false;
  }

  std::vector<std::string_view> preferred;
  std::vector<std::string_view> fallback;
  for (const Variable& v : ctx.visible) {
    if (!IsSandboxTargetVariable(v, ctx.syntax.has_arguments)) {
      continue;
    }
    if (v.type == JsType::kUnknown) {
      fallback.push_back(v.name);
    } else {
      preferred.push_back(v.name);
    }
  }

  std::string_view target_name;
  Statement* fresh_decl = nullptr;
  if (!preferred.empty()) {
    target_name = r.Pick(preferred);
  } else if (!fallback.empty()) {
    target_name = r.Pick(fallback);
  } else {
    target_name = b.FreshName("sbx");
    fresh_decl = mk::Const(t, target_name, MakeFreshTarget(t, r));
  }

  const int count = static_cast<int>(r.Range(1, kMaxCorruptions.AsInt()));
  const int max_depth = kMaxDepth.AsInt();
  const double neighbor_chance = kNeighborChance();
  const int max_neighbor_steps = kMaxNeighborSteps.AsInt();
  constexpr std::array<int, 3> kBitWidths = {8, 16, 32};

  std::vector<MutationSpec> specs;
  specs.reserve(static_cast<size_t>(count));
  bool needs_walk = false;
  bool needs_view = false;
  bool needs_builtins = false;
  for (int i = 0; i < count; i++) {
    MutationSpec spec;
    const int depth = static_cast<int>(r.Range(0, max_depth));
    spec.path.reserve(static_cast<size_t>(depth));
    for (int j = 0; j < depth; j++) {
      TraversalStep step;
      if (r.Chance(neighbor_chance)) {
        step.kind = StepKind::kNeighbor;
        step.value = static_cast<uint32_t>(r.Range(1, max_neighbor_steps));
      } else {
        step.kind = StepKind::kPointer;
        step.value = RandomUint32(r);
      }
      spec.path.push_back(step);
    }
    if (depth > 0) {
      needs_walk = true;
      needs_view = true;
    }

    spec.kind = static_cast<MutationKind>(r.Weighted(weights));
    if (spec.kind == MutationKind::kFunctionCode) {
      needs_builtins = true;
      spec.operand = RandomUint32(r);
    } else {
      needs_view = true;
      spec.bits = kBitWidths[r.Index(kBitWidths.size())];
      spec.offset_seed = RandomUint32(r);
      if (spec.bits == 8) {
        spec.sub_offset = static_cast<int>(r.Range(0, 3));
      } else if (spec.bits == 16) {
        spec.sub_offset = static_cast<int>(r.Range(0, 1)) * 2;
      }
      if (spec.kind == MutationKind::kBitflip) {
        spec.operand = static_cast<uint32_t>(r.Range(0, spec.bits - 1));
      } else if (spec.kind == MutationKind::kIncrement) {
        const uint32_t val = RandomMagnitudeValue(r, spec.bits);
        spec.operand = val == 0 ? 1u : val;
      } else {
        spec.operand = RandomMagnitudeValue(r, spec.bits);
      }
    }
    specs.push_back(std::move(spec));
  }

  const bool allow_copy_ro = needs_walk && r.Chance(kCopyReadOnlyChance());
  const std::string_view mv_name = needs_view ? b.FreshName("smv") : "";
  const std::string_view dv_name = needs_view ? b.FreshName("sdv") : "";
  const std::string_view u32_name = allow_copy_ro ? b.FreshName("su") : "";
  const std::string_view builtins_name =
      needs_builtins ? b.FreshName("sbn") : "";
  const std::string_view fn_type_name =
      needs_builtins ? b.FreshName("sft") : "";
  const std::string_view walk_name = needs_walk ? b.FreshName("swk") : "";

  std::vector<Statement*> guard_body;
  // Hoist views and metadata tables before reading raw object addresses.
  if (needs_view) {
    guard_body.push_back(
        mk::Const(t, mv_name,
                  mk::New(t, mk::Member(t, mk::Id(t, "Sandbox"), "MemoryView"),
                          {mk::Num(t, 0), mk::Num(t, kSandboxViewBytes)})));
    guard_body.push_back(mk::Const(
        t, dv_name, mk::New(t, mk::Id(t, "DataView"), {mk::Id(t, mv_name)})));
  }
  if (allow_copy_ro) {
    guard_body.push_back(
        mk::Const(t, u32_name,
                  mk::New(t, mk::Id(t, "Uint32Array"), {mk::Id(t, mv_name)})));
  }
  if (needs_builtins) {
    guard_body.push_back(
        mk::Const(t, builtins_name, SandboxCall(t, "getBuiltinNames", {})));
    guard_body.push_back(
        mk::Const(t, fn_type_name,
                  SandboxCall(t, "getInstanceTypeIdFor",
                              {mk::Str(t, "JS_FUNCTION_TYPE")})));
  }
  if (needs_walk) {
    guard_body.push_back(BuildWalkHelper(b, t, walk_name, target_name, dv_name,
                                         u32_name, allow_copy_ro,
                                         kMaxCopyBytes.AsInt()));
  }
  for (const MutationSpec& spec : specs) {
    guard_body.push_back(BuildMutationStmt(b, t, spec, target_name, walk_name,
                                           dv_name, builtins_name,
                                           fn_type_name));
  }

  Expression* has_sandbox = mk::Logical(
      t, LogicalOp::kAnd,
      mk::Binary(t, BinaryOp::kStrictEq,
                 mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "Sandbox")),
                 mk::Str(t, "object")),
      SandboxCall(t, "isWritable", {mk::Id(t, target_name)}));

  std::vector<Statement*> try_body;
  if (fresh_decl != nullptr) {
    try_body.push_back(fresh_decl);
  }
  try_body.push_back(
      mk::If(t, has_sandbox, mk::Block(t, std::move(guard_body))));
  out->push_back(mk::Try(t, std::move(try_body), b.FreshName("e"), {}));
  return true;
}

}  // namespace redline
