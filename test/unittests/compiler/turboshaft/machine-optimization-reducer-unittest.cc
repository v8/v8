// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/machine-optimization-reducer.h"

#include <algorithm>

#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/use-map.h"
#include "test/unittests/compiler/turboshaft/reducer-test.h"

namespace v8::internal::compiler::turboshaft {

using MachineOptimizationReducerTest = ReducerTest;

TEST_F(MachineOptimizationReducerTest, ReduceToWord32RorWithXorChain) {
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 3> reps = {rep32, rep32, rep32};
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
    auto value = t.template GetParameter<Word32>(0);
    auto other1 = t.template GetParameter<Word32>(1);
    auto other2 = t.template GetParameter<Word32>(2);

    auto shl = t.Asm().Shift(value, 7, ShiftOp::Kind::kShiftLeft,
                             WordRepresentation::Word32());
    auto shr = t.Asm().Shift(value, 25, ShiftOp::Kind::kShiftRightLogical,
                             WordRepresentation::Word32());

    auto xor1 = t.Asm().WordBinop(shl, other1, WordBinopOp::Kind::kBitwiseXor,
                                  WordRepresentation::Word32());
    auto xor2 = t.Asm().WordBinop(xor1, other2, WordBinopOp::Kind::kBitwiseXor,
                                  WordRepresentation::Word32());
    auto xor3 = t.Asm().WordBinop(xor2, shr, WordBinopOp::Kind::kBitwiseXor,
                                  WordRepresentation::Word32());

    t.Capture(xor3, "xor3");
    t.Asm().Return(xor3);
  });

  test.Run<MachineOptimizationReducer>();

  bool found_ror = false;
  for (OpIndex index : test.graph().AllOperationIndices()) {
    if (const ShiftOp* shift = test.graph().Get(index).TryCast<ShiftOp>()) {
      if (shift->kind == ShiftOp::Kind::kRotateRight) {
        found_ror = true;
        break;
      }
    }
  }
  EXPECT_TRUE(found_ror);
}

TEST_F(MachineOptimizationReducerTest, ReduceToWord32RorWithOrChain) {
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 3> reps = {rep32, rep32, rep32};
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
    auto value = t.template GetParameter<Word32>(0);
    auto other1 = t.template GetParameter<Word32>(1);
    auto other2 = t.template GetParameter<Word32>(2);

    auto shl = t.Asm().Shift(value, 7, ShiftOp::Kind::kShiftLeft,
                             WordRepresentation::Word32());
    auto shr = t.Asm().Shift(value, 25, ShiftOp::Kind::kShiftRightLogical,
                             WordRepresentation::Word32());

    auto or1 = t.Asm().WordBinop(shl, other1, WordBinopOp::Kind::kBitwiseOr,
                                 WordRepresentation::Word32());
    auto or2 = t.Asm().WordBinop(or1, other2, WordBinopOp::Kind::kBitwiseOr,
                                 WordRepresentation::Word32());
    auto or3 = t.Asm().WordBinop(or2, shr, WordBinopOp::Kind::kBitwiseOr,
                                 WordRepresentation::Word32());

    t.Capture(or3, "or3");
    t.Asm().Return(or3);
  });

  test.Run<MachineOptimizationReducer>();

  bool found_ror = false;
  for (OpIndex index : test.graph().AllOperationIndices()) {
    if (const ShiftOp* shift = test.graph().Get(index).TryCast<ShiftOp>()) {
      if (shift->kind == ShiftOp::Kind::kRotateRight) {
        found_ror = true;
        break;
      }
    }
  }
  EXPECT_TRUE(found_ror);
}

TEST_F(MachineOptimizationReducerTest, ReduceToWord32RorWithXorTree) {
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 3> reps = {rep32, rep32, rep32};
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
    auto value = t.template GetParameter<Word32>(0);
    auto other1 = t.template GetParameter<Word32>(1);
    auto other2 = t.template GetParameter<Word32>(2);

    auto shl = t.Asm().Shift(value, 7, ShiftOp::Kind::kShiftLeft,
                             WordRepresentation::Word32());
    auto shr = t.Asm().Shift(value, 25, ShiftOp::Kind::kShiftRightLogical,
                             WordRepresentation::Word32());

    auto xor_left =
        t.Asm().WordBinop(shl, other1, WordBinopOp::Kind::kBitwiseXor,
                          WordRepresentation::Word32());
    auto xor_right =
        t.Asm().WordBinop(other2, shr, WordBinopOp::Kind::kBitwiseXor,
                          WordRepresentation::Word32());
    auto xor_root =
        t.Asm().WordBinop(xor_left, xor_right, WordBinopOp::Kind::kBitwiseXor,
                          WordRepresentation::Word32());

    t.Capture(xor_root, "xor_root");
    t.Asm().Return(xor_root);
  });

  test.Run<MachineOptimizationReducer>();

  bool found_ror = false;
  for (OpIndex index : test.graph().AllOperationIndices()) {
    if (const ShiftOp* shift = test.graph().Get(index).TryCast<ShiftOp>()) {
      if (shift->kind == ShiftOp::Kind::kRotateRight) {
        found_ror = true;
        break;
      }
    }
  }
  EXPECT_TRUE(found_ror);
}

