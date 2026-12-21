// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/d8/memory-access-information.h"

#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
#include <sys/user.h>

#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace {

TEST(MemoryAccessInformationTest, ParseInstructionWidthAndExtension) {
  struct user_regs_struct regs = {};

  // Test 8-bit zero-extending read into a 32-bit register.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("movzxbl eax,[rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kZeroExtend, info.extension);
  }

  // Test 16-bit sign-extending read.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("movsxw rdx,[rsi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rdx, info.result_reg);
    EXPECT_EQ(2, info.access_width);
    EXPECT_EQ(MemoryAccessInformation::kSignExtend, info.extension);
  }

  // Test 32-bit zero-extending read (standard 32-bit register destination).
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("movl rax,[rax+0x8]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(4, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kZeroExtend, info.extension);
  }

  // Test 32-bit sign-extending read to 64-bit register.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("movsxlq rax,[rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(4, info.access_width);
    EXPECT_EQ(8, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kSignExtend, info.extension);
  }

  // Test sign-extending byte reads: the destination width comes from the last
  // mnemonic char, not the source-width suffix. movsxbl sign-extends within a
  // 32-bit register (upper 32 bits zeroed), movsxbq within a 64-bit register.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("movsxbl eax,[rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kSignExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("movsxbq rax,[rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(8, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kSignExtend, info.extension);
  }

  // Test sub-register alias matching in bitwise read operation.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("orb cl,[rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rcx, info.result_reg);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }

  // Test memory write instruction.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("movq [rbx],rax", regs);
    EXPECT_EQ(MemoryAccessInformation::kWrite, info.kind);
    EXPECT_EQ(nullptr, info.result_reg);
    EXPECT_EQ(8, info.access_width);
  }

  // Test compare instruction reading memory.
  {
    MemoryAccessInformation info = ParseMemoryAccessInformationFromInstruction(
        "cmpl [rax+0x7],0x2000000", regs);
    EXPECT_EQ(MemoryAccessInformation::kCmp, info.kind);
    EXPECT_EQ(4, info.access_width);
  }

  // Test vector (YMM) register read.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("vmovdqu ymm1,[rsi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(1, info.xmm_reg_index);
  }

  // Test lddqu instruction.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("lddqu xmm0,[rdi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(0, info.xmm_reg_index);
    EXPECT_EQ(16, info.access_width);
  }

  // Test vlddqu instruction.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("vlddqu xmm1,[rsi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(1, info.xmm_reg_index);
    EXPECT_EQ(16, info.access_width);
  }

  // Test 3-operand SIMD instruction reading memory.
  {
    MemoryAccessInformation info = ParseMemoryAccessInformationFromInstruction(
        "vpcmpeqb ymm1,ymm0,[rdi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(1, info.xmm_reg_index);
    EXPECT_EQ(1, info.access_width);
  }

  // Test AVX-512 mask register read (vpcmpeqb k0,xmm16,[rdi],0x0).
  {
    MemoryAccessInformation info = ParseMemoryAccessInformationFromInstruction(
        "vpcmpeqb k0,xmm16,[rdi],0x0", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(0, info.k_reg_index);
    EXPECT_EQ(-1, info.xmm_reg_index);
  }

  // Test repeating string instructions (rep/repne).
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("rep movsb", regs);
    EXPECT_EQ(MemoryAccessInformation::kRepMovs, info.kind);
    EXPECT_EQ(1, info.access_width);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("repne cmpsb", regs);
    EXPECT_EQ(MemoryAccessInformation::kWrite, info.kind);
  }

  // Test single-operand mul/imul/div/idiv instructions with implicit RAX/RDX.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("mulq [r10+0x8]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(&regs.rdx, info.result_reg2);
    EXPECT_EQ(8, info.access_width);
    EXPECT_EQ(8, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("mull [rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(&regs.rdx, info.result_reg2);
    EXPECT_EQ(4, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kZeroExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("mulw [rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(&regs.rdx, info.result_reg2);
    EXPECT_EQ(2, info.access_width);
    EXPECT_EQ(2, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("mulb [rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(2, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("imulq [r11]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(&regs.rdx, info.result_reg2);
    EXPECT_EQ(8, info.access_width);
    EXPECT_EQ(8, info.dest_width);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("divl [rsi+0x4]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(&regs.rdx, info.result_reg2);
    EXPECT_EQ(4, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kZeroExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("idivb [rdi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rax, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(2, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }

  // Test single-operand not/neg memory read-modify-write instructions.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("notq [rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kWrite, info.kind);
    EXPECT_EQ(nullptr, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(8, info.access_width);
    EXPECT_EQ(8, info.dest_width);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("negl [rsi+0x4]", regs);
    EXPECT_EQ(MemoryAccessInformation::kWrite, info.kind);
    EXPECT_EQ(nullptr, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(4, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kZeroExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("notb [rdi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kWrite, info.kind);
    EXPECT_EQ(nullptr, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(1, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }

  // Test two- and three-operand imul instructions.
  {
    MemoryAccessInformation info = ParseMemoryAccessInformationFromInstruction(
        "imulq rcx,[rbx+0x8]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rcx, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(8, info.access_width);
    EXPECT_EQ(8, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }
  {
    MemoryAccessInformation info = ParseMemoryAccessInformationFromInstruction(
        "imull edx,[rbx+0x8],0x10", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.rdx, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(4, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kZeroExtend, info.extension);
  }

  // Test BMI2 mulx instructions with two explicit GP destination registers.
  {
    MemoryAccessInformation info = ParseMemoryAccessInformationFromInstruction(
        "mulxq r8,r9,[r10+0x8]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.r8, info.result_reg);
    EXPECT_EQ(&regs.r9, info.result_reg2);
    EXPECT_EQ(8, info.access_width);
    EXPECT_EQ(8, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("mulxl r8,r8,[r10]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(&regs.r8, info.result_reg);
    EXPECT_EQ(nullptr, info.result_reg2);
    EXPECT_EQ(4, info.access_width);
    EXPECT_EQ(4, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kZeroExtend, info.extension);
  }

  // Test SSE scalar/packed mul/div instructions reading memory.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("mulsd xmm0,[rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(0, info.xmm_reg_index);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("mulpd xmm1,[rbx]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(1, info.xmm_reg_index);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("divss xmm2,[rsi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(2, info.xmm_reg_index);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("divps xmm3,[rsi]", regs);
    EXPECT_EQ(MemoryAccessInformation::kRead, info.kind);
    EXPECT_EQ(3, info.xmm_reg_index);
  }

  // Test cmpxchg preserves sub-register dest_width for MutateRegister.
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("cmpxchgb [rbx],cl", regs);
    EXPECT_EQ(MemoryAccessInformation::kCmpxchg, info.kind);
    EXPECT_EQ(1, info.access_width);
    EXPECT_EQ(1, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }
  {
    MemoryAccessInformation info =
        ParseMemoryAccessInformationFromInstruction("cmpxchgw [rbx],cx", regs);
    EXPECT_EQ(MemoryAccessInformation::kCmpxchg, info.kind);
    EXPECT_EQ(2, info.access_width);
    EXPECT_EQ(2, info.dest_width);
    EXPECT_EQ(MemoryAccessInformation::kNoExtend, info.extension);
  }
}

}  // namespace
}  // namespace v8
#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
