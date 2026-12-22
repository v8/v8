// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_STORE_PAIR_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_STORE_PAIR_REDUCER_H_

#include <algorithm>
#include <optional>
#include <utility>

#include "src/codegen/macro-assembler.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/index.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/utils/utils.h"

#if V8_TARGET_ARCH_ARM64

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

// Combines two stores of the same size to adjacent addresses into one
// StorePair.
//
// - The earlier store moves to the position of the later one.
// - stp cannot encode the offset of a tagged field. Such stores use the
//   untagged object as base instead.
//
// Must run after LoadStoreSimplificationReducer and in the last phase that
// reorders operations: an allocation must not move between the untagged object
// and the StorePair.
template <class Next>
class StorePairReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(StorePair)

  OpIndex REDUCE(Store)(OpIndex base, OptionalOpIndex index, OpIndex value,
                        StoreOp::Kind kind, MemoryRepresentation stored_rep,
                        WriteBarrierKind write_barrier, int32_t offset,
                        uint8_t element_size_log2,
                        bool maybe_initializing_or_transitioning,
                        TrustedPointerTag maybe_trusted_pointer_tag) {
    const LastStore previous = std::exchange(last_store_, {});
    LABEL_BLOCK(no_change) {
      return Next::ReduceStore(base, index, value, kind, stored_rep,
                               write_barrier, offset, element_size_log2,
                               maybe_initializing_or_transitioning,
                               maybe_trusted_pointer_tag);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    if (!CanBePaired(kind, stored_rep, write_barrier)) goto no_change;
    const std::optional<int64_t> displacement =
        TryGetDisplacement(index, offset, element_size_log2);
    if (!displacement.has_value()) goto no_change;

    const uint8_t size_log2 = stored_rep.SizeInBytesLog2();
    if (TryPairWithPrevious(previous, base, value, stored_rep, *displacement,
                            size_log2, maybe_initializing_or_transitioning)) {
      // A StorePair now covers this store and the previous one.
      return OpIndex::Invalid();
    }
    // Emit the store and record it as a candidate for the next pair.
    const OpIndex emitted = Next::ReduceStore(
        base, index, value, kind, stored_rep, write_barrier, offset,
        element_size_log2, maybe_initializing_or_transitioning,
        maybe_trusted_pointer_tag);
    DCHECK(emitted.valid());
    DCHECK(__ output_graph().Get(emitted).template Is<StoreOp>());
    last_store_ = {emitted, base, *displacement, size_log2};
    return emitted;
  }

 private:
  struct LastStore {
    OpIndex index = OpIndex::Invalid();
    OpIndex base = OpIndex::Invalid();
    int64_t displacement = 0;
    uint8_t size_log2 = 0;
  };

  bool TryPairWithPrevious(const LastStore& previous, OpIndex base,
                           OpIndex value, MemoryRepresentation stored_rep,
                           int64_t displacement, uint8_t size_log2,
                           bool maybe_initializing_or_transitioning) {
    if (!previous.index.valid() ||
        previous.index < __ current_block()->begin() ||
        previous.size_log2 != size_log2 || previous.base != base) {
      return false;
    }

    // The two stores must be adjacent, in either order.
    const int64_t lower = std::min(displacement, previous.displacement);
    if (std::max(displacement, previous.displacement) - lower !=
        int64_t{1} << size_log2) {
      return false;
    }

    // stp takes its offset as a multiple of the store size. The offset of a
    // tagged field is such a multiple only from the untagged object.
    V<WordPtr> pair_base;
    int32_t pair_offset;
    bool needs_untagged = false;
    if (internal::Assembler::IsImmLSPair(lower, size_log2)) {
      pair_base = V<WordPtr>::Cast(base);
      pair_offset = static_cast<int32_t>(lower);
    } else if (internal::Assembler::IsImmLSPair(lower + kHeapObjectTag,
                                                size_log2)) {
      needs_untagged = true;
      pair_offset = static_cast<int32_t>(lower + kHeapObjectTag);
    } else {
      return false;
    }

    if (!CanMoveStoreHere(previous.index)) return false;
    if (needs_untagged) {
      OptionalV<WordPtr> untagged = TryGetUntaggedObject(base, previous.index);
      if (!untagged.valid()) return false;
      pair_base = untagged.value();
    }

    const StoreOp& previous_op =
        __ output_graph().Get(previous.index).template Cast<StoreOp>();
    const bool previous_is_first = previous.displacement == lower;
    const OpIndex previous_value = previous_op.value();
    const MemoryRepresentation previous_rep = previous_op.stored_rep;
    const bool initializing_or_transitioning =
        maybe_initializing_or_transitioning ||
        previous_op.maybe_initializing_or_transitioning;
    // The earlier store is already in the output graph. Kill it in place;
    // instruction selection skips the DeadOp.
    __ output_graph().KillOperation(previous.index);
    if (previous_is_first) {
      __ StorePair(pair_base, previous_value, value, previous_rep, stored_rep,
                   pair_offset, initializing_or_transitioning);
    } else {
      __ StorePair(pair_base, value, previous_value, stored_rep, previous_rep,
                   pair_offset, initializing_or_transitioning);
    }
    return true;
  }

  static bool CanBePaired(StoreOp::Kind kind, MemoryRepresentation stored_rep,
                          WriteBarrierKind write_barrier) {
    // Guaranteed by LoadStoreSimplificationReducer and StoreOp::Validate.
    DCHECK(!kind.tagged_base);
    DCHECK(!kind.maybe_unaligned);
    if (kind.with_trap_handler || kind.is_atomic()) return false;
    if (write_barrier != WriteBarrierKind::kNoWriteBarrier) return false;
    if (!StorePairOp::IsSupportedRepresentation(stored_rep)) return false;
    // With this flag instruction selection emits a write barrier for tagged
    // stores.
    return !V8_UNLIKELY(v8_flags.enable_unconditional_write_barriers) ||
           !stored_rep.IsCompressibleTagged();
  }

  // Returns the constant distance of a store from its base.
  std::optional<int64_t> TryGetDisplacement(OptionalOpIndex index,
                                            int32_t offset,
                                            uint8_t element_size_log2) {
    // LoadStoreSimplificationReducer moved the offset into the index.
    DCHECK(index.valid());
    DCHECK_EQ(offset, 0);
    DCHECK_EQ(element_size_log2, 0);
    int64_t constant;
    if (!__ matcher().MatchSignedIntegralConstant(index.value(), &constant) ||
        !is_int32(constant)) {
      return {};
    }
    return constant;
  }

  // Returns true if the store at {previous_index} (in the current block) can
  // move to the current position: no operation in between has an effect that
  // must stay ordered with a store.
  bool CanMoveStoreHere(OpIndex previous_index) {
    // The effects of any store, including initializing ones.
    constexpr OpEffects kStoreEffects =
        OpEffects().CanWriteMemory().CanDependOnChecks().CanDoRawHeapAccess();
    constexpr uint32_t kMaxIdDistance = 16;
    const Graph& graph = __ output_graph();
    DCHECK_GE(previous_index, __ current_block()->begin());
    DCHECK_LT(previous_index, graph.EndIndex());
    if (graph.EndIndex().id() - previous_index.id() > kMaxIdDistance) {
      return false;
    }
    for (const Operation& op :
         graph.operations(graph.NextIndex(previous_index), graph.EndIndex())) {
      if (CannotSwapOperations(kStoreEffects, op.Effects())) return false;
    }
    return true;
  }

  // At this point, AllocateOp has been lowered to a subgraph (doing either
  // bump-pointer style allocation or calling a builtin) returning x, at the end
  // of which a x+kHeapObjectTag is added to tag the result; this function
  // removes the kHeapObjectTag and makes sure that there are no GC in between x
  // and the first store (previous_index), which could invalidate the raw
  // pointer.
  OptionalV<WordPtr> TryGetUntaggedObject(OpIndex base,
                                          OpIndex previous_index) {
    const Graph& graph = __ output_graph();
    // Skip bitcasts between the tagged object and its address.
    auto is_pointer_sized = [](RegisterRepresentation rep) {
      return rep == RegisterRepresentation::Tagged() ||
             rep == RegisterRepresentation::WordPtr();
    };
    OpIndex tagged = base;
    while (const TaggedBitcastOp* bitcast =
               graph.Get(tagged).template TryCast<TaggedBitcastOp>()) {
      if (!is_pointer_sized(bitcast->from) || !is_pointer_sized(bitcast->to)) {
        break;
      }
      tagged = bitcast->input();
    }
    V<WordPtr> untagged, tag;
    intptr_t tag_value;
    if (!__ matcher().MatchWordAdd(tagged, &untagged, &tag,
                                   WordRepresentation::WordPtr()) ||
        !__ matcher().MatchIntegralWordPtrConstant(tag, &tag_value) ||
        tag_value != kHeapObjectTag) {
      return {};
    }
    if (tagged < __ current_block()->begin()) return {};
    DCHECK_LT(tagged, previous_index);
    constexpr uint32_t kMaxIdDistance = 64;
    if (previous_index.id() - tagged.id() > kMaxIdDistance) return {};
    // CanMoveStoreHere stops at allocations, so there is none behind
    // {previous_index}.
    for (const Operation& op :
         graph.operations(graph.NextIndex(tagged), previous_index)) {
      if (op.Effects().can_allocate) return {};
    }
    return untagged;
  }

  LastStore last_store_;
};

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_TARGET_ARCH_ARM64

#endif  // V8_COMPILER_TURBOSHAFT_STORE_PAIR_REDUCER_H_