TEST_F(MachineOptimizationReducerTest,
       ReduceToWord32RorWithXorTreeMoreThan8Operands) {
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 9> reps;
  for (int i = 0; i < 9; ++i) reps.push_back(rep32);
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
    auto value = t.template GetParameter<Word32>(0);

    auto shl = t.Asm().Shift(value, 7, ShiftOp::Kind::kShiftLeft,
                             WordRepresentation::Word32());
    auto shr = t.Asm().Shift(value, 25, ShiftOp::Kind::kShiftRightLogical,
                             WordRepresentation::Word32());

    auto curr = shl;
    for (auto i = 0; i < 8; ++i) {
      curr = t.Asm().WordBinop(curr, t.template GetParameter<Word32>(i + 1),
                               WordBinopOp::Kind::kBitwiseXor,
                               WordRepresentation::Word32());
    }
    curr = t.Asm().WordBinop(curr, shr, WordBinopOp::Kind::kBitwiseXor,
                             WordRepresentation::Word32());

    t.Asm().Return(curr);
  });

  test.Run<MachineOptimizationReducer>();

  bool found_ror = false;
  int reachable_xors = 0;
  base::SmallVector<OpIndex, 32> worklist;
  for (OpIndex index : test.graph().AllOperationIndices()) {
    if (test.graph().Get(index).Is<ReturnOp>()) {
      worklist.push_back(
          test.graph().Get(index).Cast<ReturnOp>().return_values()[0]);
    }
  }
  std::unordered_set<OpIndex, base::hash<OpIndex>> visited;
  while (!worklist.empty()) {
    OpIndex index = worklist.back();
    worklist.pop_back();
    if (!visited.insert(index).second) continue;
    const Operation& op = test.graph().Get(index);
    if (const ShiftOp* shift = op.TryCast<ShiftOp>()) {
      if (shift->kind == ShiftOp::Kind::kRotateRight) {
        found_ror = true;
      }
    } else if (const WordBinopOp* binop = op.TryCast<WordBinopOp>()) {
      if (binop->kind == WordBinopOp::Kind::kBitwiseXor) {
        reachable_xors++;
      }
    }
    for (OpIndex input : op.inputs()) {
      worklist.push_back(input);
    }
  }
  EXPECT_TRUE(found_ror);
  EXPECT_GE(reachable_xors, 8);
}

TEST_F(MachineOptimizationReducerTest,
       ReduceToWord32RorWithOrTreeMoreThan8Operands) {
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 9> reps;
  for (int i = 0; i < 9; ++i) reps.push_back(rep32);
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
    auto value = t.template GetParameter<Word32>(0);

    auto shl = t.Asm().Shift(value, 7, ShiftOp::Kind::kShiftLeft,
                             WordRepresentation::Word32());
    auto shr = t.Asm().Shift(value, 25, ShiftOp::Kind::kShiftRightLogical,
                             WordRepresentation::Word32());

    auto curr = shl;
    for (auto i = 0; i < 8; ++i) {
      curr = t.Asm().WordBinop(curr, t.template GetParameter<Word32>(i + 1),
                               WordBinopOp::Kind::kBitwiseOr,
                               WordRepresentation::Word32());
    }
    curr = t.Asm().WordBinop(curr, shr, WordBinopOp::Kind::kBitwiseOr,
                             WordRepresentation::Word32());

    t.Asm().Return(curr);
  });

  test.Run<MachineOptimizationReducer>();

  bool found_ror = false;
  int reachable_ors = 0;
  base::SmallVector<OpIndex, 32> worklist;
  for (OpIndex index : test.graph().AllOperationIndices()) {
    if (test.graph().Get(index).Is<ReturnOp>()) {
      worklist.push_back(
          test.graph().Get(index).Cast<ReturnOp>().return_values()[0]);
    }
  }
  std::unordered_set<OpIndex, base::hash<OpIndex>> visited;
  while (!worklist.empty()) {
    OpIndex index = worklist.back();
    worklist.pop_back();
    if (!visited.insert(index).second) continue;
    const Operation& op = test.graph().Get(index);
    if (const ShiftOp* shift = op.TryCast<ShiftOp>()) {
      if (shift->kind == ShiftOp::Kind::kRotateRight) {
        found_ror = true;
      }
    } else if (const WordBinopOp* binop = op.TryCast<WordBinopOp>()) {
      if (binop->kind == WordBinopOp::Kind::kBitwiseOr) {
        reachable_ors++;
      }
    }
    for (OpIndex input : op.inputs()) {
      worklist.push_back(input);
    }
  }
  EXPECT_TRUE(found_ror);
  EXPECT_GE(reachable_ors, 8);
}

namespace {
// SupportedOperations is initialized by the Assembler constructor. These tests
// query it before building their graph, so initialize it explicitly.
bool Word32ShiftIsSafe() {
  SupportedOperations::Initialize();
  return SupportedOperations::word32_shift_is_safe();
}
}  // namespace

// A mask of the shift amount that the machine instruction applies anyway is
// redundant and should be dropped, whether or not it is exactly 0x1f.
TEST_F(MachineOptimizationReducerTest, DropRedundantShiftAmountMask) {
  if (!Word32ShiftIsSafe()) return;

  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
  for (uint32_t mask : {0x1fu, 0x3fu, 0xffffffffu}) {
    auto test = CreateFromGraph(base::VectorOf(reps), [mask](auto& t) {
      auto value = t.template GetParameter<Word32>(0);
      auto amount = t.template GetParameter<Word32>(1);
      V<Word32> masked = t.Asm().Word32BitwiseAnd(amount, mask);
      t.Asm().Return(
          t.Capture(t.Asm().Shift(value, masked, ShiftOp::Kind::kShiftLeft,
                                  WordRepresentation::Word32()),
                    "shift"));
    });

    test.Run<MachineOptimizationReducer>();

    const ShiftOp* shift = test.GetCapturedAs<ShiftOp>("shift");
    ASSERT_NE(shift, nullptr);
    EXPECT_FALSE(test.graph()
                     .Get(shift->right())
                     .template Is<Opmask::kWord32BitwiseAnd>());
  }
}

