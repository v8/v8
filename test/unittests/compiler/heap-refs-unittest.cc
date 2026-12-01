// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/heap-refs.h"

#include <optional>

#include "src/base/platform/platform.h"
#include "src/codegen/compiler.h"
#include "src/codegen/optimized-compilation-info.h"
#include "src/codegen/tick-counter.h"
#include "src/compiler/common-operator.h"
#include "src/compiler/compilation-dependencies.h"
#include "src/compiler/constant-folding-reducer.h"
#include "src/compiler/graph-reducer.h"
#include "src/compiler/js-graph.h"
#include "src/compiler/js-heap-broker.h"
#include "src/compiler/js-operator.h"
#include "src/compiler/machine-operator.h"
#include "src/compiler/node-matchers.h"
#include "src/compiler/node-properties.h"
#include "src/compiler/simplified-operator.h"
#include "src/compiler/turbofan-graph.h"
#include "src/compiler/turbofan-types.h"
#include "src/heap/heap-inl.h"
#include "src/heap/local-heap-inl.h"
#include "src/heap/parked-scope.h"
#include "src/objects/cell-inl.h"
#include "src/objects/contexts-inl.h"
#include "src/objects/feedback-cell-inl.h"
#include "src/objects/feedback-vector-inl.h"
#include "src/objects/field-index-inl.h"
#include "src/objects/js-objects-inl.h"
#include "src/objects/templates-inl.h"
#include "test/unittests/heap/heap-utils.h"

namespace v8::internal::compiler {

using HeapRefsTest = TestWithHeapInternalsAndContext;

namespace {

class ConstantDataPropertyReader final : public v8::base::Thread {
 public:
  ConstantDataPropertyReader(Isolate* isolate, JSHeapBroker* broker,
                             OptimizedCompilationInfo* info,
                             CompilationDependencies* dependencies,
                             JSObjectRef holder, FieldIndex field_index)
      : v8::base::Thread(Options("ConstantDataPropertyReader")),
        isolate_(isolate),
        broker_(broker),
        info_(info),
        dependencies_(dependencies),
        holder_(holder),
        field_index_(field_index) {}

  void Run() override {
    LocalIsolate local_isolate(isolate_, ThreadKind::kBackground);
    broker_->AttachLocalIsolate(info_, &local_isolate);
    {
      UnparkedScope unparked_scope(local_isolate.heap());
      CurrentHeapBrokerScope current_broker(broker_);
      result_ = holder_.GetOwnFastConstantDataProperty(
          broker_, Representation::HeapObject(), field_index_, dependencies_);
    }
    broker_->DetachLocalIsolate(info_);
  }

  OptionalObjectRef result() const { return result_; }

