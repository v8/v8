// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-graph-mutator.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <set>
#include <unordered_set>
#include <vector>

#include "src/base/logging.h"
#include "src/flags/flags.h"
#include "src/maglev/maglev-basic-block.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-graph.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-node-cloning.h"
#include "src/maglev/maglev-node-type.h"
#include "src/maglev/maglev-range.h"
#include "src/objects/smi.h"
#include "src/utils/utils.h"

#if defined(V8_REDLINE)
#include "experimental/redline/d8/cov.h"  // nogncheck
#elif defined(V8_FUZZILLI)
#include "src/fuzzilli/cov.h"
#endif

namespace v8::internal::maglev {
namespace {

// Deterministic pseudo-random generator (splitmix64), seeded from the config so
// that a graph mutation can always be reproduced from the seed.
class MutationRandom {
 public:
  explicit MutationRandom(uint64_t seed) : state_(seed) {}

  uint64_t Next() {
    uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }

  int Below(int bound) {
    DCHECK_GT(bound, 0);
    return static_cast<int>(Next() % static_cast<uint64_t>(bound));
  }

  template <typename T>
  const T& Pick(const std::vector<T>& items) {
    DCHECK(!items.empty());
    return items[Below(static_cast<int>(items.size()))];
  }

 private:
  uint64_t state_;
};

struct NodeEntry {
  Node* node;
  BasicBlock* block;
  int index;
};

struct ValueEntry {
  ValueNode* value;
  BasicBlock* block;  // nullptr for value nodes not attached to a block.
  int index;          // -1 for phis.
};

struct GraphContents {
  BasicBlock* entry_block = nullptr;
  std::vector<NodeEntry> nodes;
  std::vector<ValueEntry> values;
};

ValueRepresentation ReprOf(ValueNode* value) {
  return value->value_representation();
}

// Collects all live blocks' nodes and value nodes, plus ownerless value nodes
// (typically constants) that are only referenced as inputs.
void CollectGraph(Graph* graph, GraphContents* contents) {
  const auto& blocks = graph->blocks();
  if (!blocks.empty()) {
    contents->entry_block = blocks[0];
  }

  std::unordered_set<const NodeBase*> seen_values;
  auto add_value = [&](ValueNode* value, BasicBlock* block, int index) {
    if (value == nullptr) return;
    if (!seen_values.insert(value).second) return;
    contents->values.push_back({value, block, index});
  };

  for (BasicBlock* block : blocks) {
    if (block == nullptr || block->is_dead()) continue;
    if (block->has_phi()) {
      for (Phi* phi : *block->phis()) {
        add_value(phi, block, -1);
      }
    }
    int index = 0;
    for (Node* node : block->nodes()) {
      if (node == nullptr) {
        ++index;
        continue;
      }
      contents->nodes.push_back({node, block, index});
      if (ValueNode* value = node->TryCast<ValueNode>()) {
        add_value(value, block, index);
      }
      ++index;
    }
  }

  // Value nodes used as inputs but not defined in any block (constants and
  // similar ownerless nodes).
  for (BasicBlock* block : blocks) {
    if (block == nullptr || block->is_dead()) continue;
    if (block->has_phi()) {
      for (Phi* phi : *block->phis()) {
        for (int i = 0; i < phi->input_count(); ++i) {
          add_value(phi->input_node(i), nullptr, -1);
        }
      }
    }
    for (Node* node : block->nodes()) {
      if (node == nullptr) continue;
      for (int i = 0; i < node->input_count(); ++i) {
        add_value(node->input_node(i), nullptr, -1);
      }
    }
    if (ControlNode* control = block->control_node()) {
      for (int i = 0; i < control->input_count(); ++i) {
        add_value(control->input_node(i), nullptr, -1);
      }
    }
  }
}

// True if {candidate} can safely be used as an input by the node at
// {consumer_index} in {consumer_block}: it is a constant, defined earlier in
// the same block, a phi of the same block, or defined in the entry block.
bool IsAvailableBefore(const GraphContents& contents,
                       const ValueEntry& candidate, BasicBlock* consumer_block,
                       int consumer_index) {
  if (candidate.block == nullptr) {
    return IsConstantNode(candidate.value->opcode());
  }
  if (candidate.block == consumer_block) {
    return candidate.index < 0 || candidate.index < consumer_index;
  }
  return candidate.block == contents.entry_block;
}

// Iterates all normal nodes and control nodes of live blocks (not phis).
template <typename Func>
void ForEachNodeAndControl(Graph* graph, Func func) {
  for (BasicBlock* block : graph->blocks()) {
    if (block == nullptr || block->is_dead()) continue;
    for (Node* node : block->nodes()) {
      if (node != nullptr) func(node);
    }
    if (ControlNode* control = block->control_node()) {
      func(control);
    }
  }
}

int CountNonPhiUses(Graph* graph, NodeBase* target) {
  int count = 0;
  ForEachNodeAndControl(graph, [&](NodeBase* node) {
    if (node == target) return;
    for (int i = 0; i < node->input_count(); ++i) {
      if (node->input_node(i) == target) ++count;
    }
  });
  return count;
}

// Strict mutation mode: only apply rewires/conversions whose static type and
// range preconditions are proven by the graph builder. This keeps the mutator
// from introducing invalid Unsafe* conversions or rewiring control/bounds/
// loop-sensitive inputs; crashes from strict mode are stronger candidates for
// valid-IR bugs.
bool StrictMutationEnabled(bool config_strict) {
  // The runtime intrinsic enables strict validation in its config. The flag
  // remains supported for direct/legacy callers.
  return config_strict || v8_flags.strict_maglev_graph_mutation;
}

constexpr int kMaxMutationAttempts = 16;
constexpr int kMaxCandidateAttempts = 16;

bool IsStrictRewireForbidden(Opcode opcode) {
  const char* name = OpcodeToString(opcode);
  for (const char* part : {
           "Check", "Overflow", "Bounds", "Branch", "Jump", "Switch",
           "Return", "Deopt", "Element", "Load", "Store", "Phi", "Call",
           "Allocation", "Transition", "Grow",
       }) {
    if (std::strstr(name, part) != nullptr) return true;
  }
  return false;
}

bool StrictSameOrNarrowerType(ValueNode* current, ValueNode* candidate,
                              compiler::JSHeapBroker* broker) {
  NodeType current_type = current->GetStaticType(broker);
  NodeType candidate_type = candidate->GetStaticType(broker);
  if (current_type == NodeType::kNone || candidate_type == NodeType::kNone ||
      current_type == NodeType::kUnknown ||
      candidate_type == NodeType::kUnknown) {
    return false;
  }
  return NodeTypeIs(candidate_type, current_type);
}

bool StrictRewireSafe(Node* consumer, ValueNode* current, ValueNode* candidate,
                      compiler::JSHeapBroker* broker, bool strict) {
  if (!strict) return true;
  if (IsStrictRewireForbidden(consumer->opcode())) return false;
  if (IsStrictRewireForbidden(candidate->opcode())) return false;
  return StrictSameOrNarrowerType(current, candidate, broker);
}

bool StrictSwapSafe(ValueNode* a, ValueNode* b,
                    compiler::JSHeapBroker* broker, bool strict) {
  if (!strict) return true;
  return StrictSameOrNarrowerType(a, b, broker) &&
         StrictSameOrNarrowerType(b, a, broker);
}

bool StrictDuplicateSafe(ValueNode* value, bool strict) {
  if (!strict) return true;
  return !IsStrictRewireForbidden(value->opcode());
}

enum class ConversionKind {
  kSafe,
  kFloat64ToInt32,
  kHoleyFloat64ToInt32,
  kInt32ToUint32,
  kUint32ToInt32,
  kSmiTag,
  kSmiUntag,
  kNumberToFloat64,
};

bool StrictConversionSafe(const ConversionKind kind, ValueNode* producer,
                          compiler::JSHeapBroker* broker, bool strict) {
  if (!strict) return true;
  NodeType type = producer->GetStaticType(broker);
  Range range = producer->GetStaticRange();
  switch (kind) {
    case ConversionKind::kSafe:
      return true;
    case ConversionKind::kFloat64ToInt32:
    case ConversionKind::kHoleyFloat64ToInt32:
      return NodeTypeIs(type, NodeType::kNumber) &&
             Range::Int32().contains(range);
    case ConversionKind::kInt32ToUint32:
      return NodeTypeIs(type, NodeType::kNumber) &&
             Range::Uint32().contains(range);
    case ConversionKind::kUint32ToInt32:
      return NodeTypeIs(type, NodeType::kNumber) &&
             Range::Int32().contains(range);
    case ConversionKind::kSmiTag:
      return NodeTypeIs(type, NodeType::kNumber) &&
             Range::Smi().contains(range);
    case ConversionKind::kSmiUntag:
      return NodeTypeIs(type, NodeType::kSmi);
    case ConversionKind::kNumberToFloat64:
      return NodeTypeIs(type, NodeType::kNumber);
  }
  return false;
}

bool MutateInputRewire(Graph* graph, MutationRandom* rng,
                       Opcode* applied_opcode, bool strict) {
  GraphContents contents;
  CollectGraph(graph, &contents);

  std::vector<NodeEntry> candidates;
  for (const NodeEntry& entry : contents.nodes) {
    Node* node = entry.node;
    if (node->input_count() == 0) continue;
    if (node->Is<Identity>()) continue;
    if (!node->properties().is_pure()) continue;
    candidates.push_back(entry);
  }
  if (candidates.empty()) return false;

  for (int attempt = 0; attempt < kMaxCandidateAttempts; ++attempt) {
    const NodeEntry& entry = rng->Pick(candidates);
    Node* node = entry.node;
    int slot = rng->Below(node->input_count());
    ValueNode* current = node->input_node(slot);
    if (current == nullptr) continue;
    ValueRepresentation current_repr = ReprOf(current);
    if (current_repr == ValueRepresentation::kNone) continue;

    std::vector<ValueEntry> replacements;
    for (const ValueEntry& value : contents.values) {
      if (value.value == node || value.value == current) continue;
      ValueRepresentation value_repr = ReprOf(value.value);
      if (value_repr == ValueRepresentation::kNone) continue;
      if (!ValueRepresentationIs(value_repr, current_repr)) continue;
      if (!IsAvailableBefore(contents, value, entry.block, entry.index)) {
        continue;
      }
      if (!StrictRewireSafe(node, current, value.value, graph->broker(),
                            strict)) {
        continue;
      }
      replacements.push_back(value);
    }
    if (replacements.empty()) continue;

    const ValueEntry& replacement = rng->Pick(replacements);
    node->change_input(slot, replacement.value);
    *applied_opcode = node->opcode();
    return true;
  }
  return false;
}

bool MutateCommutativeSwap(Graph* graph, MutationRandom* rng,
                           Opcode* applied_opcode, bool strict) {
  GraphContents contents;
  CollectGraph(graph, &contents);

  std::vector<NodeEntry> candidates;
  for (const NodeEntry& entry : contents.nodes) {
    Node* node = entry.node;
    if (node->input_count() != 2) continue;
    if (!IsCommutativeNode(node->opcode())) continue;
    candidates.push_back(entry);
  }
  if (candidates.empty()) return false;

  for (int attempt = 0; attempt < kMaxCandidateAttempts; ++attempt) {
    Node* node = rng->Pick(candidates).node;
    ValueNode* a = node->input_node(0);
    ValueNode* b = node->input_node(1);
    if (a == nullptr || b == nullptr || a == b) continue;
    if (!StrictSwapSafe(a, b, graph->broker(), strict)) continue;
    node->change_input(0, b);
    node->change_input(1, a);
    *applied_opcode = node->opcode();
    return true;
  }
  return false;
}

bool MutateDuplicateAndRewire(Graph* graph, MutationRandom* rng,
                              Opcode* applied_opcode, bool strict) {
  GraphContents contents;
  CollectGraph(graph, &contents);

  std::vector<NodeEntry> candidates;
  for (const NodeEntry& entry : contents.nodes) {
    Node* node = entry.node;
    if (node->Is<Identity>()) continue;
    ValueNode* value = node->TryCast<ValueNode>();
    if (value == nullptr) continue;
    if (!value->properties().is_pure()) continue;
    if (value->properties().can_deopt() || value->properties().can_throw()) {
      continue;
    }
    if (!NodeCloner::CanClone(value)) continue;
    if (!StrictDuplicateSafe(value, strict)) continue;
    candidates.push_back(entry);
  }
  if (candidates.empty()) return false;

  for (int attempt = 0; attempt < kMaxCandidateAttempts; ++attempt) {
    const NodeEntry& entry = rng->Pick(candidates);
    ValueNode* src = entry.node->Cast<ValueNode>();
    if (CountNonPhiUses(graph, src) == 0) continue;

    BasicBlock* block = entry.block;
    size_t old_size = block->nodes().size();
    NodeCloner cloner(graph);
    cloner.CloneNodeInto(src, block);
    if (block->nodes().size() != old_size + 1) {
      // CloneNodeInto does not append a node for every src; skip this one.
      continue;
    }
    Node* clone_node = block->nodes().back();
    DCHECK_NE(clone_node, src);
    ValueNode* clone_value = clone_node->Cast<ValueNode>();

    // Place the clone before the earliest use of src in the same block, so it
    // dominates all rewired uses in this block. Uses in dominated blocks are
    // already dominated by the block containing src.
    int insert_index = static_cast<int>(block->nodes().size()) - 1;
    for (int i = 0; i < static_cast<int>(block->nodes().size()) - 1; ++i) {
      Node* node = block->nodes()[i];
      if (node == nullptr) continue;
      bool uses_src = false;
      for (int j = 0; j < node->input_count(); ++j) {
        if (node->input_node(j) == src) {
          uses_src = true;
          break;
        }
      }
      if (uses_src) {
        insert_index = i;
        break;
      }
    }
    block->nodes().pop_back();
    block->nodes().insert(block->nodes().begin() + insert_index, 1, clone_node);

    // Rewire non-phi uses of src to the clone. Phi inputs are not touched
    // because their value is defined by the predecessor, not by this block.
    ForEachNodeAndControl(graph, [&](NodeBase* node) {
      if (node == src || node == clone_node) return;
      for (int i = 0; i < node->input_count(); ++i) {
        if (node->input_node(i) == src) {
          node->change_input(i, clone_value);
        }
      }
    });

    graph->increment_total_nodes();
    *applied_opcode = clone_node->opcode();
    return true;
  }
  return false;
}

template <typename NodeT>
ValueNode* CreateConversion(Zone* zone, ValueNode* input) {
  return NodeBase::New<NodeT>(zone, {input});
}

struct ConversionEntry {
  ValueRepresentation input;
  ValueRepresentation output;
  ConversionKind kind;
  ValueNode* (*create)(Zone*, ValueNode*);
};

// A subset of the pure, single-input conversions (see CONVERSION_NODE_LIST in
// maglev-ir.h). Checked conversions need deopt frames and are not used here.
const ConversionEntry kConversionEntries[] = {
    {ValueRepresentation::kInt32, ValueRepresentation::kFloat64,
     ConversionKind::kSafe, CreateConversion<ChangeInt32ToFloat64>},
    {ValueRepresentation::kInt32, ValueRepresentation::kHoleyFloat64,
     ConversionKind::kSafe, CreateConversion<ChangeInt32ToHoleyFloat64>},
    {ValueRepresentation::kUint32, ValueRepresentation::kFloat64,
     ConversionKind::kSafe, CreateConversion<ChangeUint32ToFloat64>},
    {ValueRepresentation::kUint32, ValueRepresentation::kHoleyFloat64,
     ConversionKind::kSafe, CreateConversion<ChangeUint32ToHoleyFloat64>},
    {ValueRepresentation::kFloat64, ValueRepresentation::kHoleyFloat64,
     ConversionKind::kSafe, CreateConversion<ChangeFloat64ToHoleyFloat64>},
    {ValueRepresentation::kFloat64, ValueRepresentation::kInt32,
     ConversionKind::kFloat64ToInt32,
     CreateConversion<UnsafeFloat64ToInt32>},
    {ValueRepresentation::kHoleyFloat64, ValueRepresentation::kInt32,
     ConversionKind::kHoleyFloat64ToInt32,
     CreateConversion<UnsafeHoleyFloat64ToInt32>},
    {ValueRepresentation::kInt32, ValueRepresentation::kUint32,
     ConversionKind::kInt32ToUint32,
     CreateConversion<UnsafeInt32ToUint32>},
    {ValueRepresentation::kUint32, ValueRepresentation::kInt32,
     ConversionKind::kUint32ToInt32,
     CreateConversion<UnsafeUint32ToInt32>},
    {ValueRepresentation::kInt32, ValueRepresentation::kTaggedSigned,
     ConversionKind::kSmiTag, CreateConversion<UnsafeSmiTagInt32>},
    {ValueRepresentation::kFloat64, ValueRepresentation::kTaggedSigned,
     ConversionKind::kSmiTag, CreateConversion<UnsafeSmiTagFloat64>},
    {ValueRepresentation::kHoleyFloat64, ValueRepresentation::kTaggedSigned,
     ConversionKind::kSmiTag, CreateConversion<UnsafeSmiTagHoleyFloat64>},
    {ValueRepresentation::kUint32, ValueRepresentation::kTaggedSigned,
     ConversionKind::kSmiTag, CreateConversion<UnsafeSmiTagUint32>},
    {ValueRepresentation::kAnyTagged, ValueRepresentation::kInt32,
     ConversionKind::kSmiUntag, CreateConversion<UnsafeSmiUntag>},
    {ValueRepresentation::kAnyTagged, ValueRepresentation::kFloat64,
     ConversionKind::kNumberToFloat64,
     CreateConversion<UnsafeNumberToFloat64>},
};

struct SlotCandidate {
  const NodeEntry* entry;
  int slot;
};

bool MutateInsertConversion(Graph* graph, MutationRandom* rng,
                            Opcode* applied_opcode, bool strict) {
  GraphContents contents;
  CollectGraph(graph, &contents);

  std::vector<SlotCandidate> slot_candidates;
  for (const NodeEntry& entry : contents.nodes) {
    Node* node = entry.node;
    if (node->Is<Identity>()) continue;
    if (node->input_count() == 0) continue;
    if (!node->properties().is_pure()) continue;
    for (int slot = 0; slot < node->input_count(); ++slot) {
      ValueNode* current = node->input_node(slot);
      if (current == nullptr) continue;
      ValueRepresentation current_repr = ReprOf(current);
      if (current_repr == ValueRepresentation::kNone) continue;
      for (const ConversionEntry& conversion : kConversionEntries) {
        if (ValueRepresentationIs(conversion.output, current_repr)) {
          slot_candidates.push_back({&entry, slot});
          break;
        }
      }
    }
  }
  if (slot_candidates.empty()) return false;

  for (int attempt = 0; attempt < kMaxCandidateAttempts; ++attempt) {
    const SlotCandidate& slot_candidate = rng->Pick(slot_candidates);
    const NodeEntry& consumer_entry = *slot_candidate.entry;
    Node* consumer = consumer_entry.node;
    int slot = slot_candidate.slot;
    ValueNode* current = consumer->input_node(slot);
    if (current == nullptr) continue;
    ValueRepresentation current_repr = ReprOf(current);
    if (current_repr == ValueRepresentation::kNone) continue;

    std::vector<const ConversionEntry*> conversions;
    for (const ConversionEntry& conversion : kConversionEntries) {
      if (ValueRepresentationIs(conversion.output, current_repr)) {
        conversions.push_back(&conversion);
      }
    }
    if (conversions.empty()) continue;
    const ConversionEntry* conversion = rng->Pick(conversions);

    std::vector<ValueEntry> producers;
    for (const ValueEntry& value : contents.values) {
      if (value.value == consumer) continue;
      ValueRepresentation producer_repr = ReprOf(value.value);
      if (producer_repr == ValueRepresentation::kNone) continue;
      if (!ValueRepresentationIs(producer_repr, conversion->input)) continue;
      if (!IsAvailableBefore(contents, value, consumer_entry.block,
                             consumer_entry.index)) {
        continue;
      }
      if (!StrictConversionSafe(conversion->kind, value.value,
                                graph->broker(), strict)) {
        continue;
      }
      producers.push_back(value);
    }
    if (producers.empty()) continue;

    const ValueEntry& producer = rng->Pick(producers);
    ValueNode* conversion_node =
        conversion->create(graph->zone(), producer.value);
    if (conversion_node == nullptr) continue;

    conversion_node->set_owner(consumer_entry.block);
    if (graph->has_graph_labeller()) {
      graph->graph_labeller()->RegisterNode(conversion_node);
    }
    graph->increment_total_nodes();
    consumer_entry.block->nodes().insert(
        consumer_entry.block->nodes().begin() + consumer_entry.index, 1,
        conversion_node);
    consumer->change_input(slot, conversion_node);

    *applied_opcode = conversion_node->opcode();
    return true;
  }
  return false;
}

bool ApplyOperator(Graph* graph, MaglevGraphMutationOperator op,
                   MutationRandom* rng, Opcode* applied_opcode, bool strict) {
  switch (op) {
    case MaglevGraphMutationOperator::kInputRewire:
      return MutateInputRewire(graph, rng, applied_opcode, strict);
    case MaglevGraphMutationOperator::kCommutativeSwap:
      return MutateCommutativeSwap(graph, rng, applied_opcode, strict);
    case MaglevGraphMutationOperator::kDuplicateAndRewire:
      return MutateDuplicateAndRewire(graph, rng, applied_opcode, strict);
    case MaglevGraphMutationOperator::kInsertConversion:
      return MutateInsertConversion(graph, rng, applied_opcode, strict);
  }
  return false;
}

constexpr MaglevGraphMutationOperator kOperators[] = {
    MaglevGraphMutationOperator::kInputRewire,
    MaglevGraphMutationOperator::kCommutativeSwap,
    MaglevGraphMutationOperator::kDuplicateAndRewire,
    MaglevGraphMutationOperator::kInsertConversion,
};

#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
uint32_t MutationCoverageHash(uint32_t operator_bit, Opcode opcode) {
  uint32_t hash = operator_bit * 2654435761u;
  hash ^= static_cast<uint32_t>(opcode) * 2246822519u;
  hash ^= hash >> 15;
  return hash;
}
#endif  // V8_FUZZILLI || V8_REDLINE

}  // namespace

MaglevGraphMutator::MaglevGraphMutator(Graph* graph,
                                       const MaglevGraphMutationConfig& config)
    : graph_(graph), config_(config) {}

void MaglevGraphMutator::Run() {
  DCHECK_NOT_NULL(graph_);
  if (graph_->num_blocks() == 0) return;

  uint32_t operator_mask =
      config_.operator_mask & kAllMaglevGraphMutationOperators;
  if (operator_mask == 0) return;

  uint32_t mutation_count = config_.mutation_count;
  if (mutation_count == 0) mutation_count = 1;
  if (mutation_count > 4) mutation_count = 4;

  MutationRandom rng(config_.seed);
  const bool strict = StrictMutationEnabled(config_.strict);
#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
  std::set<uint32_t> mutation_coverage_hashes;
#endif

  for (uint32_t i = 0; i < mutation_count; ++i) {
    bool applied = false;
    // Invalid candidates are rejected before mutation; keep sampling other
    // candidates/operators until a valid mutation is found or we give up.
    for (int attempt = 0; attempt < kMaxMutationAttempts && !applied;
         ++attempt) {
      std::vector<MaglevGraphMutationOperator> enabled_operators;
      for (MaglevGraphMutationOperator op : kOperators) {
        if (operator_mask & static_cast<uint32_t>(op)) {
          enabled_operators.push_back(op);
        }
      }
      if (enabled_operators.empty()) break;

      MaglevGraphMutationOperator op = rng.Pick(enabled_operators);
      Opcode applied_opcode = Opcode::kDeadValue;
      if (ApplyOperator(graph_, op, &rng, &applied_opcode, strict)) {
        applied = true;
#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
        mutation_coverage_hashes.insert(
            MutationCoverageHash(static_cast<uint32_t>(op), applied_opcode));
#endif
        if (v8_flags.trace_maglev_graph_mutation) {
          PrintF("[maglev-graph-mutation] operator %u, opcode %d\n",
                 static_cast<uint32_t>(op), static_cast<int>(applied_opcode));
        }
      }
    }
    if (!applied) break;
  }

#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
  if (!mutation_coverage_hashes.empty()) {
    cov_add_optimized_code_coverage_edges(mutation_coverage_hashes);
  }
#endif
}

}  // namespace v8::internal::maglev