// A mask that clears bits the machine would have honoured must be kept.
TEST_F(MachineOptimizationReducerTest, KeepNarrowingShiftAmountMask) {
  if (!Word32ShiftIsSafe()) return;

  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
    auto value = t.template GetParameter<Word32>(0);
    auto amount = t.template GetParameter<Word32>(1);
    V<Word32> masked = t.Asm().Word32BitwiseAnd(amount, 0x0f);
    t.Asm().Return(
        t.Capture(t.Asm().Shift(value, masked, ShiftOp::Kind::kShiftLeft,
                                WordRepresentation::Word32()),
                  "shift"));
  });

  test.Run<MachineOptimizationReducer>();

  const ShiftOp* shift = test.GetCapturedAs<ShiftOp>("shift");
  ASSERT_NE(shift, nullptr);
  EXPECT_TRUE(test.graph()
                  .Get(shift->right())
                  .template Is<Opmask::kWord32BitwiseAnd>());
}

TEST_F(MachineOptimizationReducerTest,
       MakeTupleOpExcludedFromUseCountAndUseMap) {
  OpIndex tuple;
  OpIndex proj0;
  OpIndex proj1;
  OpIndex consumer;

  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
  base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
  auto test = CreateFromGraph(base::VectorOf(reps), [&](auto& t) {
    auto a = t.template GetParameter<Word32>(0);
    auto b = t.template GetParameter<Word32>(1);

    auto binop = t.Asm().OverflowCheckedBinop(
        a, b, OverflowCheckedBinopOp::Kind::kSignedAdd,
        WordRepresentation::Word32());
    tuple = binop;
    auto p0 = t.Asm().template Projection<0>(binop, rep32);
    auto p1 = t.Asm().template Projection<1>(binop, rep32);
    proj0 = p0;
    proj1 = p1;

    // MakeTupleOp itself must have 0 uses.
    EXPECT_TRUE(t.graph().Get(tuple).saturated_use_count.Is(0));
    // Both projections should initially have 0 uses despite being bundled in
    // MakeTupleOp.
    EXPECT_TRUE(t.graph().Get(proj0).saturated_use_count.Is(0));
    EXPECT_TRUE(t.graph().Get(proj1).saturated_use_count.Is(0));

    // Adding a temporary consumer increments proj0's saturated_use_count to 1.
    t.Asm().Word32Add(V<Word32>::Cast(proj0), a);
    EXPECT_TRUE(t.graph().Get(proj0).saturated_use_count.Is(1));

    // Removing the consumer decrements proj0's saturated_use_count back to 0.
    t.graph().RemoveLast();
    EXPECT_TRUE(t.graph().Get(proj0).saturated_use_count.Is(0));

    // Adding the actual consumer leaves saturated_use_count at 1.
    consumer = t.Asm().Word32Add(V<Word32>::Cast(proj0), a);
    EXPECT_TRUE(t.graph().Get(proj0).saturated_use_count.Is(1));
    EXPECT_TRUE(
        t.graph().Get(consumer).IsOnlyUserOf(t.graph().Get(proj0), t.graph()));

    // Adding and removing a MakeTupleOp leaves proj0's saturated_use_count
    // unchanged at 1.
    t.Asm().MakeTuple(proj0, proj1);
    t.graph().RemoveLast();
    EXPECT_TRUE(t.graph().Get(proj0).saturated_use_count.Is(1));

    t.Asm().Return(consumer);
  });

  const Graph& graph = test.graph();
  const Operation& tuple_op = graph.Get(tuple);
  EXPECT_TRUE(tuple_op.Is<MakeTupleOp>());
  EXPECT_TRUE(tuple_op.saturated_use_count.Is(0));

  const Operation& proj0_op = graph.Get(proj0);
  const Operation& proj1_op = graph.Get(proj1);
  EXPECT_TRUE(proj0_op.Is<ProjectionOp>());
  EXPECT_TRUE(proj1_op.Is<ProjectionOp>());
  EXPECT_TRUE(proj0_op.saturated_use_count.Is(1));
  EXPECT_TRUE(proj1_op.saturated_use_count.Is(0));
  EXPECT_TRUE(graph.Get(consumer).IsOnlyUserOf(proj0_op, graph));

  // Verify UseMap ignores MakeTupleOp: unused projection has no uses, and used
  // projection has only consumer (not MakeTupleOp).
  UseMap use_map(graph, test.zone());
  EXPECT_TRUE(use_map.uses(proj1).empty());
  auto proj0_uses = use_map.uses(proj0);
  ASSERT_EQ(proj0_uses.size(), 1u);
  EXPECT_EQ(proj0_uses[0], consumer);
}

#if defined(V8_TARGET_ARCH_X64) || defined(V8_TARGET_ARCH_ARM64) ||      \
    defined(V8_TARGET_ARCH_LOONG64) || defined(V8_TARGET_ARCH_MIPS64) || \
    defined(V8_TARGET_ARCH_RISCV64)
