// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/codegen/macro-assembler.h"
#include "src/codegen/s390/assembler-s390-inl.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/execution/simulator.h"
#include "test/common/assembler-tester.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest-support.h"

namespace v8 {
namespace internal {

#define __ masm.

// Test the s390 assembler by compiling some simple functions into
// a buffer and executing them.  These tests do not initialize the
// V8 library, create a context, or use any V8 objects.

class MacroAssemblerTest : public TestWithIsolate {};

const char* ErrorMessage(const char* msg) {
  // We only print the abort reason if debug code is enabled. Otherwise we
  // just stop execution. Return an empty string in that case.
  return v8_flags.debug_code ? msg : "";
}

TEST_F(MacroAssemblerTest, TestHardAbort) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);
  __ set_abort_hard(true);

  __ Abort(AbortReason::kNoReason);

  CodeDesc desc;
  masm.GetCode(isolate(), &desc);
  buffer->MakeExecutable();
  // We need an isolate here to execute in the simulator.
  auto f = GeneratedCode<void>::FromBuffer(isolate(), buffer->start());

  ASSERT_DEATH_IF_SUPPORTED(
      { f.Call(); }, v8_flags.debug_code ? "abort: no reason" : "");
}

TEST_F(MacroAssemblerTest, TestCheck) {
  struct {
    Condition cond;
    int pass_val;
    int fail_val;
  } test_cases[] = {
      {Condition::eq, 42, 41},
      {Condition::ne, 41, 42},
      {Condition::lt, 41, 42},
      {Condition::le, 42, 43},
      {Condition::gt, 43, 42},
      {Condition::ge, 42, 41},
  };

  for (const auto& tc : test_cases) {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(isolate(), AssemblerOptions{},
                        CodeObjectRequired{false}, buffer->CreateView());
    __ set_root_array_available(false);
    __ set_abort_hard(true);

    __ lgfi(r3, Operand(42));
    __ CmpS64(r2, r3);  // 1st parameter is in {r2}.
    __ Check(tc.cond, AbortReason::kNoReason);
    __ Ret();

    CodeDesc desc;
    masm.GetCode(isolate(), &desc);
    buffer->MakeExecutable();
    // We need an isolate here to execute in the simulator.
    auto f = GeneratedCode<void, int>::FromBuffer(isolate(), buffer->start());

    f.Call(tc.pass_val);
    ASSERT_DEATH_IF_SUPPORTED(
        { f.Call(tc.fail_val); },
        v8_flags.debug_code ? "abort: no reason" : "");
  }
}

#ifdef V8_ENABLE_DEBUG_CODE
TEST_F(MacroAssemblerTest, TestAssertZeroExtended) {
  FLAG_SCOPE(debug_code);
  FLAG_SCOPE(slow_debug_code);

  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);
  __ set_abort_hard(true);

  __ AssertZeroExtended(r2);  // 1st parameter is in {r2}.
  __ Ret();

  CodeDesc desc;
  masm.GetCode(isolate(), &desc);
  buffer->MakeExecutable();
  // We need an isolate here to execute in the simulator.
  auto f =
      GeneratedCode<void, uint64_t>::FromBuffer(isolate(), buffer->start());

  f.Call(0);
  f.Call(42);
  f.Call(0xFFFFFFFFULL);
  ASSERT_DEATH_IF_SUPPORTED(
      { f.Call(0x100000000ULL); },
      ErrorMessage("abort: 32 bit value in register is not zero-extended"));
  ASSERT_DEATH_IF_SUPPORTED(
      { f.Call(0xFFFFFFFFFFFFFFFFULL); },
      ErrorMessage("abort: 32 bit value in register is not zero-extended"));
  ASSERT_DEATH_IF_SUPPORTED(
      { f.Call(0x8000000000000000ULL); },
      ErrorMessage("abort: 32 bit value in register is not zero-extended"));
}
#endif  // V8_ENABLE_DEBUG_CODE