 private:
  Isolate* const isolate_;
  JSHeapBroker* const broker_;
  OptimizedCompilationInfo* const info_;
  CompilationDependencies* const dependencies_;
  const JSObjectRef holder_;
  const FieldIndex field_index_;
  OptionalObjectRef result_;
};

}  // namespace

// A background thread must not introspect a field value that is still a
// pending allocation: its map word may not be initialized yet.
TEST_F(HeapRefsTest, GetOwnFastConstantDataPropertyOfPendingAllocation) {
  Isolate* isolate = i_isolate();
  HandleScope handle_scope(isolate);
  Zone zone(isolate->allocator(), ZONE_NAME);

  DirectHandle<JSObject> holder = Cast<JSObject>(RunJS("({p: {}})"));
  FieldIndex field_index =
      FieldIndex::ForDescriptor(holder->map(), InternalIndex(0));
  CHECK(field_index.is_inobject());

  OptimizedCompilationInfo info("test", &zone, CodeKind::TURBOFAN_JS);
  JSHeapBroker broker(isolate, &zone);
  JSHeapBrokerScopeForTesting broker_scope(&broker, isolate, &zone);
  CurrentHeapBrokerScope current_broker(&broker);
  CompilationDependencies dependencies(&broker, &zone);

  std::optional<JSObjectRef> holder_ref;
  {
    CompilationHandleScope compilation_scope(isolate, &info);
    heap()->PublishMainThreadPendingAllocations();
    broker.InitializeAndStartSerializing(isolate->native_context());
    holder_ref = MakeRef(&broker, *holder);
    broker.StopSerializing();
  }
  heap()->PublishMainThreadPendingAllocations();

  // Store an allocated but not yet initialized object into the field.
  AlwaysAllocateScopeForTesting always_allocate(heap());
  const int size = FixedArray::SizeFor(0);
  Tagged<HeapObject> pending =
      AllocateRawForTest(size, AllocationType::kYoung).ToObjectChecked();
  CHECK(heap()->IsPendingAllocation(pending));
  memset(reinterpret_cast<void*>(pending.address()), 0xcc, size);
  Tagged<Object> old_value =
      TaggedField<Object>::Relaxed_Load(*holder, field_index.offset());
  TaggedField<Object>::Relaxed_Store(*holder, field_index.offset(), pending);

  ConstantDataPropertyReader reader(isolate, &broker, &info, &dependencies,
                                    *holder_ref, field_index);
  CHECK(reader.Start());
  reader.Join();
  EXPECT_FALSE(reader.result().has_value());

  TaggedField<Object>::Relaxed_Store(*holder, field_index.offset(), old_value);
  heap()->CreateFillerObjectAt(pending.address(), size);
}

namespace {

class TypeAssigningDecorator final : public GraphDecorator {
 public:
  explicit TypeAssigningDecorator(Type type) : type_(type) {}
  void Decorate(Node* node) override { NodeProperties::SetType(node, type_); }