TEST_F(MachineOptimizationReducerTest, ReduceNestedWord64Add128ToWord64Add3) {
  const RegisterRepresentation rep64 = RegisterRepresentation::Word64();
  base::SmallVector<RegisterRepresentation, 3> reps = {rep64, rep64, rep64};
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
    auto a = t.template GetParameter<Word64>(0);
    auto b = t.template GetParameter<Word64>(1);
    auto c = t.template GetParameter<Word64>(2);
    auto zero = t.Asm().Word64Constant(uint64_t{0});

    auto add1 = t.Asm().Add128(a, zero, b, zero);
    auto add1_low = t.Asm().template Projection<0>(add1);
    auto add1_high = t.Asm().template Projection<1>(add1);

    auto add2 = t.Asm().Add128(add1_low, add1_high, c, zero);
    auto sum = t.Asm().template Projection<0>(add2);
    t.Asm().Return(sum);
  });

  test.Run<MachineOptimizationReducer>();

  bool found_add3 = false;
  for (OpIndex index : test.graph().AllOperationIndices()) {
    if (test.graph().Get(index).Is<Word64Add3Op>()) {
      found_add3 = true;
      break;
    }
  }
  EXPECT_TRUE(found_add3);
}
#endif

TEST_F(MachineOptimizationReducerTest, SelfComparisonLessThanOrEqual) {
  {
    // Word32
    const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
    base::SmallVector<RegisterRepresentation, 1> reps = {rep32};
    for (ComparisonOp::Kind kind :
         {ComparisonOp::Kind::kSignedLessThanOrEqual,
          ComparisonOp::Kind::kUnsignedLessThanOrEqual}) {
      auto test = CreateFromGraph(base::VectorOf(reps), [kind](auto& t) {
        auto x = t.template GetParameter<Word32>(0);
        auto cmp =
            t.Asm().Comparison(x, x, kind, RegisterRepresentation::Word32());
        t.Asm().Return(cmp);
      });

      test.Run<MachineOptimizationReducer>();

      const ReturnOp* ret = test.graph()
                                .Get(test.graph().LastOperation())
                                .template TryCast<ReturnOp>();
      ASSERT_NE(ret, nullptr);
      ASSERT_EQ(ret->return_values().size(), 1u);

      const ConstantOp* constant = test.graph()
                                       .Get(ret->return_values()[0])
                                       .template TryCast<ConstantOp>();
      ASSERT_NE(constant, nullptr);
      EXPECT_EQ(constant->kind, ConstantOp::Kind::kWord32);
      EXPECT_EQ(constant->word32(), 1u);
      EXPECT_EQ(test.CountOp(Opcode::kComparison), 0u);
    }
  }
  {
    // Word64
    const RegisterRepresentation rep64 = RegisterRepresentation::Word64();
    base::SmallVector<RegisterRepresentation, 1> reps = {rep64};
    for (ComparisonOp::Kind kind :
         {ComparisonOp::Kind::kSignedLessThanOrEqual,
          ComparisonOp::Kind::kUnsignedLessThanOrEqual}) {
      auto test = CreateFromGraph(base::VectorOf(reps), [kind](auto& t) {
        auto x = t.template GetParameter<Word64>(0);
        auto cmp =
            t.Asm().Comparison(x, x, kind, RegisterRepresentation::Word64());
        t.Asm().Return(cmp);
      });

      test.Run<MachineOptimizationReducer>();

      const ReturnOp* ret = test.graph()
                                .Get(test.graph().LastOperation())
                                .template TryCast<ReturnOp>();
      ASSERT_NE(ret, nullptr);
      ASSERT_EQ(ret->return_values().size(), 1u);

      const ConstantOp* constant = test.graph()
                                       .Get(ret->return_values()[0])
                                       .template TryCast<ConstantOp>();
      ASSERT_NE(constant, nullptr);
      EXPECT_EQ(constant->kind, ConstantOp::Kind::kWord32);
      EXPECT_EQ(constant->word32(), 1u);
      EXPECT_EQ(test.CountOp(Opcode::kComparison), 0u);
    }
  }
}

