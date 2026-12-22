// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/store-pair-reducer.h"

#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/copying-phase.h"
#include "src/compiler/turboshaft/load-store-simplification-reducer.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/value-numbering-reducer.h"
#include "test/unittests/compiler/turboshaft/reducer-test.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

namespace {

constexpr RegisterRepresentation kWordPtr = RegisterRepresentation::WordPtr();
constexpr RegisterRepresentation kWord64 = RegisterRepresentation::Word64();
constexpr MemoryRepresentation kInt64 = MemoryRepresentation::Int64();
constexpr StoreOp::Kind kRaw = StoreOp::Kind::RawAligned();
constexpr WriteBarrierKind kNoWriteBarrier = WriteBarrierKind::kNoWriteBarrier;

}  // namespace

class StorePairReducerTest : public ReducerTest {
 public:
  // Runs the reducers as they are stacked before instruction selection.
  void Run(TestInstance& test) {
    test.Run<LoadStoreSimplificationReducer, StorePairReducer,
             ValueNumberingReducer>();
  }

  const StorePairOp* GetStorePair(TestInstance& test) {
    for (const Operation& op : test.graph().AllOperations()) {
      if (const StorePairOp* pair = op.TryCast<StorePairOp>()) return pair;
    }
    return nullptr;
  }
};

TEST_F(StorePairReducerTest, Pair) {
  for (MemoryRepresentation rep :
       {MemoryRepresentation::Int32(), MemoryRepresentation::Int64(),
        MemoryRepresentation::AnyTagged()}) {
    // Tagged stores get a write barrier in this configuration.
    if (v8_flags.enable_unconditional_write_barriers &&
        rep.IsCompressibleTagged()) {
      continue;
    }
    const int size = rep.SizeInBytes();
    const RegisterRepresentation value_rep = rep.ToRegisterRepresentation();
    for (bool lower_first : {true, false}) {
      auto test = CreateFromGraph(
          base::VectorOf({kWordPtr, value_rep, value_rep}), [&](auto& Asm) {
            OpIndex base =
                Asm.Capture(Asm.template GetParameter<Any>(0), "base");
            OpIndex lower =
                Asm.Capture(Asm.template GetParameter<Any>(1), "lower");
            OpIndex upper =
                Asm.Capture(Asm.template GetParameter<Any>(2), "upper");
            if (lower_first) {
              __ Store(base, lower, kRaw, rep, kNoWriteBarrier, 2 * size);
            }
            __ Store(base, upper, kRaw, rep, kNoWriteBarrier, 3 * size);
            if (!lower_first) {
              __ Store(base, lower, kRaw, rep, kNoWriteBarrier, 2 * size);
            }
            __ Return(__ Word32Constant(0));
          });
      Run(test);
      EXPECT_EQ(0u, test.CountOp(Opcode::kStore));
      ASSERT_EQ(1u, test.CountOp(Opcode::kStorePair));
      const StorePairOp* pair = GetStorePair(test);
      EXPECT_TRUE(test.GetCapture("base").Is(pair->base()));
      EXPECT_TRUE(test.GetCapture("lower").Is(pair->first()));
      EXPECT_TRUE(test.GetCapture("upper").Is(pair->second()));
      EXPECT_EQ(rep, pair->first_rep);
      EXPECT_EQ(rep, pair->second_rep);
      EXPECT_EQ(2 * size, pair->offset);
      EXPECT_FALSE(pair->maybe_initializing_or_transitioning);
    }
  }
}

