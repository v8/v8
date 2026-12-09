// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/stacks.h"

#include <algorithm>

#include "src/base/platform/platform.h"
#include "src/execution/frames.h"
#include "src/execution/simulator.h"
#include "src/heap/heap-inl.h"
#include "src/heap/heap-layout-inl.h"
#include "src/objects/code-inl.h"
#include "src/objects/slots-inl.h"
#include "src/utils/utils.h"
#include "src/wasm/wasm-objects.h"

namespace v8::internal::wasm {

namespace {

class YoungPointerTrackingVisitor : public RootVisitor {
 public:
  void VisitRootPointers(Root root, const char* description,
                         FullObjectSlot start, FullObjectSlot end) override {
    if (found_young_) return;
    for (FullObjectSlot slot = start; slot < end; ++slot) {
      Tagged<Object> obj = *slot;
      // Stack slots only hold strong references or Smis; weak references
      // cannot appear on the execution stack.
      if (HAS_STRONG_HEAP_OBJECT_TAG(obj.ptr()) &&
          HeapLayout::InYoungGeneration(obj)) {
        found_young_ = true;
        return;
      }
    }
  }

  bool found_young() const { return found_young_; }

 private:
  bool found_young_ = false;
};

#ifdef DEBUG
class VerifyNoYoungPointersVisitor : public RootVisitor {
 public:
  void VisitRootPointers(Root root, const char* description,
                         FullObjectSlot start, FullObjectSlot end) override {
    for (FullObjectSlot slot = start; slot < end; ++slot) {
      Tagged<Object> obj = *slot;
      DCHECK(!HeapLayout::InYoungGeneration(obj));
    }
  }
};
#endif  // DEBUG

#if V8_OS_WIN && !defined(USE_SIMULATOR)
thread_local uintptr_t central_stack_limit = 0;
#ifdef DEBUG
thread_local bool is_teb_on_central_stack = true;
#endif
#endif  // V8_OS_WIN && !defined(USE_SIMULATOR)

}  // namespace

// static
StackMemory* StackMemory::GetCentralStackView(Isolate* isolate) {
  base::Vector<uint8_t> view = SimulatorStack::GetCentralStackView(isolate);
  return new StackMemory(view.begin(), view.size());
}

void StackMemory::UpdateCentralStackLimit(Isolate* isolate) {
  DCHECK(!owned_);
  base::Vector<uint8_t> view = SimulatorStack::GetCentralStackView(isolate);
  limit_ = view.begin();
  size_ = view.size();
}

StackMemory::~StackMemory() {
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Delete stack #%d\n", id_);
  }
  auto segment = first_segment_;
  while (segment) {
    auto next_segment = segment->next_segment_;
    delete segment;
    segment = next_segment;
  }
}

void* StackMemory::jslimit() const {
  DCHECK_IMPLIES(owned_, active_segment_ != nullptr);
  return (active_segment_ ? active_segment_->limit_ : limit_) +
         (owned_ ? StackMemory::JSGrowableStackLimitMarginKB() * KB
                 : SimulatorStack::JSStackLimitMargin());
}

// static
size_t StackPool::initial_segment_size() {
  size_t kJsStackSizeKB = v8_flags.wasm_stack_switching_stack_size;
  // v8_flags.stack_size is a size of the central stack and maximum
  // size of a secondary stack to grow.
  const size_t size_limit = v8_flags.stack_size;
  PageAllocator* allocator = GetPlatformPageAllocator();
  const size_t page_size = allocator->AllocatePageSize();
  size_t initial_size =
      std::min<size_t>(
          size_limit,
          kJsStackSizeKB + StackMemory::JSGrowableStackLimitMarginKB()) *
      KB;
  DCHECK_GT(initial_size, 0);
  return RoundUp(initial_size, page_size);
}

// static
size_t StackPool::grown_segment_size() {
  const size_t margin = StackMemory::JSGrowableStackLimitMarginKB() * KB;
  PageAllocator* allocator = GetPlatformPageAllocator();
  const size_t page_size = allocator->AllocatePageSize();
  const size_t max_size =
      RoundUp(static_cast<size_t>(v8_flags.stack_size) * KB, page_size);
  // Return 0 if --stack-size leaves no usable space above the growable-stack
  // margin or does not exceed initial_segment_size().
  if (max_size <= margin || max_size <= initial_segment_size()) {
    return 0;
  }
  return max_size;
}