TEST_F(MachineOptimizationReducerTest, SelfComparisonLessThan) {
  {
    // Word32
    const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
    base::SmallVector<RegisterRepresentation, 1> reps = {rep32};
    for (ComparisonOp::Kind kind : {ComparisonOp::Kind::kSignedLessThan,
                                    ComparisonOp::Kind::kUnsignedLessThan}) {
      auto test = CreateFromGraph(base::VectorOf(reps), [kind](auto& t) {
        auto x = t.template GetParameter<Word32>(0);
        auto cmp =
            t.Asm().Comparison(x, x, kind, RegisterRepresentation::Word32());
        t.Asm().Return(cmp);
      });

      test.Run<MachineOptimizationReducer>();

      const ReturnOp* ret = test.graph()
                                .Get(test.graph().LastOperation())
                                .template TryCast<ReturnOp>();
      ASSERT_NE(ret, nullptr);
      ASSERT_EQ(ret->return_values().size(), 1u);

      const ConstantOp* constant = test.graph()
                                       .Get(ret->return_values()[0])
                                       .template TryCast<ConstantOp>();
      ASSERT_NE(constant, nullptr);
      EXPECT_EQ(constant->kind, ConstantOp::Kind::kWord32);
      EXPECT_EQ(constant->word32(), 0u);
      EXPECT_EQ(test.CountOp(Opcode::kComparison), 0u);
    }
  }
  {
    // Word64
    const RegisterRepresentation rep64 = RegisterRepresentation::Word64();
    base::SmallVector<RegisterRepresentation, 1> reps = {rep64};
    for (ComparisonOp::Kind kind : {ComparisonOp::Kind::kSignedLessThan,
                                    ComparisonOp::Kind::kUnsignedLessThan}) {
      auto test = CreateFromGraph(base::VectorOf(reps), [kind](auto& t) {
        auto x = t.template GetParameter<Word64>(0);
        auto cmp =
            t.Asm().Comparison(x, x, kind, RegisterRepresentation::Word64());
        t.Asm().Return(cmp);
      });

      test.Run<MachineOptimizationReducer>();

      const ReturnOp* ret = test.graph()
                                .Get(test.graph().LastOperation())
                                .template TryCast<ReturnOp>();
      ASSERT_NE(ret, nullptr);
      ASSERT_EQ(ret->return_values().size(), 1u);

      const ConstantOp* constant = test.graph()
                                       .Get(ret->return_values()[0])
                                       .template TryCast<ConstantOp>();
      ASSERT_NE(constant, nullptr);
      EXPECT_EQ(constant->kind, ConstantOp::Kind::kWord32);
      EXPECT_EQ(constant->word32(), 0u);
      EXPECT_EQ(test.CountOp(Opcode::kComparison), 0u);
    }
  }
}

TEST_F(MachineOptimizationReducerTest, Float64ToInt64ToFloat64Reversibility) {
  const RegisterRepresentation rep_f64 = RegisterRepresentation::Float64();
  base::SmallVector<RegisterRepresentation, 1> reps = {rep_f64};

  // ReversibleFloat64ToInt64 excludes -0, so converting back to Float64 folds
  // to the original input parameter.
  {
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      auto x = t.template GetParameter<Float64>(0);
      auto i64 = t.Asm().ReversibleFloat64ToInt64(x);
      auto f64 = t.Asm().ReversibleInt64ToFloat64(i64);
      t.Asm().Return(f64);
    });

    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    EXPECT_TRUE(test.graph().Get(ret->return_values()[0]).Is<ParameterOp>());
  }

  // TruncateFloat64ToInt64OverflowUndefined maps -0 to 0, so converting back to
  // Float64 must not fold to the original input.
  {
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      auto x = t.template GetParameter<Float64>(0);
      auto i64 = t.Asm().TruncateFloat64ToInt64OverflowUndefined(x);
      auto f64 = t.Asm().ReversibleInt64ToFloat64(i64);
      t.Asm().Return(f64);
    });

    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    EXPECT_TRUE(test.graph().Get(ret->return_values()[0]).Is<ChangeOp>());
  }
}

TEST_F(MachineOptimizationReducerTest, DoubleEqualZeroOnBit) {
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();

  // (cmp == 0) == 0 => cmp when `cmp` is a ComparisonOp (IsBit).
  {
    base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      auto x = t.template GetParameter<Word32>(0);
      auto y = t.template GetParameter<Word32>(1);
      auto cmp = t.Asm().Comparison(x, y, ComparisonOp::Kind::kSignedLessThan,
                                    RegisterRepresentation::Word32());
      t.Asm().Return(t.Asm().IsNonZero(cmp));
    });

    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    const ComparisonOp* cmp =
        test.graph().Get(ret->return_values()[0]).TryCast<ComparisonOp>();
    ASSERT_NE(cmp, nullptr);
    EXPECT_EQ(cmp->kind, ComparisonOp::Kind::kSignedLessThan);
  }

  // (x == 0) == 0 must not fold to `x` for an arbitrary non-bit Word32 input.
  {
    base::SmallVector<RegisterRepresentation, 1> reps = {rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      auto x = t.template GetParameter<Word32>(0);
      t.Asm().Return(t.Asm().IsNonZero(x));
    });

    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    const ComparisonOp* cmp =
        test.graph().Get(ret->return_values()[0]).TryCast<ComparisonOp>();
    ASSERT_NE(cmp, nullptr);
    EXPECT_EQ(cmp->kind, ComparisonOp::Kind::kEqual);
    EXPECT_EQ(test.CountOp(Opcode::kComparison), 2u);
  }
}