TEST_F(MacroAssemblerTest, DeoptExitSizeIsFixed) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true},
                      buffer->CreateView());
  static_assert(static_cast<int>(kFirstDeoptimizeKind) == 0);
  for (int i = 0; i < kDeoptimizeKindCount; i++) {
    DeoptimizeKind kind = static_cast<DeoptimizeKind>(i);
    Label before_exit;
    masm.bind(&before_exit);
    Builtin target = Deoptimizer::GetDeoptimizationEntry(kind);
    masm.CallForDeoptimization(target, 42, &before_exit, kind, &before_exit,
                               &before_exit);
    CHECK_EQ(masm.SizeOfCodeGeneratedSince(&before_exit),
             kind == DeoptimizeKind::kLazy ? Deoptimizer::kLazyDeoptExitSize
                                           : Deoptimizer::kEagerDeoptExitSize);
  }
}

TEST_F(MacroAssemblerTest, JumpIfEqualAndLessThan) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);

  // r2: input value, r3: mode (0 = JumpIfEqual,
  // 1 = JumpIfLessThanOrJumpIfEqual, 2 = JumpIfUnsignedLessThan)
  Label is_equal, is_less, is_less_equal, is_unsigned_less, done;
  Label test_less, test_unsigned_less;

  __ CmpS32(r3, Operand(0));
  __ bne(&test_less);
  __ JumpIfEqual(r2, 42, &is_equal);
  __ lgfi(r2, Operand(0));
  __ b(&done);
  __ bind(&is_equal);
  __ lgfi(r2, Operand(1));
  __ b(&done);

  __ bind(&test_less);
  __ CmpS32(r3, Operand(1));
  __ bne(&test_unsigned_less);
  __ JumpIfLessThanOrJumpIfEqual(r2, 0, &is_less, &is_less_equal);
  __ lgfi(r2, Operand(0));
  __ b(&done);
  __ bind(&is_less);
  __ lgfi(r2, Operand(1));
  __ b(&done);
  __ bind(&is_less_equal);
  __ lgfi(r2, Operand(2));
  __ b(&done);

  __ bind(&test_unsigned_less);
  __ JumpIfUnsignedLessThan(r2, 100, &is_unsigned_less);
  __ lgfi(r2, Operand(0));
  __ b(&done);
  __ bind(&is_unsigned_less);
  __ lgfi(r2, Operand(1));

  __ bind(&done);
  __ Ret();

  CodeDesc desc;
  masm.GetCode(isolate(), &desc);
  buffer->MakeExecutable();
  auto f =
      GeneratedCode<int, int64_t, int>::FromBuffer(isolate(), buffer->start());

  // The comparisons are 32-bit, so the upper 32 bits of the input register
  // must be ignored.
  constexpr int64_t kUpperBits = 1LL << 32;

  // JumpIfEqual (mode 0)
  CHECK_EQ(1, f.Call(42, 0));
  CHECK_EQ(0, f.Call(41, 0));
  CHECK_EQ(0, f.Call(43, 0));
  CHECK_EQ(0, f.Call(-42, 0));
  CHECK_EQ(1, f.Call(kUpperBits + 42, 0));

  // JumpIfLessThanOrJumpIfEqual (mode 1)
  CHECK_EQ(1, f.Call(-1, 1));
  CHECK_EQ(1, f.Call(-100, 1));
  CHECK_EQ(2, f.Call(0, 1));
  CHECK_EQ(2, f.Call(kUpperBits, 1));
  CHECK_EQ(0, f.Call(1, 1));
  CHECK_EQ(0, f.Call(kUpperBits + 1, 1));
  CHECK_EQ(1, f.Call(kUpperBits | 0xFFFFFFFF, 1));

  // JumpIfUnsignedLessThan (mode 2)
  CHECK_EQ(1, f.Call(0, 2));
  CHECK_EQ(1, f.Call(99, 2));
  CHECK_EQ(0, f.Call(100, 2));
  CHECK_EQ(0, f.Call(-1, 2));
  CHECK_EQ(1, f.Call(kUpperBits + 99, 2));
  CHECK_EQ(0, f.Call(kUpperBits + 100, 2));
}

