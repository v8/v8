// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_GRAPH_MUTATION_H_
#define V8_MAGLEV_MAGLEV_GRAPH_MUTATION_H_

#include <cstdint>

namespace v8::internal::maglev {

// Configuration for the fuzzing-only in-memory Maglev graph mutator. Set by
// the %OptimizeMaglevOnNextCallWithGraphMutation runtime function.
struct MaglevGraphMutationConfig {
  uint64_t seed = 0;
  // Bitmask of enabled mutation operators (see MaglevGraphMutationOperator).
  uint32_t operator_mask = 0;
  uint32_t mutation_count = 1;
  // Validate each candidate mutation before applying it (static type/range
  // compatibility and structural restrictions). Invalid candidates are
  // discarded and another mutation is sampled.
  bool strict = false;
};

enum class MaglevGraphMutationOperator : uint32_t {
  kInputRewire = 1 << 0,
  kCommutativeSwap = 1 << 1,
  kDuplicateAndRewire = 1 << 2,
  kInsertConversion = 1 << 3,
};

constexpr uint32_t kAllMaglevGraphMutationOperators =
    static_cast<uint32_t>(MaglevGraphMutationOperator::kInputRewire) |
    static_cast<uint32_t>(MaglevGraphMutationOperator::kCommutativeSwap) |
    static_cast<uint32_t>(MaglevGraphMutationOperator::kDuplicateAndRewire) |
    static_cast<uint32_t>(MaglevGraphMutationOperator::kInsertConversion);

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_GRAPH_MUTATION_H_