TEST_F(StorePairReducerTest, PairOfDifferentRepresentations) {
  if (!COMPRESS_POINTERS_BOOL) return;
  if (v8_flags.enable_unconditional_write_barriers) return;
  auto test = CreateFromGraph(
      base::VectorOf({kWordPtr, RegisterRepresentation::Tagged(),
                      RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        OpIndex base = Asm.template GetParameter<Any>(0);
        __ Store(base, Asm.template GetParameter<Any>(1), kRaw,
                 MemoryRepresentation::TaggedSigned(), kNoWriteBarrier, 8,
                 true);
        __ Store(base, Asm.template GetParameter<Any>(2), kRaw,
                 MemoryRepresentation::Uint32(), kNoWriteBarrier, 12);
        __ Return(__ Word32Constant(0));
      });
  Run(test);
  EXPECT_EQ(0u, test.CountOp(Opcode::kStore));
  ASSERT_EQ(1u, test.CountOp(Opcode::kStorePair));
  const StorePairOp* pair = GetStorePair(test);
  EXPECT_EQ(MemoryRepresentation::TaggedSigned(), pair->first_rep);
  EXPECT_EQ(MemoryRepresentation::Uint32(), pair->second_rep);
  EXPECT_TRUE(pair->maybe_initializing_or_transitioning);
}

TEST_F(StorePairReducerTest, OffsetRange) {
  // The offset of the first value is a signed 7-bit multiple of the size.
  const struct {
    int32_t offset;
    bool is_pair;
  } kCases[] = {
      {-256, true}, {252, true}, {-260, false}, {256, false}, {6, false}};
  for (const auto& test_case : kCases) {
    auto test = CreateFromGraph(
        base::VectorOf({kWordPtr, RegisterRepresentation::Word32()}),
        [&](auto& Asm) {
          OpIndex base = Asm.template GetParameter<Any>(0);
          OpIndex value = Asm.template GetParameter<Any>(1);
          for (int32_t offset : {test_case.offset, test_case.offset + 4}) {
            __ Store(base, value, kRaw, MemoryRepresentation::Int32(),
                     kNoWriteBarrier, offset);
          }
          __ Return(__ Word32Constant(0));
        });
    Run(test);
    EXPECT_EQ(test_case.is_pair ? 1u : 0u, test.CountOp(Opcode::kStorePair))
        << test_case.offset;
    EXPECT_EQ(test_case.is_pair ? 0u : 2u, test.CountOp(Opcode::kStore))
        << test_case.offset;
  }
}

TEST_F(StorePairReducerTest, ThreeStores) {
  auto test =
      CreateFromGraph(base::VectorOf({kWordPtr, kWord64}), [](auto& Asm) {
        for (int32_t offset : {8, 16, 24}) {
          __ Store(Asm.template GetParameter<Any>(0),
                   Asm.template GetParameter<Any>(1), kRaw, kInt64,
                   kNoWriteBarrier, offset);
        }
        __ Return(__ Word32Constant(0));
      });
  Run(test);
  EXPECT_EQ(1u, test.CountOp(Opcode::kStore));
  ASSERT_EQ(1u, test.CountOp(Opcode::kStorePair));
  EXPECT_EQ(8, GetStorePair(test)->offset);
}

TEST_F(StorePairReducerTest, PairAtBlockStart) {
  auto test = CreateFromGraph(
      base::VectorOf({kWordPtr, kWord64, RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        OpIndex base = Asm.template GetParameter<Any>(0);
        OpIndex value = Asm.template GetParameter<Any>(1);
        // The offset constant of this store is reused below, so the first
        // operation of the branch is a store.
        __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
        IF (Asm.template GetParameter<Word32>(2)) {
          __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
          __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 16);
        }
        __ Return(__ Word32Constant(0));
      });
  Run(test);
  EXPECT_EQ(1u, test.CountOp(Opcode::kStore));
  ASSERT_EQ(1u, test.CountOp(Opcode::kStorePair));
  EXPECT_EQ(8, GetStorePair(test)->offset);
}

TEST_F(StorePairReducerTest, NoPairAcrossNonPairableStore) {
  auto test = CreateFromGraph(
      base::VectorOf({kWordPtr, kWordPtr, kWord64}), [](auto& Asm) {
        OpIndex base = Asm.template GetParameter<Any>(0);
        OpIndex other_base = Asm.template GetParameter<Any>(1);
        OpIndex value = Asm.template GetParameter<Any>(2);
        __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
        __ Store(other_base, __ Word32Constant(0), kRaw,
                 MemoryRepresentation::Int8(), kNoWriteBarrier, 0);
        __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 16);
        __ Return(__ Word32Constant(0));
      });
  Run(test);
  EXPECT_EQ(0u, test.CountOp(Opcode::kStorePair));
  EXPECT_EQ(3u, test.CountOp(Opcode::kStore));
}

TEST_F(StorePairReducerTest, PairAcrossPureOperations) {
  auto test =
      CreateFromGraph(base::VectorOf({kWordPtr, kWord64}), [](auto& Asm) {
        OpIndex base = Asm.template GetParameter<Any>(0);
        V<Word64> value = Asm.template GetParameter<Word64>(1);
        __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
        __ Store(base, __ Word64Add(value, 1), kRaw, kInt64, kNoWriteBarrier,
                 16);
        __ Return(__ Word32Constant(0));
      });
  Run(test);
  EXPECT_EQ(0u, test.CountOp(Opcode::kStore));
  EXPECT_EQ(1u, test.CountOp(Opcode::kStorePair));
}