// static
std::unique_ptr<StackMemory> StackMemory::New(StackPool* pool,
                                              size_t min_usable_size) {
  std::unique_ptr<StackSegment> segment =
      pool->GetOrAllocateInitial(min_usable_size);
  if (!segment) return nullptr;
  return std::unique_ptr<StackMemory>(new StackMemory(std::move(segment)));
}

StackMemory::StackMemory(std::unique_ptr<StackSegment> first_segment)
    : limit_(nullptr), size_(0), owned_(true) {
  DCHECK_NOT_NULL(first_segment);
  first_segment_ = first_segment.release();
  active_segment_ = first_segment_;
  if (V8_UNLIKELY(v8_flags.trace_wasm_stack_switching)) {
    static std::atomic<int> next_id(1);
    id_ = next_id.fetch_add(1, std::memory_order_relaxed);
    PrintF("Allocate stack #%d (limit: %p, base: %p, size: %zu)\n", id_,
           first_segment_->limit_,
           first_segment_->limit_ + first_segment_->size_,
           first_segment_->size_);
  }
}

// Overload to represent a view of the libc stack.
StackMemory::StackMemory(uint8_t* limit, size_t size)
    : limit_(limit), size_(size), owned_(false) {}

StackMemory::StackSegment::StackSegment(size_t pages) {
  DCHECK_GE(pages, 1);
  PageAllocator* allocator = GetPlatformPageAllocator();
  size_t page_size = allocator->AllocatePageSize();
  size_ = pages * page_size;
  // Reserve one guard page before and after the stack memory.
  limit_ = static_cast<uint8_t*>(allocator->AllocatePages(
      nullptr, size_ + 2 * page_size, allocator->AllocatePageSize(),
      PageAllocator::kNoAccess));
  if (limit_ == nullptr || !SetPermissions(allocator, limit_ + page_size, size_,
                                           PageAllocator::kReadWrite)) {
    V8::FatalProcessOutOfMemory(nullptr,
                                "StackMemory::StackSegment::StackSegment");
  }
  limit_ += page_size;
#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
  // The actual stack memory must be accessible to sandboxed code, so we need
  // to register it as sandbox extension memory here.
  // TODO(saelo): this is probably actually the right thing to do and not
  // unsafe. Consider creating a non-unsafe version of this method.
  SandboxHardwareSupport::RegisterUnsafeSandboxExtensionMemory(
      reinterpret_cast<Address>(limit_), size_);
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
}

StackMemory::StackSegment::~StackSegment() {
  PageAllocator* allocator = GetPlatformPageAllocator();
  size_t page_size = allocator->AllocatePageSize();
  // Segments must never be destroyed while still in use.
#ifdef DEBUG
  Address current_sp = GetCurrentStackPosition();
  DCHECK(current_sp < reinterpret_cast<Address>(limit_) ||
         current_sp >= base());
#endif
  // Release the whole reservation, including both guard pages. Only
  // decommitting the pages would keep the address range (and its page tables)
  // reserved forever.
  FreePages(allocator, limit_ - page_size, size_ + 2 * page_size);
}

void StackMemory::IterateWasmFXRoots(v8::internal::RootVisitor* v) {
  if (!v8_flags.wasm_wasmfx) return;
  v->VisitRootPointer(
      Root::kStackRoots, nullptr,
      FullObjectSlot(reinterpret_cast<Address>(&current_cont_)));
  v->VisitRootPointer(Root::kStackRoots, nullptr,
                      FullObjectSlot(reinterpret_cast<Address>(&func_ref_)));
  v->VisitRootPointer(Root::kStackRoots, nullptr,
                      FullObjectSlot(reinterpret_cast<Address>(&stack_obj_)));
  if (num_bound_args_ == 0) return;
  DCHECK(!param_types_.empty());
  IterateWasmFXArgBuffer(param_types_, [this, v](size_t index, int offset) {
    if (static_cast<int>(index) < num_bound_args_ &&
        param_types_[index].is_ref()) {
      v->VisitRootPointer(Root::kStackRoots, "wasm cont ref bound argument",
                          FullObjectSlot(reinterpret_cast<Address>(
                              this->arg_buffer_ + offset)));
    }
  });
}