TEST_F(MachineOptimizationReducerTest, BranchOnShiftRightOutZeros) {
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();

  auto get_branch_condition = [](auto& test) -> const Operation* {
    EXPECT_EQ(test.CountOp(Opcode::kBranch), 1u);
    auto ops = test.graph().AllOperations();
    auto it = std::find_if(ops.begin(), ops.end(), [](const Operation& op) {
      return op.Is<BranchOp>();
    });
    if (it == ops.end()) return nullptr;
    const Operation& op = *it;
    return &test.graph().Get(op.Cast<BranchOp>().condition());
  };

  // Unused ShiftRightArithmeticShiftOutZeros in a branch condition is bypassed.
  {
    base::SmallVector<RegisterRepresentation, 1> reps = {rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> x = t.template GetParameter<Word32>(0);
      V<Word32> shifted = t.Asm().Word32ShiftRightArithmeticShiftOutZeros(x, 1);
      Block* if_true = t.Asm().NewBlock();
      Block* if_false = t.Asm().NewBlock();
      t.Asm().Branch(shifted, if_true, if_false);
      t.Asm().Bind(if_true);
      t.Asm().Return(t.Asm().Word32Constant(1));
      t.Asm().Bind(if_false);
      t.Asm().Return(t.Asm().Word32Constant(0));
    });

    test.Run<MachineOptimizationReducer>();
    const Operation* cond = get_branch_condition(test);
    ASSERT_NE(cond, nullptr);
    EXPECT_TRUE(cond->Is<ParameterOp>());
  }

  // If the shift already has a prior use, keep branching on the shift.
  {
    base::SmallVector<RegisterRepresentation, 1> reps = {rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> x = t.template GetParameter<Word32>(0);
      V<Word32> shifted = t.Asm().Word32ShiftRightArithmeticShiftOutZeros(x, 1);
      V<Word32> sum = t.Asm().Word32Add(shifted, t.Asm().Word32Constant(1));
      Block* if_true = t.Asm().NewBlock();
      Block* if_false = t.Asm().NewBlock();
      t.Asm().Branch(shifted, if_true, if_false);
      t.Asm().Bind(if_true);
      t.Asm().Return(sum);
      t.Asm().Bind(if_false);
      t.Asm().Return(t.Asm().Word32Constant(0));
    });

    test.Run<MachineOptimizationReducer>();
    const Operation* cond = get_branch_condition(test);
    ASSERT_NE(cond, nullptr);
    EXPECT_TRUE(cond->Is<ShiftOp>());
  }

  // Regular ShiftRightArithmetic (which may shift out non-zero bits) is not
  // bypassed.
  {
    base::SmallVector<RegisterRepresentation, 1> reps = {rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> x = t.template GetParameter<Word32>(0);
      V<Word32> shifted = t.Asm().Word32ShiftRightArithmetic(x, 1);
      Block* if_true = t.Asm().NewBlock();
      Block* if_false = t.Asm().NewBlock();
      t.Asm().Branch(shifted, if_true, if_false);
      t.Asm().Bind(if_true);
      t.Asm().Return(t.Asm().Word32Constant(1));
      t.Asm().Bind(if_false);
      t.Asm().Return(t.Asm().Word32Constant(0));
    });

    test.Run<MachineOptimizationReducer>();
    const Operation* cond = get_branch_condition(test);
    ASSERT_NE(cond, nullptr);
    EXPECT_TRUE(cond->Is<ShiftOp>());
  }

  // Non-constant ShiftRightArithmeticShiftOutZeros in a branch condition
  // (both `x >> y` and `(x >> y) == 0`) is bypassed when unused.
  {
    base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> x = t.template GetParameter<Word32>(0);
      V<Word32> y = t.template GetParameter<Word32>(1);
      V<Word32> shifted = t.Asm().Word32ShiftRightArithmeticShiftOutZeros(x, y);
      Block* if_true = t.Asm().NewBlock();
      Block* if_false = t.Asm().NewBlock();
      t.Asm().Branch(shifted, if_true, if_false);
      t.Asm().Bind(if_true);
      t.Asm().Return(t.Asm().Word32Constant(1));
      t.Asm().Bind(if_false);
      t.Asm().Return(t.Asm().Word32Constant(0));
    });

    test.Run<MachineOptimizationReducer>();
    const Operation* cond = get_branch_condition(test);
    ASSERT_NE(cond, nullptr);
    EXPECT_TRUE(cond->Is<ParameterOp>());
  }
  {
    base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> x = t.template GetParameter<Word32>(0);
      V<Word32> y = t.template GetParameter<Word32>(1);
      V<Word32> shifted = t.Asm().Word32ShiftRightArithmeticShiftOutZeros(x, y);
      V<Word32> eq = t.Asm().Word32Equal(shifted, 0);
      Block* if_true = t.Asm().NewBlock();
      Block* if_false = t.Asm().NewBlock();
      t.Asm().Branch(eq, if_true, if_false);
      t.Asm().Bind(if_true);
      t.Asm().Return(t.Asm().Word32Constant(1));
      t.Asm().Bind(if_false);
      t.Asm().Return(t.Asm().Word32Constant(0));
    });

    test.Run<MachineOptimizationReducer>();
    const Operation* cond = get_branch_condition(test);
    ASSERT_NE(cond, nullptr);
    EXPECT_TRUE(cond->Is<ParameterOp>());
  }
}