 private:
  Type type_;
};

}  // namespace

// Never-serialized HeapObjectRefs must cache their InstanceType in ObjectData
// so a concurrent map mutation cannot cause Is*(), GetHeapObjectType(), or
// JSGraph::ConstantNoHole() to reclassify or unbox them as HeapNumbers or
// Oddballs.
TEST_F(HeapRefsTest, NeverSerializedRefCachesInstanceType) {
  Isolate* isolate = i_isolate();
  HandleScope handle_scope(isolate);
  Zone zone(isolate->allocator(), ZONE_NAME);

  DirectHandle<JSFunction> fn = Cast<JSFunction>(
      RunJS("(function() { let x = 1; x = 2; let f = () => x; f(); return f; "
            "})()"));
  IsCompiledScope is_compiled_scope(fn->shared()->is_compiled_scope(isolate));
  JSFunction::EnsureFeedbackVector(isolate, fn, &is_compiled_scope);

  DirectHandle<Context> fn_context(fn->context(), isolate);
  DirectHandle<ContextCell> context_cell =
      isolate->factory()->NewContextCell(isolate->factory()->undefined_value());
  DirectHandle<FeedbackCell> feedback_cell(fn->raw_feedback_cell(), isolate);
  DirectHandle<FeedbackVector> feedback_vector(fn->feedback_vector(), isolate);
  DirectHandle<FunctionTemplateInfo> fti =
      isolate->factory()->NewFunctionTemplateInfo(0, false);
  DirectHandle<Cell> cell = isolate->factory()->NewCell();

  // Create a fresh old-space non-internalized one-byte SeqString so
  // InternalizeString internalizes it in place.
  DirectHandle<String> non_internalized =
      isolate->factory()->NewStringFromAsciiChecked("heap_refs_test_str!",
                                                    AllocationType::kOld);
  CHECK(!IsInternalizedString(*non_internalized));

  OptimizedCompilationInfo info("test", &zone, CodeKind::TURBOFAN_JS);
  JSHeapBroker broker(isolate, &zone);
  JSHeapBrokerScopeForTesting broker_scope(&broker, isolate, &zone);
  CurrentHeapBrokerScope current_broker(&broker);

  CompilationHandleScope compilation_scope(isolate, &info);
  heap()->PublishMainThreadPendingAllocations();
  broker.InitializeAndStartSerializing(isolate->native_context());

  ContextRef context_ref = MakeRef(&broker, *fn_context);
  ContextCellRef context_cell_ref = MakeRef(&broker, *context_cell);
  FeedbackCellRef feedback_cell_ref = MakeRef(&broker, *feedback_cell);
  FeedbackVectorRef feedback_vector_ref = MakeRef(&broker, *feedback_vector);
  FunctionTemplateInfoRef fti_ref = MakeRef(&broker, *fti);
  CellRef cell_ref = MakeRef(&broker, *cell);
  StringRef string_ref = MakeRef<String>(&broker, *non_internalized);
  ObjectRef hole_ref =
      MakeRef<Object>(&broker, *isolate->factory()->the_hole_value());

  broker.StopSerializing();

  EXPECT_TRUE(hole_ref.IsAnyHole());
  EXPECT_EQ(HoleType::kGeneric, hole_ref.HoleType());

  TFGraph graph(&zone);
  CommonOperatorBuilder common(&zone);
  JSOperatorBuilder javascript(&zone);
  SimplifiedOperatorBuilder simplified(&zone);
  MachineOperatorBuilder machine(&zone);
  JSGraph jsgraph(isolate, &graph, &common, &javascript, &simplified, &machine);

  DirectHandle<Map> heap_number_map = isolate->factory()->heap_number_map();
  DirectHandle<Map> undefined_map = isolate->factory()->undefined_map();
  DirectHandle<Map> hole_map = isolate->factory()->hole_map();

  // Disable/finalize concurrent marking while temporarily mutating live
  // object maps.
  ManualGCScope manual_gc_scope(isolate);

  auto check_map_mutation_resilience = [&](HeapObjectRef ref,
                                           InstanceType expected_type,
                                           bool (ObjectRef::*is_expected)()
                                               const) {
    DirectHandle<HeapObject> obj = ref.object();
    DirectHandle<Map> orig_map(obj->map(), isolate);

    // Mutate map to HeapNumberMap.
    obj->set_map_after_allocation(isolate, *heap_number_map,
                                  SKIP_WRITE_BARRIER);
    EXPECT_FALSE(ref.IsHeapNumber());
    EXPECT_TRUE((ref.*is_expected)());
    EXPECT_EQ(expected_type, ref.GetHeapObjectType(&broker).instance_type());
    EXPECT_EQ(std::optional<bool>(true), ref.TryGetBooleanValue(&broker));
    EXPECT_TRUE(ref.OddballToNumber(&broker).IsNothing());
    Node* constant = jsgraph.ConstantNoHole(ObjectRef(ref), &broker);
    EXPECT_EQ(IrOpcode::kHeapConstant, constant->opcode());
    if (constant->opcode() == IrOpcode::kHeapConstant) {
      EXPECT_EQ(*obj, *HeapObjectMatcher(constant).ResolvedValue());
    }

    // Mutate map to UndefinedMap.
    obj->set_map_after_allocation(isolate, *undefined_map, SKIP_WRITE_BARRIER);
    EXPECT_EQ(OddballType::kNone,
              ref.GetHeapObjectType(&broker).oddball_type());
    EXPECT_EQ(expected_type, ref.GetHeapObjectType(&broker).instance_type());
    EXPECT_EQ(std::optional<bool>(true), ref.TryGetBooleanValue(&broker));
    EXPECT_TRUE(ref.OddballToNumber(&broker).IsNothing());
    Node* constant2 = jsgraph.ConstantNoHole(ObjectRef(ref), &broker);
    EXPECT_EQ(IrOpcode::kHeapConstant, constant2->opcode());
    if (constant2->opcode() == IrOpcode::kHeapConstant) {
      EXPECT_EQ(*obj, *HeapObjectMatcher(constant2).ResolvedValue());
    }

    // Mutate map to HoleMap.
    obj->set_map_after_allocation(isolate, *hole_map, SKIP_WRITE_BARRIER);
    EXPECT_FALSE(ref.IsAnyHole());
    EXPECT_EQ(HoleType::kNone, ref.HoleType());

    obj->set_map_after_allocation(isolate, *orig_map);
  };

  check_map_mutation_resilience(context_ref, FUNCTION_CONTEXT_TYPE,
                                &ObjectRef::IsContext);
  check_map_mutation_resilience(context_cell_ref, CONTEXT_CELL_TYPE,
                                &ObjectRef::IsContextCell);
  check_map_mutation_resilience(feedback_cell_ref, FEEDBACK_CELL_TYPE,
                                &ObjectRef::IsFeedbackCell);
  check_map_mutation_resilience(feedback_vector_ref, FEEDBACK_VECTOR_TYPE,
                                &ObjectRef::IsFeedbackVector);
  check_map_mutation_resilience(fti_ref, FUNCTION_TEMPLATE_INFO_TYPE,
                                &ObjectRef::IsFunctionTemplateInfo);
  check_map_mutation_resilience(cell_ref, CELL_TYPE, &ObjectRef::IsCell);

  // ConstantFoldingReducer::TryGetConstant on a HeapConstantType(ContextRef)
  // must emit a HeapConstant even if the object's map is mutated to
  // HeapNumberMap.
  {
    Node* start = graph.NewNode(common.Start(0));
    graph.SetStart(start);
    Type const_ctx_type = Type::Constant(&broker, context_ref, &zone);
    Node* const_ctx = jsgraph.HeapConstantNoHole(context_ref.object());
    NodeProperties::SetType(const_ctx, const_ctx_type);
    Node* phi = graph.NewNode(common.Phi(MachineRepresentation::kTagged, 2),
                              const_ctx, const_ctx, start);
    NodeProperties::SetType(phi, const_ctx_type);

    TypeAssigningDecorator type_decorator(const_ctx_type);
    graph.AddDecorator(&type_decorator);
    TickCounter tick_counter;
    GraphReducer reducer(&zone, &graph, &tick_counter, &broker);
    DirectHandle<Map> orig_map(fn_context->map(), isolate);
    fn_context->set_map_after_allocation(isolate, *heap_number_map,
                                         SKIP_WRITE_BARRIER);
    ConstantFoldingReducer constant_folding(&reducer, &jsgraph, &broker);
    Reduction r = constant_folding.Reduce(phi);
    fn_context->set_map_after_allocation(isolate, *orig_map);
    graph.RemoveDecorator(&type_decorator);

    ASSERT_TRUE(r.Changed());
    EXPECT_EQ(IrOpcode::kHeapConstant, r.replacement()->opcode());
  }

  // Legitimate in-place String -> InternalizedString transition must be
  // observed monotonically by IsInternalizedString() and GetHeapObjectType(),
  // while preventing reclassification to non-String types like HeapNumber.
  {
    EXPECT_TRUE(string_ref.IsString());
    EXPECT_FALSE(string_ref.IsInternalizedString());

    DirectHandle<String> internalized =
        isolate->factory()->InternalizeString(non_internalized);
    EXPECT_EQ(*non_internalized, *internalized);
    EXPECT_TRUE(string_ref.IsString());
    EXPECT_TRUE(string_ref.IsInternalizedString());
    EXPECT_EQ(INTERNALIZED_ONE_BYTE_STRING_TYPE,
              string_ref.GetHeapObjectType(&broker).instance_type());

    DirectHandle<Map> orig_map(non_internalized->map(), isolate);
    non_internalized->set_map_after_allocation(isolate, *heap_number_map,
                                               SKIP_WRITE_BARRIER);
    EXPECT_TRUE(string_ref.IsString());
    EXPECT_TRUE(string_ref.IsInternalizedString());
    EXPECT_FALSE(string_ref.IsHeapNumber());
    EXPECT_EQ(INTERNALIZED_ONE_BYTE_STRING_TYPE,
              string_ref.GetHeapObjectType(&broker).instance_type());
    non_internalized->set_map_after_allocation(isolate, *orig_map);
  }
}

}  // namespace v8::internal::compiler
