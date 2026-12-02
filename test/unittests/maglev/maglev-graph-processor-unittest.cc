// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifdef V8_ENABLE_MAGLEV

#include "src/maglev/maglev-graph-processor.h"

#include <vector>

#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-graph-builder.h"
#include "src/maglev/maglev-graph-optimizer.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-reducer-inl.h"
#include "test/common/flag-utils.h"
#include "test/unittests/maglev/maglev-test.h"

namespace v8 {
namespace internal {
namespace maglev {

class MaglevGraphProcessorTest : public TestWithNativeContextAndZone {
 public:
  template <typename Function>
  void RunSubgraphTest(Function&& body) {
    i::v8_flags.allow_natives_syntax.Set(true);
    HandleScope scope(isolate());
    const char* script = R"(
      function f(a) { return a; }
      %PrepareFunctionForOptimization(f);
      f(1);
      (f)
    )";
    Handle<JSFunction> function = RunJS<JSFunction>(script);
    auto info =
        MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
    Graph* graph = Graph::New(info.get());
    compiler::CurrentHeapBrokerScope current_broker(info->broker());
    PersistentHandlesScope persistent_scope(isolate());
    MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                     info->toplevel_compilation_unit(), graph);
    ASSERT_TRUE(graph_builder.Build());

    ReachableExceptionHandlerTracker tracker(graph);
    RecomputeKnownNodeAspectsProcessor kna_processor(graph, tracker);
    MaglevGraphOptimizer optimizer(graph, kna_processor);
    MaglevReducer<MaglevGraphOptimizer> reducer(
        &optimizer, graph, info->toplevel_compilation_unit());

    ASSERT_FALSE(graph->blocks().empty());
    BasicBlock* block = graph->blocks()[0];
    reducer.set_current_block(block);
    reducer.set_known_node_aspects(KnownNodeAspects::New(graph->kna_pool()));

    body(reducer, block);

    persistent_scope.Detach();
  }

  struct AliasTestContext {
    Graph* graph;
    compiler::JSHeapBroker* broker;
    MaglevReducer<MaglevGraphOptimizer>& reducer;
    BasicBlock* entry_block;
    MergePointInterpreterFrameState* non_loop_merge;
    LoopMergePointInterpreterFrameState* loop_merge;
    BasicBlock* int_block;
    ValueNode* int_node;
    ValueNode* ctx;
    ValueNode* obj;
  };

  template <typename Function>
  void RunAliasTest(Function&& body) {
    i::v8_flags.allow_natives_syntax.Set(true);
    HandleScope scope(isolate());
    const char* script = R"(
      function f(a) {
        let x = 1;
        if (a) { x = 2; }
        for (let i = 0; i < a; i++) {}
        return x + (a & 7);
      }
      %PrepareFunctionForOptimization(f);
      f(0);
      f(1);
      f(2);
      (f)
    )";
    Handle<JSFunction> function = RunJS<JSFunction>(script);
    auto info =
        MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
    Graph* graph = Graph::New(info.get());
    compiler::CurrentHeapBrokerScope current_broker(info->broker());
    PersistentHandlesScope persistent_scope(isolate());
    MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                     info->toplevel_compilation_unit(), graph);
    ASSERT_TRUE(graph_builder.Build());

    ReachableExceptionHandlerTracker tracker(graph);
    RecomputeKnownNodeAspectsProcessor kna_processor(graph, tracker);
    MaglevGraphOptimizer optimizer(graph, kna_processor);
    MaglevReducer<MaglevGraphOptimizer> reducer(
        &optimizer, graph, info->toplevel_compilation_unit());

