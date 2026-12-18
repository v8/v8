// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_GRAPH_MUTATOR_H_
#define V8_MAGLEV_MAGLEV_GRAPH_MUTATOR_H_

#include "src/maglev/maglev-graph-mutation.h"

namespace v8::internal::maglev {

class Graph;

// Applies a small number of seeded, structurally conservative mutations to a
// freshly built Maglev graph. Used by the fuzzing-only
// %OptimizeMaglevOnNextCallWithGraphMutation runtime function.
class MaglevGraphMutator {
 public:
  MaglevGraphMutator(Graph* graph, const MaglevGraphMutationConfig& config);

  void Run();

 private:
  Graph* graph_;
  const MaglevGraphMutationConfig& config_;
};

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_GRAPH_MUTATOR_H_
