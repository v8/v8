// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_STACKS_H_
#define V8_WASM_STACKS_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <optional>

#include "src/base/functional/function-ref.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/objects/visitors.h"
#include "src/sandbox/external-pointer-table.h"
#include "src/utils/allocation.h"
#include "src/wasm/value-type.h"

namespace v8 {
class Isolate;
namespace internal {
class ThreadLocalTop;
}
}

namespace v8::internal::wasm {

class StackMemory;
class WasmCode;

struct JumpBuffer {
  Address sp;
  Address fp;
  Address pc;
  void* stack_limit;
  StackMemory* parent = nullptr;
  bool is_on_central_stack;

  // We track the state below to prevent stack corruptions under the sandbox
  // security model.
  // Assuming that the external pointer to the jump buffer has been corrupted
  // and replaced with a different jump buffer, we check its state before
  // resuming it to verify that it is not Active or Retired.
  // The distinction between Suspended and Inactive may not be strictly
  // necessary since we currently always pass a single JS value in the return
  // register across stacks (either the Promise, the result of the Promise, or
  // the result of the export). However adding a state does not cost anything
  // and is more robust against potential changes in the calling conventions.
  enum StackState : int32_t {
    Active,     // The (unique) active stack. The jump buffer is invalid in that
                // state.
    Suspended,  // A stack suspended by WasmSuspend.
    Inactive,   // A parent/ancestor of the active stack. In other words, a
                // stack that either called or resumed a suspendable stack.
    Retired     // A finished stack. The jump buffer is invalid in that state.
  };
  StackState state;
};

class StackPool;

class V8_EXPORT_PRIVATE StackMemory
#ifdef V8_COMPRESS_POINTERS
    : public ExternalPointerTable::ManagedResource {
#else
    : public Malloced {
#endif  // V8_COMPRESS_POINTERS
 public:
  static std::unique_ptr<StackMemory> New(StackPool* pool,
                                          size_t min_usable_size = 0);
  static void ReleaseToPool(std::unique_ptr<StackMemory> stack,
                            StackPool* pool);

  // Returns a non-owning view of the central stack. This may be
  // the simulator's stack when running on the simulator.
  static StackMemory* GetCentralStackView(Isolate* isolate);

  StackMemory(const StackMemory&) = delete;
  StackMemory& operator=(const StackMemory&) = delete;
  ~StackMemory();
  V8_INLINE Address limit() const {
    DCHECK_IMPLIES(owned_, active_segment_ != nullptr);
    return reinterpret_cast<Address>(active_segment_ ? active_segment_->limit_
                                                     : limit_);
  }
  void* jslimit() const;
  void UpdateCentralStackLimit(Isolate* isolate);
#ifdef USE_SIMULATOR
  // To perform runtime calls with different signatures, some simulators
  // prepare a fixed number of arguments which is an upper bound of the actual
  // parameter count. The extra stack slots contain arbitrary data and are
  // never used, but with stack-switching this can happen close to the stack
  // start, so we need to reserve a safety gap to ensure that the addresses
  // are at least mapped to prevent a crash.
  static constexpr int kStackBaseSafetyOffset = 20 * kSystemPointerSize;
#else
  static constexpr int kStackBaseSafetyOffset = 0;
#endif

  V8_INLINE Address base() const {
    DCHECK_IMPLIES(owned_, active_segment_ != nullptr);
    Address memory_limit = active_segment_
                               ? active_segment_->base()
                               : reinterpret_cast<Address>(limit_ + size_);
    return memory_limit - kStackBaseSafetyOffset;
  }
  void set_current_continuation(Tagged<WasmContinuationObject> cont) {
    current_cont_ = cont;
    contains_only_old_pointers_ = false;
  }
  void set_stack_obj(Tagged<WasmStackObject> stack) {
    stack_obj_ = stack;
    contains_only_old_pointers_ = false;
  }
  Tagged<WasmStackObject> stack_obj() { return stack_obj_; }
  V8_INLINE JumpBuffer* jmpbuf() { return &jmpbuf_; }
  V8_INLINE bool Contains(Address addr) const {
    if (!owned_) {
      return reinterpret_cast<Address>(limit_) <= addr && addr <= base();
    }
    for (auto segment = first_segment_; segment;
         segment = segment->next_segment_) {
      if (reinterpret_cast<Address>(segment->limit_) <= addr &&
          addr <= segment->base()) {
        return true;
      }
      if (segment == active_segment_) break;
    }
    return false;
  }
  int id() { return id_; }
  bool IsActive() { return jmpbuf_.state == JumpBuffer::Active; }
  bool IsCentral() const { return !owned_; }
  void set_index(size_t index) { index_ = index; }
  size_t index() { return index_; }
  void Iterate(v8::internal::RootVisitor* v, Isolate* isolate,
               ThreadLocalTop* thread);

  // We record the fp of the segment's parent frame (relocated to just below the
  // return slots) to facilitate shrinking the current segment on return.
  Address parent_frame_fp() const { return active_segment_->parent_frame_fp; }
  Address GetParentSegmentOldFP(Address child_fp) const;
  bool Grow(Address parent_frame_fp, size_t min_size, StackPool* pool);
  Address Shrink(StackPool* pool);
  void ShrinkTo(Address stack_address, StackPool* pool);

  // Manage OS thread stack bounds (e.g. Windows TEB StackBase/StackLimit)
  // across central and secondary stack switches.
#if V8_OS_WIN && !defined(USE_SIMULATOR)
  void SwitchStackBoundsFromCentral();
  void SetCurrentThreadStackBounds();
  static void RestoreCentralStackBounds();
#else
  void SwitchStackBoundsFromCentral() { DCHECK(owned_); }
  void SetCurrentThreadStackBounds() { DCHECK(owned_); }
  static void RestoreCentralStackBounds() {}
#endif
  bool contains_only_old_pointers() const {
    return contains_only_old_pointers_;
  }
  void set_contains_only_old_pointers(bool value) {
    contains_only_old_pointers_ = value;
  }

  class V8_EXPORT_PRIVATE StackSegment {
   public:
    StackSegment(const StackSegment&) = delete;
    StackSegment& operator=(const StackSegment&) = delete;
    ~StackSegment();
    Address base() const { return reinterpret_cast<Address>(limit_ + size_); }
    uint8_t* limit() const { return limit_; }
    size_t size() const { return size_; }
    StackSegment* next_segment() const { return next_segment_; }
    StackSegment* prev_segment() const { return prev_segment_; }
    void FillWith(uint8_t value) { memset(limit_, value, size_); }
    void Reset() {
      next_segment_ = nullptr;
      prev_segment_ = nullptr;
      parent_frame_fp = 0;
    }
    constexpr static int limit_offset() {
      return OFFSET_OF(StackSegment, limit_);
    }
    constexpr static int prev_segment_offset() {
      return OFFSET_OF(StackSegment, prev_segment_);
    }
    constexpr static int parent_frame_fp_offset() {
      return OFFSET_OF(StackSegment, parent_frame_fp);
    }

   private:
    explicit StackSegment(size_t pages);
    uint8_t* limit_;
    size_t size_;

    // References to segments of segmented stack
    StackSegment* next_segment_ = nullptr;
    StackSegment* prev_segment_ = nullptr;
    Address parent_frame_fp = 0;

    friend class StackMemory;
    friend class StackPool;
  };

  StackSegment* first_segment() const { return first_segment_; }
  StackSegment* active_segment() const { return active_segment_; }
  constexpr static int active_segment_offset() {
    return OFFSET_OF(StackMemory, active_segment_);
  }

  struct StackSwitchInfo {
    // Source FP and target SP of the frame that switched to the central stack.
    // The source FP is in the secondary stack, the target SP is in the central
    // stack.
    // The stack cannot be suspended while it is on the central stack, so there
    // can be at most one switch for a given stack.
    Address source_fp = kNullAddress;
    Address target_sp = kNullAddress;
    bool has_value() const { return source_fp != kNullAddress; }
  };
  const StackSwitchInfo& stack_switch_info() const {
    return stack_switch_info_;
  }
  void set_stack_switch_info(Address fp, Address sp) {
    stack_switch_info_ = {fp, sp};
  }
  void clear_stack_switch_info() {
    stack_switch_info_.source_fp = kNullAddress;
  }

  void set_func_ref(Tagged<WasmFuncRef> func_ref) {
    func_ref_ = func_ref;
    contains_only_old_pointers_ = false;
  }
  Tagged<WasmFuncRef> func_ref() const { return func_ref_; }
  static int func_ref_offset() { return OFFSET_OF(StackMemory, func_ref_); }

  static constexpr int kGrowableStackLimitMarginKB = 20;

  static int JSGrowableStackLimitMarginKB() {
    if (!v8_flags.wasm_growable_stacks) {
      return V8_STACK_LIMIT_MARGIN_KB;
    }
    // The limiting factor for this margin is the stack space used by outgoing
    // stack parameters in wasm. They can take up to 16KB (1000 simd
    // parameters, minus register parameters) and are not taken into account
    // by stack checks.
    // TODO(42204615): look into changing the stack check to take outgoing
    // stack parameters into account.
    static_assert(kMaxValueTypeSize == 16);
    static_assert(kV8MaxWasmFunctionParams == 1000);
    return kGrowableStackLimitMarginKB;
  }

  constexpr static uint32_t stack_switch_source_fp_offset() {
    return OFFSET_OF(StackMemory, stack_switch_info_) +
           OFFSET_OF(StackMemory::StackSwitchInfo, source_fp);
  }
  constexpr static uint32_t stack_switch_target_sp_offset() {
    return OFFSET_OF(StackMemory, stack_switch_info_) +
           OFFSET_OF(StackMemory::StackSwitchInfo, target_sp);
  }
  constexpr static uint32_t jmpbuf_offset() {
    return OFFSET_OF(StackMemory, jmpbuf_);
  }
  constexpr static uint32_t current_continuation_offset() {
    return OFFSET_OF(StackMemory, current_cont_);
  }
  constexpr static uint32_t signature_id_offset() {
    return OFFSET_OF(StackMemory, signature_id_);
  }
  constexpr static uint32_t stack_obj_offset() {
    return OFFSET_OF(StackMemory, stack_obj_);
  }
  CanonicalTypeIndex signature_id() { return signature_id_; }
  void set_signature_id(CanonicalTypeIndex id) { signature_id_ = id; }
  constexpr static uint32_t wasm_code_offset() {
    return OFFSET_OF(StackMemory, wasm_code_);
  }
  WasmCode* wasm_code() const { return wasm_code_; }
  void set_wasm_code(WasmCode* code) { wasm_code_ = code; }
  constexpr static uint32_t arg_buffer_offset() {
    return OFFSET_OF(StackMemory, arg_buffer_);
  }
  void set_arg_buffer(Address addr) { arg_buffer_ = addr; }
  void set_param_types(base::Vector<const CanonicalValueType> types) {
    param_types_ = types;
  }
  base::Vector<const CanonicalValueType> param_types() const {
    return param_types_;
  }
  void bind_arguments(int count) {
    num_bound_args_ += count;
    DCHECK_LE(num_bound_args_, param_types_.size());
  }
  int num_bound_args() const { return num_bound_args_; }
  void clear_bound_args() {
    param_types_ = {};
    arg_buffer_ = kNullAddress;
    num_bound_args_ = 0;
  }
  Address central_stack_sp() const { return central_stack_sp_; }
  void set_central_stack_sp(Address sp) { central_stack_sp_ = sp; }
  bool has_frames() const {
    return !((jmpbuf_.state == JumpBuffer::Suspended &&
              jmpbuf_.fp == kNullAddress) ||
             jmpbuf_.state == JumpBuffer::Retired);
  }

 private:
  // This constructor takes ownership of the initial stack segment.
  explicit StackMemory(std::unique_ptr<StackSegment> first_segment);

  // Overload to represent a view of the libc stack.
  StackMemory(uint8_t* limit, size_t size);

  Address ShrinkSegment(StackPool* pool, bool update_thread_stack_bounds);
  void IterateWasmFXRoots(v8::internal::RootVisitor* v);

  // For non-owning views of the central stack (!owned_), limit_ and size_
  // describe the viewed stack bounds. For owned secondary stacks (owned_),
  // active segment bounds come from active_segment_.
  uint8_t* limit_;
  size_t size_;
  bool owned_;
  // Generational state for optimizing minor GC root iteration on suspended
  // stacks.
  bool contains_only_old_pointers_ = false;
  // Stable ID (populated when --trace-wasm-stack-switching is enabled).
  int id_ = 0;
  JumpBuffer jmpbuf_;
  // Index of this stack in the global Isolate::wasm_stacks() vector. This
  // allows us to add and remove from the vector in constant time (see
  // return_switch()).
  size_t index_;
  // Top of the central stack when this stack becomes inactive.
  Address central_stack_sp_ = kNullAddress;
  StackSwitchInfo stack_switch_info_;
  StackSegment* first_segment_ = nullptr;
  StackSegment* active_segment_ = nullptr;
  // WasmFX specific fields below.
  // Last continuation object created from this stack. The code traps if we
  // attempt to resume it with any other continuation object.
  Tagged<WasmContinuationObject> current_cont_ = {};
  Tagged<WasmFuncRef> func_ref_ = {};
  Tagged<WasmStackObject> stack_obj_ = {};
  // Param type vector, populated lazily on first {cont.bind} with >0 args
  // (or {cont.new}) to know which bound arguments are references and need to be
  // visited by the GC. The memory is owned by the type canonicalizer.
  base::Vector<const CanonicalValueType> param_types_;
  // For suspended stacks, points to the argument/bound-arg buffer. While
  // inactive in a WasmFX resume*, repurposed to hold the parent-stack return
  // result buffer (safe for IterateWasmFXRoots since num_bound_args_ == 0).
  Address arg_buffer_ = kNullAddress;
  int num_bound_args_ = 0;
  // Signature of {current_cont_}. This field is set when the stack is suspended
  // or switched out of, and compared to the continuation type immediate when
  // the continuation is consumed, in order to enforce type safety if
  // continuation objects are corrupted inside the sandbox. Continuations are
  // not castable so the canonical signature index must match exactly.
  CanonicalTypeIndex signature_id_{kInvalidCanonicalIndex};
  // Pointer to the WasmCode that executed the resume instruction that switched
  // out of this stack. Used to quickly find the effect handler table during
  // suspend.
  // The GC keeps this code alive via the stack's top Wasm frame, so we don't
  // need to track it explicitly here.
  // The pointer is cleared when we return/suspend back to this stack to avoid
  // keeping a dangling pointer if the frame is popped.
  WasmCode* wasm_code_ = nullptr;
};

constexpr int kStackSpOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, sp);
constexpr int kStackFpOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, fp);
constexpr int kStackPcOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, pc);
constexpr int kStackLimitOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, stack_limit);
constexpr int kStackParentOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, parent);
constexpr int kStackStateOffset =
    wasm::StackMemory::jmpbuf_offset() + offsetof(JumpBuffer, state);

