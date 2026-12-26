// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Generator for WebAssembly GC modules with subtype hierarchies, optional
// custom descriptors, loops, and narrowing reference branches.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_WASM_GC_TYPE_FLOW_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_WASM_GC_TYPE_FLOW_H_

#include <cstdint>
#include <vector>

#include "experimental/redline/core/random.h"
#include "experimental/redline/generators/codegen.h"

namespace redline {

// Builds one random valid WebAssembly GC module wire buffer.
std::vector<uint8_t> BuildRandomWasmGcTypeFlowModule(Random& rng);

// Generates one WebAssembly GC module inside a `WasmBytesLiteral` node and
// emits a guarded JavaScript harness that calls and tiers up its exports.
bool GenWasmGcTypeFlow(GenContext& ctx, CodeGen& cg,
                       std::vector<fast::Statement*>* out);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_WASM_GC_TYPE_FLOW_H_
