// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WIDE_BYTECODE_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WIDE_BYTECODE_H_

#include "experimental/redline/mutators/mutator.h"

namespace redline {

// Wraps a function body or statement slice inside a dynamic function.
// Pads locals, constant-pool entries, or context slots past 256 (`Wide`) or
// 65536 (`ExtraWide`) to reach scaled Ignition handlers.
class WideBytecodeWrapperMutator final : public Mutator {
 public:
  WideBytecodeWrapperMutator();
  ~WideBytecodeWrapperMutator() override = default;

  bool Mutate(Builder& builder, MutationContext& ctx) override;
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WIDE_BYTECODE_H_
