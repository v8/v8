// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_SANDBOX_GENERATORS_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_SANDBOX_GENERATORS_H_

#include <vector>

#include "experimental/redline/core/builder.h"
#include "experimental/redline/fast/ast.h"

namespace redline {

class CodeGen;
struct GenContext;

// Returns true when `variable` can refer to a writable heap object at a slot
// whose `arguments` availability matches `has_arguments`.
bool IsSandboxTargetVariable(const Variable& variable, bool has_arguments);

// Generates `try`-guarded `Sandbox` memory API calls in `out`. Follows the
// traversal and mutation shapes of Fuzzilli `V8SandboxProfile`.
bool GenSandboxCorrupt(GenContext& ctx, CodeGen& cg,
                       std::vector<fast::Statement*>* out);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_SANDBOX_GENERATORS_H_
