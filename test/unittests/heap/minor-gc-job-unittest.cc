// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/minor-gc-job.h"

#include <memory>
#include <vector>

#include "include/libplatform/libplatform.h"
#include "include/v8-metrics.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/heap/heap.h"
#include "src/init/v8.h"
#include "test/unittests/heap/heap-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8::internal {

namespace {

class MinorGCJobMetricsRecorder final : public v8::metrics::Recorder {
 public:
  void AddMainThreadEvent(const v8::metrics::GarbageCollectionYoungCycle& event,
                          ContextId context_id) override {
    young_cycle_reasons_.push_back(event.reason);
  }

  const std::vector<int>& young_cycle_reasons() const {
    return young_cycle_reasons_;
  }

 private:
  std::vector<int> young_cycle_reasons_;
};

}  // namespace

using MinorGCJobTest = TestWithHeapInternals;

TEST_F(MinorGCJobTest, TaskReportsTaskGCReason) {
  if (v8_flags.single_generation || !v8_flags.minor_gc_task ||
      v8_flags.gc_global) {
    return;
  }

  ManualGCScope manual_gc_scope(i_isolate());
  // Drain any previously scheduled foreground tasks before recording metrics.
  while (
      v8::platform::PumpMessageLoop(V8::GetCurrentPlatform(), v8_isolate())) {
  }

  auto recorder = std::make_shared<MinorGCJobMetricsRecorder>();
  v8_isolate()->SetMetricsRecorder(recorder);

  minor_gc_job()->TryScheduleTask();
  while (
      v8::platform::PumpMessageLoop(V8::GetCurrentPlatform(), v8_isolate())) {
  }
  heap()->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);

  ASSERT_EQ(1u, recorder->young_cycle_reasons().size());
  EXPECT_EQ(static_cast<int>(GarbageCollectionReason::kTask),
            recorder->young_cycle_reasons()[0]);
}

}  // namespace v8::internal