    [&]() {
      BasicBlock* entry_block = graph->blocks()[0];
      MergePointInterpreterFrameState* non_loop_merge = nullptr;
      LoopMergePointInterpreterFrameState* loop_merge = nullptr;
      BasicBlock* int_block = nullptr;
      ValueNode* int_node = nullptr;
      for (BasicBlock* block : graph->blocks()) {
        if (block->has_state()) {
          if (block->is_loop()) {
            loop_merge = block->state()->AsLoopHeader();
          } else if (!block->is_exception_handler_block()) {
            non_loop_merge = block->state();
          }
        }
        if (!block->is_dead()) {
          for (Node* node : block->nodes()) {
            if (auto* bitwise_and = node->TryCast<Int32BitwiseAnd>()) {
              int_node = bitwise_and;
              int_block = block;
            }
          }
        }
      }
      ASSERT_NE(non_loop_merge, nullptr);
      ASSERT_NE(loop_merge, nullptr);
      ASSERT_NE(int_node, nullptr);
      ASSERT_NE(int_block, nullptr);
      ASSERT_FALSE(graph->parameters().empty());

      reducer.set_current_block(entry_block);
      reducer.set_known_node_aspects(KnownNodeAspects::New(graph->kna_pool()));
      ValueNode* ctx = reducer.AddNewNodeNoInputConversion<InitialValue>(
          {}, interpreter::Register::current_context(), NodeType::kContext);
      ValueNode* obj = graph->parameters().front();

      AliasTestContext test_ctx{
          graph,      info->broker(), reducer,  entry_block, non_loop_merge,
          loop_merge, int_block,      int_node, ctx,         obj};
      body(test_ctx);
      reducer.FlushNodesToBlock();
    }();
    persistent_scope.Detach();
  }
};

namespace {

struct EventRecorder {
  std::vector<std::string> log;
};

class FirstBackwardProcessor {
 public:
  explicit FirstBackwardProcessor(EventRecorder* recorder)
      : recorder_(recorder) {}