TEST_F(StorePairReducerTest, PairThroughUntaggedObject) {
  // Fields of a tagged object are paired through the untagged object, unless
  // a GC can happen between the tagging and the stores.
  for (bool allocate_after_tagging : {false, true}) {
    auto test = CreateFromGraph(
        base::VectorOf({kWordPtr, RegisterRepresentation::Word32()}),
        [&](auto& Asm) {
          V<WordPtr> untagged =
              Asm.Capture(Asm.template GetParameter<WordPtr>(0), "untagged");
          OpIndex value = Asm.template GetParameter<Any>(1);
          V<HeapObject> object = __ BitcastWordPtrToHeapObject(
              __ WordPtrAdd(untagged, kHeapObjectTag));
          V<Object> result = object;
          if (allocate_after_tagging) {
            auto allocation = __ template Allocate<HeapObject>(
                __ IntPtrConstant(16), AllocationType::kYoung, kTaggedAligned);
            result = __ FinishInitialization(std::move(allocation));
          }
          for (int32_t offset : {8, 12}) {
            __ Store(object, value, StoreOp::Kind::TaggedBase(),
                     MemoryRepresentation::Int32(), kNoWriteBarrier, offset);
          }
          __ Return(result);
        });
    Run(test);
    if (allocate_after_tagging) {
      EXPECT_EQ(0u, test.CountOp(Opcode::kStorePair));
      EXPECT_EQ(2u, test.CountOp(Opcode::kStore));
      continue;
    }
    EXPECT_EQ(0u, test.CountOp(Opcode::kStore));
    ASSERT_EQ(1u, test.CountOp(Opcode::kStorePair));
    const StorePairOp* pair = GetStorePair(test);
    EXPECT_TRUE(test.GetCapture("untagged").Is(pair->base()));
    EXPECT_EQ(8, pair->offset);
  }
}