void StackMemory::Iterate(v8::internal::RootVisitor* v, Isolate* isolate,
                          ThreadLocalTop* thread) {
  if (IsActive()) {
    StackFrameIterator it(isolate, thread,
                          StackFrameIterator::FirstStackOnly{});
    for (; !it.done(); it.Advance()) {
      it.frame()->Iterate(v);
    }
    IterateWasmFXRoots(v);
  } else {
    if (v->collector() == GarbageCollector::SCAVENGER) {
      if (contains_only_old_pointers_) {
#ifdef DEBUG
        VerifyNoYoungPointersVisitor verifier;
        StackFrameIterator it(isolate, this);
        for (; !it.done(); it.Advance()) {
          it.frame()->Iterate(&verifier);
        }
        IterateWasmFXRoots(&verifier);
#endif
        return;
      }

      YoungPointerTrackingVisitor tracking_visitor;
      StackFrameIterator it(isolate, this);
      for (; !it.done(); it.Advance()) {
        it.frame()->Iterate(v);
        it.frame()->Iterate(&tracking_visitor);
      }
      IterateWasmFXRoots(v);
      IterateWasmFXRoots(&tracking_visitor);

      contains_only_old_pointers_ = !tracking_visitor.found_young();
    } else {
      StackFrameIterator it(isolate, this);
      for (; !it.done(); it.Advance()) {
        it.frame()->Iterate(v);
      }
      IterateWasmFXRoots(v);

      // Non-GC passes (e.g. Heap::Verify under --verify-heap) also use
      // non-young-generation visitors. Only set contains_only_old_pointers_ to
      // true during an actual Major GC (Mark-Compact), after which the young
      // generation is guaranteed to be empty.
      if (isolate->heap()->gc_state() == Heap::MARK_COMPACT) {
        contains_only_old_pointers_ = true;
      }
    }
  }
}

bool StackMemory::Grow(Address parent_frame_fp, size_t min_size,
                       StackPool* pool) {
  DCHECK(owned_);
  DCHECK_NULL(active_segment_->next_segment_);
  // Each stack has at most two segments, corresponding to two sizes:
  // an initial stack size (--wasm-stack-switching-stack-size) and at most one
  // grown segment bringing total capacity up to the standard stack size
  // (--stack-size).
  if (active_segment_ != first_segment_) {
    if (v8_flags.trace_wasm_stack_switching) {
      PrintF("Stack #%d reached the 2-segment grow limit\n", id_);
    }
    return false;
  }
  const size_t grown_size = pool->grown_segment_size();
  if (grown_size == 0 || first_segment_->size_ >= grown_size ||
      min_size > grown_size) {
    if (v8_flags.trace_wasm_stack_switching) {
      PrintF("Stack #%d cannot grow by %zu bytes (grown segment size: %zu)\n",
             id_, min_size, grown_size);
    }
    return false;
  }
  StackSegment* new_segment = pool->GetOrAllocateGrown().release();
  DCHECK_EQ(new_segment->size_, grown_size);
  new_segment->prev_segment_ = active_segment_;
  active_segment_->next_segment_ = new_segment;
  active_segment_ = new_segment;
  active_segment_->parent_frame_fp = parent_frame_fp;
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Grow stack #%d by %zu bytes (limit: %p, base: %p)\n", id_,
           active_segment_->size_, active_segment_->limit_,
           active_segment_->limit_ + active_segment_->size_);
  }
  SetCurrentThreadStackBounds();
  return true;
}