  void PreProcessGraph(Graph* graph) {
    recorder_->log.push_back("First::PreProcessGraph");
  }
  void PostProcessGraph(Graph* graph) {
    recorder_->log.push_back("First::PostProcessGraph");
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("First::PreProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("First::PostProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  template <typename NodeT>
  ProcessResult Process(NodeT* node) {
    recorder_->log.push_back("First::Process");
    return ProcessResult::kContinue;
  }

 private:
  EventRecorder* recorder_;
};

class SecondBackwardProcessor {
 public:
  explicit SecondBackwardProcessor(EventRecorder* recorder)
      : recorder_(recorder) {}

  void PreProcessGraph(Graph* graph) {
    recorder_->log.push_back("Second::PreProcessGraph");
  }
  void PostProcessGraph(Graph* graph) {
    recorder_->log.push_back("Second::PostProcessGraph");
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("Second::PreProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("Second::PostProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  template <typename NodeT>
  ProcessResult Process(NodeT* node) {
    recorder_->log.push_back("Second::Process");
    return ProcessResult::kContinue;
  }

 private:
  EventRecorder* recorder_;
};

}  // namespace

TEST_F(MaglevGraphProcessorTest, GraphBackwardMultiProcessorOrder) {
  i::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  const char* script = R"(
    function f(a, b) { return a + b; }
    %PrepareFunctionForOptimization(f);
    f(1, 2);
    (f)
  )";
  Handle<JSFunction> function = RunJS<JSFunction>(script);
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  PersistentHandlesScope persistent_scope(isolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  ASSERT_TRUE(graph_builder.Build());

  EventRecorder recorder;
  GraphBackwardMultiProcessor<FirstBackwardProcessor, SecondBackwardProcessor>
      processor(FirstBackwardProcessor{&recorder},
                SecondBackwardProcessor{&recorder});
  processor.ProcessGraph(graph);

  ASSERT_FALSE(recorder.log.empty());
  // PreProcessGraph should run First then Second.
  EXPECT_EQ(recorder.log[0], "First::PreProcessGraph");
  EXPECT_EQ(recorder.log[1], "Second::PreProcessGraph");
  // PostProcessGraph should run Second then First (reverse order).
  EXPECT_EQ(recorder.log[recorder.log.size() - 2], "Second::PostProcessGraph");
  persistent_scope.Detach();
}

TEST_F(MaglevGraphProcessorTest, LoopHeaderAvailableExpressions) {
  RunSubgraphTest([&](MaglevReducer<MaglevGraphOptimizer>& reducer,
                      BasicBlock* block) {
    ValueNode* object = reducer.GetRootConstant(RootIndex::kUndefinedValue);
    auto* load =
        reducer.AddNewNodeNoInputConversion<LoadDataViewByteLength>({object});
    ValueNode* value = reducer.GetFloat64Constant(1.0);
    auto* pure =
        reducer.AddNewNodeNoInputConversion<Float64Add>({value, value});
    std::array<ValueNode*, 1> load_inputs{object};
    std::array<ValueNode*, 2> pure_inputs{value, value};
    KnownNodeAspects::Ptr backedge =
        KnownNodeAspects::New(reducer.graph()->kna_pool());
    for (bool loop_has_effects : {false, true}) {
      for (bool stale : {false, true}) {
        KnownNodeAspects::Ptr forward =
            KnownNodeAspects::New(reducer.graph()->kna_pool());
        forward->AddExpression(1, load);
        forward->AddExpression(2, pure);
        if (stale) forward->increment_effect_epoch();
        forward->MergeForLoop(*backedge, zone(), nullptr, loop_has_effects);
        EXPECT_EQ(
            !loop_has_effects && !stale ? load : nullptr,
            forward->FindExpression<LoadDataViewByteLength>(1, load_inputs));
        EXPECT_EQ(pure, forward->FindExpression<Float64Add>(2, pure_inputs));
      }
    }
    reducer.FlushNodesToBlock();
  });
}

TEST_F(MaglevGraphProcessorTest, SubgraphBufferStashingNodesFromBefore) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        reducer.SetNewNodePosition(BasicBlockPosition::End());
        (void)reducer.AddNewNode<Float64Constant>({}, 1.0);

        size_t original_nodes_size = block->nodes().size();

        {
          // Top-level Subgraph directly instantiated in C++. Stashes buffered
          // nodes.
          Subgraph<MaglevGraphOptimizer> top_sg(&reducer, 0);
          EXPECT_EQ(original_nodes_size, block->nodes().size());

          {
            // Nested Subgraph directly instantiated in C++.
            Subgraph<MaglevGraphOptimizer> nested_sg(&reducer, 0);
          }
        }

        // Destruction of empty top-level Subgraph leaves block->nodes()
        // unmutated.
        EXPECT_EQ(original_nodes_size, block->nodes().size());

        reducer.FlushNodesToBlock();
      });
}

TEST_F(MaglevGraphProcessorTest, SubgraphBufferStashingNestedParentAndChild) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        {
          Subgraph<MaglevGraphOptimizer> parent_sg(&reducer, 0);
          (void)reducer.AddNewNode<Float64Constant>({}, 2.0);

          {
            Subgraph<MaglevGraphOptimizer> child_sg(&reducer, 0);
            (void)reducer.AddNewNode<Float64Constant>({}, 3.0);
          }
        }

        // Non-empty subgraphs recorded pending splices cleanly.
        EXPECT_TRUE(reducer.HasPendingSplice());

        reducer.FlushNodesToBlock();
      });
}

TEST_F(MaglevGraphProcessorTest, SubgraphEmptyTopLevelWithNestedNonEmpty) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        // Emit node before top_sg.
        (void)reducer.AddNewNode<Float64Constant>({}, 1.0);
        size_t original_nodes_size = block->nodes().size();

        {
          Subgraph<MaglevGraphOptimizer> top_sg(&reducer, 0);

          {
            Subgraph<MaglevGraphOptimizer> child_sg(&reducer, 0);
            (void)reducer.AddNewNode<Float64Constant>({}, 4.0);
          }
        }

        // Destruction of top_sg restored outer node buffer and flushed it
        // during splice creation.
        EXPECT_EQ(original_nodes_size + 1, block->nodes().size());
        EXPECT_TRUE(reducer.HasPendingSplice());

        reducer.FlushNodesToBlock();
      });
}