TEST_F(StorePairReducerTest, TwoPairsThroughUntaggedObject) {
  auto test = CreateFromGraph(
      base::VectorOf({kWordPtr, RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        V<HeapObject> object = __ BitcastWordPtrToHeapObject(__ WordPtrAdd(
            Asm.template GetParameter<WordPtr>(0), kHeapObjectTag));
        for (int32_t offset : {0, 4, 8, 12}) {
          __ Store(object, Asm.template GetParameter<Any>(1),
                   StoreOp::Kind::TaggedBase(), MemoryRepresentation::Int32(),
                   kNoWriteBarrier, offset, true);
        }
        __ Return(object);
      });
  Run(test);
  EXPECT_EQ(0u, test.CountOp(Opcode::kStore));
  EXPECT_EQ(2u, test.CountOp(Opcode::kStorePair));
}

TEST_F(StorePairReducerTest, NoPairThroughUntaggedObjectOfOtherBlock) {
  auto test = CreateFromGraph(
      base::VectorOf({kWordPtr, RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        V<HeapObject> object = __ BitcastWordPtrToHeapObject(__ WordPtrAdd(
            Asm.template GetParameter<WordPtr>(0), kHeapObjectTag));
        V<Word32> value = Asm.template GetParameter<Word32>(1);
        IF (value) {
          for (int32_t offset : {8, 12}) {
            __ Store(object, value, StoreOp::Kind::TaggedBase(),
                     MemoryRepresentation::Int32(), kNoWriteBarrier, offset);
          }
        }
        __ Return(object);
      });
  Run(test);
  EXPECT_EQ(0u, test.CountOp(Opcode::kStorePair));
  EXPECT_EQ(2u, test.CountOp(Opcode::kStore));
}

TEST_F(StorePairReducerTest, NoPairOfTaggedFieldsWithoutUntaggedObject) {
  auto test = CreateFromGraph(
      base::VectorOf(
          {RegisterRepresentation::Tagged(), RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        for (int32_t offset : {8, 12}) {
          __ Store(Asm.template GetParameter<Any>(0),
                   Asm.template GetParameter<Any>(1),
                   StoreOp::Kind::TaggedBase(), MemoryRepresentation::Int32(),
                   kNoWriteBarrier, offset);
        }
        __ Return(__ Word32Constant(0));
      });
  Run(test);
  EXPECT_EQ(0u, test.CountOp(Opcode::kStorePair));
  EXPECT_EQ(2u, test.CountOp(Opcode::kStore));
}

TEST_F(StorePairReducerTest, NoPair) {
  enum class Case {
    kNotAdjacent,
    kDifferentBases,
    kDifferentSizes,
    kLoadInBetween,
    kImmutableLoadInBetween,
    kMemoryBarrierInBetween,
    kTrapping,
    kAtomic,
    kWriteBarrier,
    kFloat,
    kDynamicIndex,
  };
  for (Case test_case :
       {Case::kNotAdjacent, Case::kDifferentBases, Case::kDifferentSizes,
        Case::kLoadInBetween, Case::kImmutableLoadInBetween,
        Case::kMemoryBarrierInBetween, Case::kTrapping, Case::kAtomic,
        Case::kWriteBarrier, Case::kFloat, Case::kDynamicIndex}) {
    auto test = CreateFromGraph(
        base::VectorOf(
            {kWordPtr, kWordPtr, kWord64, RegisterRepresentation::Tagged()}),
        [&](auto& Asm) {
          OpIndex base = Asm.template GetParameter<Any>(0);
          OpIndex other_base = Asm.template GetParameter<Any>(1);
          OpIndex value = Asm.template GetParameter<Any>(2);
          OpIndex tagged = Asm.template GetParameter<Any>(3);
          OpIndex result = __ Word64Constant(uint64_t{0});
          switch (test_case) {
            case Case::kNotAdjacent:
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 24);
              break;
            case Case::kDifferentBases:
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
              __ Store(other_base, value, kRaw, kInt64, kNoWriteBarrier, 16);
              break;
            case Case::kDifferentSizes:
              __ Store(base, __ TruncateWord64ToWord32(V<Word64>::Cast(value)),
                       kRaw, MemoryRepresentation::Int32(), kNoWriteBarrier, 8);
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 16);
              break;
            case Case::kLoadInBetween:
              // The load could observe the first store.
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
              result = __ Load(base, LoadOp::Kind::RawAligned(), kInt64, 8);
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 16);
              break;
            case Case::kImmutableLoadInBetween:
              // The load must not see the object before the first store
              // initialized it.
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8, true);
              result = __ Load(base, LoadOp::Kind::RawAligned().Immutable(),
                               kInt64, 8);
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 16, true);
              break;
            case Case::kMemoryBarrierInBetween:
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
              __ MemoryBarrier(AtomicMemoryOrder::kSeqCst);
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 16);
              break;
            case Case::kTrapping:
              __ Store(base, value, kRaw, kInt64, kNoWriteBarrier, 8);
              __ Store(base, value, StoreOp::Kind::Trapping(), kInt64,
                       kNoWriteBarrier, 16);
              break;
            case Case::kAtomic:
              for (int32_t offset : {8, 16}) {
                __ Store(base, value, kRaw.Atomic(AtomicMemoryOrder::kSeqCst),
                         kInt64, kNoWriteBarrier, offset);
              }
              break;
            case Case::kWriteBarrier:
              __ Store(base, tagged, kRaw, MemoryRepresentation::AnyTagged(),
                       WriteBarrierKind::kFullWriteBarrier, 8);
              __ Store(base, tagged, kRaw, MemoryRepresentation::AnyTagged(),
                       kNoWriteBarrier, 8 + kTaggedSize);
              break;
            case Case::kFloat: {
              V<Float64> float_value = __ Float64Constant(1.5);
              __ Store(base, float_value, kRaw, MemoryRepresentation::Float64(),
                       kNoWriteBarrier, 8);
              __ Store(base, float_value, kRaw, MemoryRepresentation::Float64(),
                       kNoWriteBarrier, 16);
              break;
            }
            case Case::kDynamicIndex: {
              // Without the index these stores are paired through the untagged
              // object.
              V<HeapObject> object = __ BitcastWordPtrToHeapObject(
                  __ WordPtrAdd(V<WordPtr>::Cast(base), kHeapObjectTag));
              for (int32_t offset : {8, 16}) {
                __ Store(object, other_base, value, StoreOp::Kind::TaggedBase(),
                         kInt64, kNoWriteBarrier, offset);
              }
              break;
            }
          }
          __ Return(result);
        });
    Run(test);
    EXPECT_EQ(0u, test.CountOp(Opcode::kStorePair))
        << static_cast<int>(test_case);
    EXPECT_EQ(2u, test.CountOp(Opcode::kStore)) << static_cast<int>(test_case);
  }
}

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft
