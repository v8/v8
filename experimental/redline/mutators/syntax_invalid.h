// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_SYNTAX_INVALID_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_SYNTAX_INVALID_H_

#include "experimental/redline/mutators/mutator.h"

namespace redline {

// Inserts or mutates JavaScript source strings inside guarded dynamic parse
// calls to exercise parser error paths without failing the outer program.
class SyntaxInvalidMutator final : public Mutator {
 public:
  SyntaxInvalidMutator();
  ~SyntaxInvalidMutator() override = default;

  bool Mutate(Builder& builder, MutationContext& ctx) override;
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_SYNTAX_INVALID_H_