TEST_F(MaglevGraphProcessorTest, SubgraphAbruptExit) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        {
          Subgraph<MaglevGraphOptimizer> sg(&reducer, 0);
          (void)reducer.AddNewNode<Float64Constant>({}, 5.0);
          // Abrupt exit path (e.g. Throw/Deopt) flushes nodes before setting
          // current_block to null.
          reducer.FlushNodesToBlock();
          reducer.set_current_block(nullptr);
        }

        // Destructor of abrupt exit subgraph completes cleanly.
        EXPECT_EQ(block, reducer.current_block());
      });
}

TEST_F(MaglevGraphProcessorTest, KnownNodeAspectsPropertyAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    auto* load_elem =
        t.reducer.AddNewNodeNoInputConversion<LoadFixedArrayElement>(
            {t.obj, t.int_node}, LoadType::kUnknown);
    ValueNode* val1 = t.reducer.GetSmiConstant(1);

    Phi* phi_obj =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_obj->set_input(0, t.obj);
    ASSERT_TRUE(phi_obj->IsAlias());

    Phi* phi_index =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(1));
    phi_index->set_input(0, t.int_node);
    ASSERT_TRUE(phi_index->IsAlias());

    KnownNodeAspects::Ptr kna = KnownNodeAspects::New(t.graph->kna_pool());
    kna->RecordLoadedProperty(PropertyConstness::kMutable,
                              PropertyKey::Elements(), phi_obj, val1);
    EXPECT_EQ(kna->TryFindLoadedProperty(t.obj, PropertyKey::Elements()), val1);
    EXPECT_EQ(kna->TryFindLoadedProperty(phi_obj, PropertyKey::Elements()),
              val1);

    kna->RecordTaggedKeyedProperty(phi_obj, t.int_node, load_elem);
    EXPECT_EQ(kna->TryFindTaggedKeyedProperty(t.obj, phi_index), load_elem);

    Phi* loop_obj =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(2));
    loop_obj->set_input(0, t.obj);
    ASSERT_FALSE(loop_obj->IsAlias());

    kna->RecordLoadedProperty(PropertyConstness::kMutable,
                              PropertyKey::TypedArrayLength(), loop_obj, val1);
    t.loop_merge->clear_is_loop();
    ASSERT_TRUE(loop_obj->IsAlias());

    kna->UnwrapAliasesInKeys();
    EXPECT_EQ(
        kna->TryFindLoadedProperty(t.obj, PropertyKey::TypedArrayLength()),
        val1);
  });
}

TEST_F(MaglevGraphProcessorTest, KnownNodeAspectsContextAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    ValueNode* val1 = t.reducer.GetSmiConstant(1);
    ValueNode* val2 = t.reducer.GetSmiConstant(2);

    Phi* phi_ctx =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_ctx->set_input(0, t.ctx);
    ASSERT_TRUE(phi_ctx->IsAlias());

    KnownNodeAspects::Ptr kna = KnownNodeAspects::New(t.graph->kna_pool());
    kna->RecordContextSlotStore(t.graph, phi_ctx, 8, val1, kMaybeAssigned);
    EXPECT_NE(kna->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::kAlways);
    EXPECT_EQ(kna->TryGetContextCachedValue(t.ctx, 8, kMaybeAssigned), val1);
    EXPECT_EQ(kna->TryGetContextCachedValue(phi_ctx, 8, kMaybeAssigned), val1);
    kna->UpdateMayHaveAliasingContexts(t.broker, isolate()->AsLocalIsolate(),
                                       phi_ctx);
    EXPECT_NE(kna->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::kAlways);

    Phi* loop_ctx =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(1));
    loop_ctx->set_input(0, t.ctx);
    ASSERT_FALSE(loop_ctx->IsAlias());

    KnownNodeAspects::Ptr kna_dead = KnownNodeAspects::New(t.graph->kna_pool());
    kna_dead->RecordContextSlotStore(t.graph, loop_ctx, 12, val1,
                                     kMaybeAssigned);
    kna_dead->RecordContextSlotStore(t.graph, loop_ctx, 16, val1,
                                     kMaybeAssigned);

    t.loop_merge->clear_is_loop();
    ASSERT_TRUE(loop_ctx->IsAlias());

    LoopEffects loop_effects(0, zone());
    loop_effects.context_slot_written.insert({t.ctx, 16});
    KnownNodeAspects::Ptr header_kna = kna_dead->CloneForLoopHeader(
        /*optimistic_initial_state=*/true, &loop_effects);
    header_kna->UnwrapAliasesInKeys();
    EXPECT_EQ(header_kna->TryGetContextCachedValue(t.ctx, 16, kMaybeAssigned),
              nullptr);

    kna_dead->RecordContextSlotStore(t.graph, loop_ctx, 12, val2,
                                     kMaybeAssigned);
    EXPECT_EQ(kna_dead->TryGetContextCachedValue(t.ctx, 12, kMaybeAssigned),
              val2);
    kna_dead->UnwrapAliasesInKeys();
    // Stale `loop_ctx` was cleared to nullptr, so colliding with `val2` drops
    // the entry deterministically regardless of pointer order.
    EXPECT_EQ(kna_dead->TryGetContextCachedValue(t.ctx, 12, kMaybeAssigned),
              nullptr);
  });
}

