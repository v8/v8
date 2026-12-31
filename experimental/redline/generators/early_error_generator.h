// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_EARLY_ERROR_GENERATOR_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_EARLY_ERROR_GENERATOR_H_

#include <vector>

#include "experimental/redline/fast/ast.h"

namespace redline {

class CodeGen;
struct GenContext;

// Parses many source strings that are almost valid. A small grammar writes
// each string. It has the correct structure and a few early errors. Each
// parse is in a try statement of its own, so the program itself is valid.
bool GenEarlyErrors(GenContext& ctx, CodeGen& cg,
                    std::vector<fast::Statement*>* out);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_EARLY_ERROR_GENERATOR_H_