TEST_F(MacroAssemblerTest, SwitchTable) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);

  Label case0, case1, case2, case3, done;
  Label* labels[] = {&case0, &case1, &case2, &case3};

  // Base value = 10, num cases = 4 (covers 10, 11, 12, 13).
  // Note: s390 MacroAssembler::Switch hardcodes r1 internally as scratch.
  __ Switch(r1, r2, 10, labels, 4);

  // Fallthrough (out of bounds)
  __ lgfi(r2, Operand(-1));
  __ b(&done);

  __ bind(&case0);
  __ lgfi(r2, Operand(100));
  __ b(&done);

  __ bind(&case1);
  __ lgfi(r2, Operand(200));
  __ b(&done);

  __ bind(&case2);
  __ lgfi(r2, Operand(300));
  __ b(&done);

  __ bind(&case3);
  __ lgfi(r2, Operand(400));

  __ bind(&done);
  __ Ret();

  CodeDesc desc;
  masm.GetCode(isolate(), &desc);
  buffer->MakeExecutable();
  auto f = GeneratedCode<int, int64_t>::FromBuffer(isolate(), buffer->start());

  CHECK_EQ(100, f.Call(10));
  CHECK_EQ(200, f.Call(11));
  CHECK_EQ(300, f.Call(12));
  CHECK_EQ(400, f.Call(13));
  CHECK_EQ(-1, f.Call(9));
  CHECK_EQ(-1, f.Call(14));
  CHECK_EQ(-1, f.Call(-1));
}

TEST_F(MacroAssemblerTest, SwitchTableZeroBase) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);

  Label case0, case1, case2, done;
  Label* labels[] = {&case0, &case1, &case2};

  // Base value = 0, so no subtraction is emitted (covers 0, 1, 2).
  // Note: s390 MacroAssembler::Switch hardcodes r1 internally as scratch.
  __ Switch(r1, r2, 0, labels, 3);

  // Fallthrough (out of bounds)
  __ lgfi(r2, Operand(-1));
  __ b(&done);

  __ bind(&case0);
  __ lgfi(r2, Operand(100));
  __ b(&done);

  __ bind(&case1);
  __ lgfi(r2, Operand(200));
  __ b(&done);

  __ bind(&case2);
  __ lgfi(r2, Operand(300));

  __ bind(&done);
  __ Ret();

  CodeDesc desc;
  masm.GetCode(isolate(), &desc);
  buffer->MakeExecutable();
  auto f = GeneratedCode<int, int64_t>::FromBuffer(isolate(), buffer->start());

  CHECK_EQ(100, f.Call(0));
  CHECK_EQ(200, f.Call(1));
  CHECK_EQ(300, f.Call(2));
  CHECK_EQ(-1, f.Call(3));
  CHECK_EQ(-1, f.Call(-1));
}

TEST_F(MacroAssemblerTest, BranchOnCount) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);

  // BranchOnCount requires count >= 1. brctg decrements first then branches
  // if count != 0, so count = 0 would wrap around to 2^64 - 1.
  // r2 = count, r3 = accumulator
  Label loop;
  __ lgfi(r3, Operand(0));
  __ bind(&loop);
  __ AddS64(r3, r2);
  __ BranchOnCount(r2, &loop);
  __ mov(r2, r3);
  __ Ret();

  CodeDesc desc;
  masm.GetCode(isolate(), &desc);
  buffer->MakeExecutable();
  auto f =
      GeneratedCode<int64_t, int64_t>::FromBuffer(isolate(), buffer->start());

  CHECK_EQ(15, f.Call(5));
  CHECK_EQ(55, f.Call(10));
  CHECK_EQ(1, f.Call(1));
}

#undef __

}  // namespace internal
}  // namespace v8