// Pools of stack segments whose memory can be reused across suspendable
// computations. Maintains two separate pools:
// 1. An initial segment pool (initial_segment_size()), used when creating a
//    new stack (StackMemory::New).
// 2. A grown segment pool (grown_segment_size(), equal to --stack-size rounded
//    up to page size), used when growing a stack (StackMemory::Grow) or when
//    StackMemory::New requires more usable space than initial_segment_size().
class V8_EXPORT_PRIVATE StackPool {
 public:
  StackPool() = default;
  StackPool(const StackPool&) = delete;
  StackPool& operator=(const StackPool&) = delete;

  // Free all pooled stack segments and empty both freelists.
  void ReleaseFinishedStacks();
  size_t Size() const;
  static size_t initial_segment_size();
  static size_t grown_segment_size();

 private:
  friend class StackMemory;

  // Gets an initial-sized segment from the initial pool if one exists, else
  // allocates it. When {min_usable_size} > 0 exceeds the initial segment's
  // usable space (under --wasm-growable-stacks), serves a segment from the
  // grown pool instead, or returns nullptr if that exceeds --stack-size.
  std::unique_ptr<StackMemory::StackSegment> GetOrAllocateInitial(
      size_t min_usable_size = 0);
  // Gets a grown-sized segment from the grown pool if one exists, else
  // allocates it.
  std::unique_ptr<StackMemory::StackSegment> GetOrAllocateGrown();
  // Returns a segment to its matching freelist (initial or grown), or frees it
  // if its size no longer matches either pool.
  void Add(std::unique_ptr<StackMemory::StackSegment> segment);