Address StackMemory::ShrinkSegment(StackPool* pool,
                                   bool update_thread_stack_bounds) {
  DCHECK(owned_);
  DCHECK_EQ(active_segment_->prev_segment_, first_segment_);
  DCHECK_NULL(active_segment_->next_segment_);
#ifdef DEBUG
  Address current_sp = GetCurrentStackPosition();
  DCHECK(current_sp < reinterpret_cast<Address>(active_segment_->limit_) ||
         current_sp >= active_segment_->base());
#endif
  Address parent_frame_fp = active_segment_->parent_frame_fp;
  std::unique_ptr<StackSegment> to_release(active_segment_);
  active_segment_ = active_segment_->prev_segment_;
  active_segment_->next_segment_ = nullptr;
  if (update_thread_stack_bounds) {
    // Update Windows TEB bounds to the parent segment before calling OS/CRT
    // functions (VirtualFree in ~StackSegment or PrintF).
    SetCurrentThreadStackBounds();
  }
  pool->Add(std::move(to_release));
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Shrink stack #%d (limit: %p, base: %p)\n", id_,
           active_segment_->limit_,
           active_segment_->limit_ + active_segment_->size_);
  }
  return parent_frame_fp;
}

Address StackMemory::Shrink(StackPool* pool) {
  return ShrinkSegment(pool, /*update_thread_stack_bounds=*/true);
}

void StackMemory::ShrinkTo(Address stack_address, StackPool* pool) {
  DCHECK(owned_);
  DCHECK_NOT_NULL(active_segment_);
  while (active_segment_) {
    if (stack_address <= active_segment_->base() &&
        stack_address >= reinterpret_cast<Address>(active_segment_->limit_)) {
      return;
    }
    ShrinkSegment(pool, /*update_thread_stack_bounds=*/false);
  }
  UNREACHABLE();
}

#if V8_OS_WIN && !defined(USE_SIMULATOR)
void StackMemory::SwitchStackBoundsFromCentral() {
  DCHECK(owned_);
#ifdef DEBUG
  DCHECK(is_teb_on_central_stack);
  is_teb_on_central_stack = false;
#endif
  // Ensure the OS central stack start is cached before overwriting TEB.
  uintptr_t stack_start = base::Stack::GetStackStart();
  uintptr_t limit = base::Stack::GetCommittedStackLimit();
  DCHECK_GE(limit, base::Stack::GetReservedStackLimit());
  DCHECK_LE(limit, stack_start);
  USE(stack_start);
  central_stack_limit = limit;
  base::Stack::SetCurrentThreadStackBounds(this->limit(), this->base());
}

void StackMemory::SetCurrentThreadStackBounds() {
  DCHECK(owned_);
  DCHECK(!is_teb_on_central_stack);
  base::Stack::SetCurrentThreadStackBounds(limit(), base());
}

// static
void StackMemory::RestoreCentralStackBounds() {
#ifdef DEBUG
  DCHECK(!is_teb_on_central_stack);
  is_teb_on_central_stack = true;
#endif
  DCHECK_NE(central_stack_limit, 0);
  base::Stack::SetCurrentThreadStackBounds(central_stack_limit,
                                           base::Stack::GetStackStart());
}
#endif  // V8_OS_WIN && !defined(USE_SIMULATOR)

// static
void StackMemory::ReleaseToPool(std::unique_ptr<StackMemory> stack,
                                StackPool* pool) {
  DCHECK_NOT_NULL(stack);
  DCHECK(stack->owned_);
  StackSegment* initial = stack->first_segment_;
  DCHECK_NOT_NULL(initial);
  stack->first_segment_ = nullptr;
  stack->active_segment_ = nullptr;
  StackSegment* grown = initial->next_segment_;
  pool->Add(std::unique_ptr<StackSegment>(initial));
  if (grown != nullptr) {
    DCHECK_NULL(grown->next_segment_);
    pool->Add(std::unique_ptr<StackSegment>(grown));
  }
}

