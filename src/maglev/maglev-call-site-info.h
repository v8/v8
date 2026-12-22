// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_CALL_SITE_INFO_H_
#define V8_MAGLEV_MAGLEV_CALL_SITE_INFO_H_

#include "src/base/logging.h"
#include "src/base/vector.h"
#include "src/compiler/heap-refs.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-known-node-aspects.h"
#include "src/zone/zone-containers.h"

namespace v8::internal::maglev {

struct InliningTreeDebugInfo;
struct LoopEffects;
class MaglevGraphBuilder;

struct CatchBlockDetails {
  BasicBlockRef* ref = nullptr;
  MaglevGraphBuilder* handler_builder = nullptr;
  bool exception_handler_was_used = false;
  bool block_already_exists = false;
  int deopt_frame_distance = 0;
};

struct MaglevCallerDetails {
  base::Vector<ValueNode*> arguments;
  DeoptFrame* deopt_frame;
  KnownNodeAspects::Ptr known_node_aspects;
  LoopEffects* loop_effects;
  ZoneUnorderedMap<KnownNodeAspects::LoadedContextSlotsKey, Node*>
      unobserved_context_slot_stores;
  CatchBlockDetails catch_block;
  int loop_depth;
  int peeled_iteration_count;
  bool is_eager_inline;
  bool is_small_function;
  float call_frequency;
  InliningTreeDebugInfo* parent_inlining_tree_debug_info;

  void UnwrapArguments() {
    for (ValueNode*& arg : arguments) {
      arg = arg->Unwrap();
    }
  }

  void CheckArgumentsAreUnwrapped() const {
#ifdef DEBUG
    for (ValueNode* arg : arguments) {
      DCHECK(!arg->is_conversion() && !arg->Is<Identity>());
    }
#endif
  }
};

struct MaglevCallSiteInfo {
  MaglevCallerDetails caller_details;
  CallKnownJSFunction* generic_call_node;
  compiler::FeedbackCellRef feedback_cell;
  float score;
  int bytecode_length;
};

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_CALL_SITE_INFO_H_