TEST_F(MachineOptimizationReducerTest, EqualZeroOnShiftRightOutZeros) {
  const WordRepresentation rep32 = WordRepresentation::Word32();
  const WordRepresentation rep64 = WordRepresentation::Word64();

  // (x >> y) == 0 => x == 0 for non-constant `y` on Word32 and Word64 when the
  // shift has no prior use.
  for (WordRepresentation rep : {rep32, rep64}) {
    base::SmallVector<RegisterRepresentation, 2> reps = {rep, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [rep](auto& t) {
      V<Word> x = t.template GetParameter<Word>(0);
      V<Word32> y = t.template GetParameter<Word32>(1);
      V<Word> shifted = t.Asm().ShiftRightArithmeticShiftOutZeros(x, y, rep);
      V<Word32> eq = t.Asm().Equal(shifted, t.Asm().WordConstant(0, rep), rep);
      t.Asm().Return(eq);
    });

    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    const ComparisonOp* cmp =
        test.graph().Get(ret->return_values()[0]).TryCast<ComparisonOp>();
    ASSERT_NE(cmp, nullptr);
    EXPECT_EQ(cmp->kind, ComparisonOp::Kind::kEqual);
    EXPECT_TRUE(test.graph().Get(cmp->left()).Is<ParameterOp>());
  }

  // If the shift already has a prior use, keep comparing the shift against 0.
  {
    base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> x = t.template GetParameter<Word32>(0);
      V<Word32> y = t.template GetParameter<Word32>(1);
      V<Word32> shifted = t.Asm().Word32ShiftRightArithmeticShiftOutZeros(x, y);
      V<Word32> sum = t.Asm().Word32Add(shifted, 1);
      V<Word32> eq = t.Asm().Word32Equal(shifted, 0);
      t.Asm().Return(t.Asm().Word32BitwiseOr(sum, eq));
    });

    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    const WordBinopOp* bit_or =
        test.graph().Get(ret->return_values()[0]).TryCast<WordBinopOp>();
    ASSERT_NE(bit_or, nullptr);
    const ComparisonOp* cmp =
        test.graph().Get(bit_or->right()).TryCast<ComparisonOp>();
    ASSERT_NE(cmp, nullptr);
    EXPECT_EQ(cmp->kind, ComparisonOp::Kind::kEqual);
    EXPECT_TRUE(test.graph().Get(cmp->left()).Is<ShiftOp>());
  }
}

TEST_F(MachineOptimizationReducerTest, TaggedPointerLoadSmiCheckAndCompare) {
  struct Case {
    MemoryRepresentation mem_rep;
    bool is_uncompressed;
    bool should_fold;
  };
  constexpr Case kCases[] = {
      {MemoryRepresentation::TaggedPointer(), false, true},
      {MemoryRepresentation::UncompressedTaggedPointer(), true, true},
      {MemoryRepresentation::AnyTagged(), false, false},
      {MemoryRepresentation::AnyUncompressedTagged(), true, false},
      {MemoryRepresentation::TaggedSigned(), false, false},
      {MemoryRepresentation::UncompressedTaggedSigned(), true, false},
  };
  auto check_folded_to_zero = [](TestInstance& test, const char* name,
                                 bool should_fold) {
    const ConstantOp* constant = test.GetCapture(name).GetFirst<ConstantOp>();
    if (should_fold) {
      ASSERT_NE(constant, nullptr) << name;
      EXPECT_EQ(constant->kind, ConstantOp::Kind::kWord32) << name;
      EXPECT_EQ(constant->word32(), 0u) << name;
    } else {
      EXPECT_EQ(constant, nullptr) << name;
    }
  };
  constexpr Tagged<Smi> kSmis[] = {Smi::zero(), Smi::FromInt(-1)};
  for (const Case& c : kCases) {
    base::SmallVector<RegisterRepresentation, 1> reps = {
        c.is_uncompressed ? RegisterRepresentation::WordPtr()
                          : RegisterRepresentation::Tagged()};
    for (Tagged<Smi> smi_val : kSmis) {
      auto test = CreateFromGraph(base::VectorOf(reps), [c, smi_val](auto& t) {
        V<Object> loaded =
            c.is_uncompressed
                ? t.Asm().Load(t.template GetParameter<WordPtr>(0),
                               LoadOp::Kind::RawAligned(), c.mem_rep, 0)
                : t.Asm().Load(t.template GetParameter<HeapObject>(0),
                               LoadOp::Kind::TaggedBase(), c.mem_rep, 0);
        V<Word32> is_smi = t.Asm().IsSmi(loaded);
        V<Smi> smi = t.Asm().SmiConstant(smi_val);
        V<Word32> eq_smi = t.Asm().TaggedEqual(loaded, smi);
        V<Word32> smi_eq = t.Asm().TaggedEqual(smi, loaded);
        t.Capture(is_smi, "is_smi");
        t.Capture(eq_smi, "eq_smi");
        t.Capture(smi_eq, "smi_eq");
        t.Asm().Return(t.Asm().Word32BitwiseOr(
            is_smi, t.Asm().Word32BitwiseOr(eq_smi, smi_eq)));
      });
      test.Run<MachineOptimizationReducer>();
      check_folded_to_zero(test, "is_smi", c.should_fold);
      check_folded_to_zero(test, "eq_smi", c.should_fold);
      check_folded_to_zero(test, "smi_eq", c.should_fold);
    }
  }

  // Ensure both operand orders fold when both inputs are ConstantOps
  // (HeapConstant vs. SmiConstant).
  for (Tagged<Smi> smi_val : kSmis) {
    auto const_test = CreateFromGraph(0, [smi_val](auto& t) {
      V<HeapObject> heap_const = t.Asm().HeapConstant(t.factory().null_value());
      V<Smi> smi_const = t.Asm().SmiConstant(smi_val);
      V<Word32> heap_eq_smi = t.Asm().TaggedEqual(heap_const, smi_const);
      V<Word32> smi_eq_heap = t.Asm().TaggedEqual(smi_const, heap_const);
      t.Capture(heap_eq_smi, "heap_eq_smi");
      t.Capture(smi_eq_heap, "smi_eq_heap");
      t.Asm().Return(t.Asm().Word32BitwiseOr(heap_eq_smi, smi_eq_heap));
    });
    const_test.Run<MachineOptimizationReducer>();
    check_folded_to_zero(const_test, "heap_eq_smi", true);
    check_folded_to_zero(const_test, "smi_eq_heap", true);
  }
}