std::unique_ptr<StackMemory::StackSegment> StackPool::GetOrAllocateFrom(
    std::vector<std::unique_ptr<StackMemory::StackSegment>>& freelist,
    size_t segment_size) {
  std::unique_ptr<StackMemory::StackSegment> segment;
  while (!freelist.empty()) {
    std::unique_ptr<StackMemory::StackSegment> candidate =
        std::move(freelist.back());
    freelist.pop_back();
    size_ -= candidate->size();
    if (candidate->size() == segment_size) {
      segment = std::move(candidate);
      break;
    }
  }
  if (!segment) {
    PageAllocator* allocator = GetPlatformPageAllocator();
    const size_t page_size = allocator->AllocatePageSize();
    segment.reset(new StackMemory::StackSegment(segment_size / page_size));
  }
#if DEBUG
  constexpr uint8_t kZapValue = 0xab;
  segment->FillWith(kZapValue);
#endif
  return segment;
}

std::unique_ptr<StackMemory::StackSegment> StackPool::GetOrAllocateInitial(
    size_t min_usable_size) {
  const size_t initial_size = initial_segment_size();
  if (min_usable_size == 0) {
    return GetOrAllocateFrom(initial_freelist_, initial_size);
  }
  const size_t overhead =
      StackMemory::kStackBaseSafetyOffset +
      static_cast<size_t>(StackMemory::JSGrowableStackLimitMarginKB()) * KB;
  if (min_usable_size <= initial_size &&
      overhead <= initial_size - min_usable_size) {
    return GetOrAllocateFrom(initial_freelist_, initial_size);
  }
  if (!v8_flags.wasm_growable_stacks) return nullptr;
  const size_t grown_size = grown_segment_size();
  if (min_usable_size > grown_size || overhead > grown_size - min_usable_size) {
    return nullptr;
  }
  return GetOrAllocateFrom(grown_freelist_, grown_size);
}

std::unique_ptr<StackMemory::StackSegment> StackPool::GetOrAllocateGrown() {
  return GetOrAllocateFrom(grown_freelist_, grown_segment_size());
}

void StackPool::AddTo(
    std::vector<std::unique_ptr<StackMemory::StackSegment>>& freelist,
    std::unique_ptr<StackMemory::StackSegment> segment, size_t expected_size) {
  DCHECK_EQ(segment->size(), expected_size);
#ifdef DEBUG
  Address current_sp = GetCurrentStackPosition();
  DCHECK(current_sp < reinterpret_cast<Address>(segment->limit_) ||
         current_sp >= segment->base());
#endif
  if (v8_flags.wasm_stack_pool_capacity_mb >= 0) {
    const size_t capacity =
        static_cast<size_t>(v8_flags.wasm_stack_pool_capacity_mb) * MB;
    if (segment->size() > capacity) return;
    // Avoid starving an empty freelist when the other freelist holds the
    // budget.
    auto& other =
        (&freelist == &initial_freelist_) ? grown_freelist_ : initial_freelist_;
    while (size_ + segment->size() > capacity && freelist.empty() &&
           !other.empty()) {
      size_ -= other.back()->size();
      other.pop_back();
    }
    if (size_ + segment->size() > capacity) return;
  }
  segment->Reset();
  size_ += segment->size();
  freelist.push_back(std::move(segment));
}

void StackPool::Add(std::unique_ptr<StackMemory::StackSegment> segment) {
  const size_t size = segment->size();
  if (size == initial_segment_size()) {
    AddTo(initial_freelist_, std::move(segment), size);
  } else if (size == grown_segment_size()) {
    AddTo(grown_freelist_, std::move(segment), size);
  }
  // Stale-sized segments (e.g. after flag changes) are freed immediately.
}

void StackPool::ReleaseFinishedStacks() {
  size_ = 0;
  initial_freelist_.clear();
  grown_freelist_.clear();
}

size_t StackPool::Size() const {
  return (initial_freelist_.size() + grown_freelist_.size()) *
             sizeof(decltype(initial_freelist_)::value_type) +
         size_;
}

Address StackMemory::GetParentSegmentOldFP(Address child_fp) const {
  for (auto segment = active_segment_; segment;
       segment = segment->prev_segment_) {
    if (reinterpret_cast<Address>(segment->limit_) <= child_fp &&
        child_fp <= segment->base()) {
      return segment->parent_frame_fp;
    }
  }
  return 0;
}

}  // namespace v8::internal::wasm