TEST_F(MaglevGraphProcessorTest, AlternativeNodesAndCseAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    ValueNode* val1 = t.reducer.GetSmiConstant(1);
    ValueNode* val2 = t.reducer.GetSmiConstant(2);

    Phi* phi_obj =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_obj->set_input(0, t.obj);
    ASSERT_TRUE(phi_obj->IsAlias());

    NodeInfo::AlternativeNodes alts_lhs;
    NodeInfo::AlternativeNodes alts_rhs;
    alts_lhs.set_tagged(phi_obj);
    alts_rhs.set_tagged(t.obj);
    alts_lhs.MergeWith(alts_rhs);
    EXPECT_EQ(alts_lhs.tagged(), t.obj);

    NodeInfo::AlternativeNodes alts_mismatch_lhs;
    NodeInfo::AlternativeNodes alts_mismatch_rhs;
    alts_mismatch_lhs.set_tagged(val1);
    alts_mismatch_rhs.set_tagged(val2);
    alts_mismatch_lhs.MergeWith(alts_mismatch_rhs);
    EXPECT_EQ(alts_mismatch_lhs.tagged(), nullptr);

    FlagScope<bool> cse_scope(&v8_flags.maglev_cse, true);
    auto* eq1 =
        t.reducer.AddNewNodeNoInputConversion<TaggedEqual>({t.obj, val1});
    auto* eq2 =
        t.reducer.AddNewNodeNoInputConversion<TaggedEqual>({phi_obj, val1});
    EXPECT_EQ(eq1, eq2);
  });
}

TEST_F(MaglevGraphProcessorTest, NodeRangesAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    NodeRanges ranges(t.graph);
    ranges.ProcessGraph();

    Phi* phi_int =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_int->set_input(0, t.int_node);
    ASSERT_TRUE(phi_int->IsAlias());

    Range int_range = ranges.Get(t.int_block, t.int_node);
    EXPECT_EQ(int_range, Range(0, 7));
    EXPECT_EQ(ranges.Get(t.int_block, phi_int), int_range);

    Phi* phi_obj =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(1));
    phi_obj->set_input(0, t.obj);
    ASSERT_TRUE(phi_obj->IsAlias());

    ranges.AddLessEqualConstraint(t.int_block, t.int_node, t.obj);
    EXPECT_TRUE(ranges.IsLessEqualConstraint(t.int_block, phi_int, phi_obj));

    Phi* loop_int =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(2));
    loop_int->set_input(0, t.int_node);
    ASSERT_FALSE(loop_int->IsAlias());
    ranges.AddLessEqualConstraint(t.entry_block, loop_int, t.obj);
    t.loop_merge->clear_is_loop();
    ASSERT_TRUE(loop_int->IsAlias());
    EXPECT_TRUE(ranges.IsLessEqualConstraint(t.entry_block, t.int_node, t.obj));
  });
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_ENABLE_MAGLEV