  std::unique_ptr<StackMemory::StackSegment> GetOrAllocateFrom(
      std::vector<std::unique_ptr<StackMemory::StackSegment>>& freelist,
      size_t segment_size);
  void AddTo(std::vector<std::unique_ptr<StackMemory::StackSegment>>& freelist,
             std::unique_ptr<StackMemory::StackSegment> segment,
             size_t expected_size);

  std::vector<std::unique_ptr<StackMemory::StackSegment>> initial_freelist_;
  std::vector<std::unique_ptr<StackMemory::StackSegment>> grown_freelist_;
  size_t size_ = 0;
};

using WasmFXArgBufferCallback =
    base::FunctionRef<void(size_t value_index, int offset)>;

template <typename T>
int IterateWasmFXArgBuffer(base::Vector<const T> types,
                           WasmFXArgBufferCallback callback) {
  int offset = 0;
  // There can be an unknown number of bound arguments for a given cont target.
  // So we place the arguments from right to left in the buffer so that their
  // offsets only depend on the remaining unbound arguments.
  for (int i = static_cast<int>(types.size()) - 1; i >= 0; i--) {
    int param_size = types[i].value_kind_full_size();
    offset = RoundUp(offset, param_size);
    callback(i, offset);
    offset += param_size;
  }
  return offset;
}

template <typename T>
std::pair<int, int> GetBufferSizeAndAlignmentFor(base::Vector<const T> types) {
  int alignment = kSystemPointerSize;
  int size = IterateWasmFXArgBuffer(types, [&](size_t index, int offset) {
    alignment = std::max(alignment, types[index].value_kind_full_size());
  });
  return {size, alignment};
}

}  // namespace v8::internal::wasm

#endif  // V8_WASM_STACKS_H_