TEST_F(MachineOptimizationReducerTest, SelectSameValues) {
  // Select(cond, x, x) -> x for Word32.
  {
    const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
    base::SmallVector<RegisterRepresentation, 2> reps = {rep32, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> cond = t.template GetParameter<Word32>(0);
      V<Word32> val = t.template GetParameter<Word32>(1);
      t.Asm().Return(t.Asm().Word32Select(cond, val, val));
    });
    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    const ParameterOp* param =
        test.graph().Get(ret->return_values()[0]).TryCast<ParameterOp>();
    ASSERT_NE(param, nullptr);
    EXPECT_EQ(param->parameter_index, 1);
  }

  // Select(cond, x, x) -> x for Float64.
  {
    base::SmallVector<RegisterRepresentation, 2> reps = {
        RegisterRepresentation::Word32(), RegisterRepresentation::Float64()};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> cond = t.template GetParameter<Word32>(0);
      V<Float64> val = t.template GetParameter<Float64>(1);
      t.Asm().Return(t.Asm().Float64Select(cond, val, val));
    });
    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    const ParameterOp* param =
        test.graph().Get(ret->return_values()[0]).TryCast<ParameterOp>();
    ASSERT_NE(param, nullptr);
    EXPECT_EQ(param->parameter_index, 1);
  }

  // Select(cond, x, y) with distinct values is preserved.
  {
    const RegisterRepresentation rep32 = RegisterRepresentation::Word32();
    base::SmallVector<RegisterRepresentation, 3> reps = {rep32, rep32, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word32> cond = t.template GetParameter<Word32>(0);
      V<Word32> vtrue = t.template GetParameter<Word32>(1);
      V<Word32> vfalse = t.template GetParameter<Word32>(2);
      t.Asm().Return(t.Asm().Word32Select(cond, vtrue, vfalse));
    });
    test.Run<MachineOptimizationReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->return_values().size(), 1u);
    EXPECT_TRUE(test.graph().Get(ret->return_values()[0]).Is<SelectOp>());
  }
}

#if V8_TARGET_ARCH_64_BIT
TEST_F(MachineOptimizationReducerTest, SplitAddBaseAndIndexFoldsShiftScale) {
  const RegisterRepresentation rep64 = RegisterRepresentation::Word64();
  const RegisterRepresentation rep32 = RegisterRepresentation::Word32();

  // Case 1: ExternalConstant + (index << 2). ReduceWordBinop canonicalizes
  // ExternalConstant onto the RHS, and ReduceLoad should keep it as base so
  // ReduceMemoryIndex folds the shift into element_scale = 2.
  {
    base::SmallVector<RegisterRepresentation, 1> reps = {rep64};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word64> index = t.template GetParameter<Word64>(0);
      V<Word64> shifted = t.Asm().Word64ShiftLeft(index, 2);
      V<WordPtr> base =
          t.Asm().ExternalConstant(ExternalReference::address_of_min_int());
      V<Word64> addr = t.Asm().Word64Add(base, shifted);
      V<Word32> loaded = t.Asm().Load(addr, LoadOp::Kind::RawAligned(),
                                      MemoryRepresentation::Uint32(), 8);
      t.Capture(loaded, "loaded");
      t.Asm().Return(loaded);
    });

    test.Run<MachineOptimizationReducer>();
    const LoadOp* load = test.GetCapturedAs<LoadOp>("loaded");
    ASSERT_NE(load, nullptr);
    EXPECT_TRUE(test.graph().Get(load->base()).Is<ConstantOp>());
    ASSERT_TRUE(load->index().valid());
    EXPECT_TRUE(test.graph().Get(load->index().value()).Is<ParameterOp>());
    EXPECT_EQ(load->element_size_log2, 2);
    EXPECT_EQ(load->offset, 8);
  }

  // Case 2: (index << 2) + base_param on Store. ReduceStore should put the
  // non-shifted base parameter in base and fold the shift into element_scale.
  {
    base::SmallVector<RegisterRepresentation, 3> reps = {rep64, rep64, rep32};
    auto test = CreateFromGraph(base::VectorOf(reps), [](auto& t) {
      V<Word64> base = t.template GetParameter<Word64>(0);
      V<Word64> index = t.template GetParameter<Word64>(1);
      V<Word32> val = t.template GetParameter<Word32>(2);
      V<Word64> shifted = t.Asm().Word64ShiftLeft(index, 2);
      V<Word64> addr = t.Asm().Word64Add(shifted, base);
      t.Asm().Store(addr, val, StoreOp::Kind::RawAligned(),
                    MemoryRepresentation::Uint32(),
                    WriteBarrierKind::kNoWriteBarrier, 4);
      t.Asm().Return(val);
    });

    test.Run<MachineOptimizationReducer>();
    const StoreOp* store = nullptr;
    for (OpIndex idx : test.graph().AllOperationIndices()) {
      if (const StoreOp* s = test.graph().Get(idx).TryCast<StoreOp>()) {
        store = s;
        break;
      }
    }
    ASSERT_NE(store, nullptr);
    EXPECT_EQ(store->element_size_log2, 2);
    EXPECT_EQ(store->offset, 4);
    ASSERT_TRUE(store->index().valid());
    EXPECT_TRUE(test.graph().Get(store->base()).Is<ParameterOp>());
    EXPECT_TRUE(test.graph().Get(store->index().value()).Is<ParameterOp>());
  }
}
#endif  // V8_TARGET_ARCH_64_BIT

}  // namespace v8::internal::compiler::turboshaft
