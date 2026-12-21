// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/d8/memory-access-information.h"

#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT

#include <stdlib.h>
#include <string.h>
#include <sys/user.h>

#include <initializer_list>

#include "src/base/logging.h"

namespace v8 {

namespace {
int width_from_suffix(char c) {
  switch (c) {
    case 'b':
      return 1;
    case 'w':
      return 2;
    case 'l':
    case 'd':
      return 4;
    case 'q':
      return 8;
    default:
      return 8;
  }
}

bool IsSizeSuffix(char c) {
  return c == 'b' || c == 'w' || c == 'l' || c == 'q';
}

bool IsSingleOperandMulDiv(const char* insn_pos, size_t mnem_len) {
  if (mnem_len == 4) {
    return (memcmp(insn_pos, "mul", 3) == 0 ||
            memcmp(insn_pos, "div", 3) == 0) &&
           IsSizeSuffix(insn_pos[3]);
  }
  if (mnem_len == 5) {
    return (memcmp(insn_pos, "imul", 4) == 0 ||
            memcmp(insn_pos, "idiv", 4) == 0) &&
           IsSizeSuffix(insn_pos[4]);
  }
  return false;
}

bool IsSingleOperandNotNeg(const char* insn_pos, size_t mnem_len) {
  return mnem_len == 4 &&
         (memcmp(insn_pos, "not", 3) == 0 || memcmp(insn_pos, "neg", 3) == 0) &&
         IsSizeSuffix(insn_pos[3]);
}

reg_value_type* ParseGPRegister(const char* op, struct user_regs_struct& regs) {
  auto match_reg = [&](std::initializer_list<const char*> aliases) {
    for (const char* alias : aliases) {
      size_t len = strlen(alias);
      if (memcmp(op, alias, len) == 0 &&
          (op[len] == ',' || op[len] == ' ' || op[len] == '\0')) {
        return true;
      }
    }
    return false;
  };

  // clang-format off
  if (match_reg({"rax", "eax", "ax", "al", "ah"})) return &regs.rax;
  if (match_reg({"rcx", "ecx", "cx", "cl", "ch"})) return &regs.rcx;
  if (match_reg({"rdx", "edx", "dx", "dl", "dh"})) return &regs.rdx;
  if (match_reg({"rbx", "ebx", "bx", "bl", "bh"})) return &regs.rbx;
  if (match_reg({"rsp", "esp", "sp", "spl"})) return &regs.rsp;
  if (match_reg({"rbp", "ebp", "bp", "bpl"})) return &regs.rbp;
  if (match_reg({"rsi", "esi", "si", "sil"})) return &regs.rsi;
  if (match_reg({"rdi", "edi", "di", "dil"})) return &regs.rdi;
  if (match_reg({"r8", "r8d", "r8w", "r8b"})) return &regs.r8;
  if (match_reg({"r9", "r9d", "r9w", "r9b"})) return &regs.r9;
  if (match_reg({"r10", "r10d", "r10w", "r10b"})) return &regs.r10;
  if (match_reg({"r11", "r11d", "r11w", "r11b"})) return &regs.r11;
  if (match_reg({"r12", "r12d", "r12w", "r12b"})) return &regs.r12;
  if (match_reg({"r13", "r13d", "r13w", "r13b"})) return &regs.r13;
  if (match_reg({"r14", "r14d", "r14w", "r14b"})) return &regs.r14;
  if (match_reg({"r15", "r15d", "r15w", "r15b"})) return &regs.r15;
  // clang-format on
  return nullptr;
}
}  // namespace

MemoryAccessInformation ParseMemoryAccessInformationFromInstruction(
    const char* insn_pos, struct user_regs_struct& regs) {
  if (memcmp(insn_pos, "rep movs", 8) == 0) {
    int width = width_from_suffix(insn_pos[8]);
    return {.kind = MemoryAccessInformation::kRepMovs,
            .result_reg = nullptr,
            .xmm_reg_index = -1,
            .k_reg_index = -1,
            .access_width = width,
            .dest_width = width,
            .extension = MemoryAccessInformation::kNoExtend};
  } else if (memcmp(insn_pos, "rep ", 4) == 0 ||
             memcmp(insn_pos, "repne ", 6) == 0) {
    // Treat other repeating string instructions as a write, which is safely
    // ignored.
    return {.kind = MemoryAccessInformation::kWrite,
            .result_reg = nullptr,
            .xmm_reg_index = -1,
            .k_reg_index = -1,
            .access_width = 8,
            .dest_width = 8,
            .extension = MemoryAccessInformation::kNoExtend};
  }

  const char* space_pos = strchr(insn_pos, ' ');
  CHECK_NOT_NULL(space_pos);
  size_t mnem_len = space_pos - insn_pos;

  int access_width = 8;
  MemoryAccessInformation::Extension extension =
      MemoryAccessInformation::kNoExtend;

  char suffix;
  char dest_suffix;
  if (mnem_len >= 6 && (memcmp(insn_pos, "movzx", 5) == 0 ||
                        memcmp(insn_pos, "movsx", 5) == 0)) {
    extension = (insn_pos[3] == 'z') ? MemoryAccessInformation::kZeroExtend
                                     : MemoryAccessInformation::kSignExtend;
    suffix = insn_pos[5];
    // The char after the source-width suffix is the destination width (e.g.
    // movsxbl sign-extends a byte into a 32-bit register).
    dest_suffix = mnem_len >= 7 ? insn_pos[6] : suffix;
  } else {
    DCHECK_GT(mnem_len, 0);
    suffix = insn_pos[mnem_len - 1];
    // On x64, instructions writing to 32-bit sub-registers ('l') implicitly
    // zero-extend across the full 64-bit destination register, whereas 8-bit
    // ('b') and 16-bit ('w') sub-register operations leave the upper bits
    // unchanged.
    if (suffix == 'l') {
      extension = MemoryAccessInformation::kZeroExtend;
    }
    dest_suffix = suffix;
  }

  access_width = width_from_suffix(suffix);
  int dest_width = width_from_suffix(dest_suffix);

  if (memcmp(insn_pos, "cmp", 3) == 0 || memcmp(insn_pos, "test", 4) == 0 ||
      memcmp(insn_pos, "comi", 4) == 0 || memcmp(insn_pos, "ucomi", 5) == 0 ||
      memcmp(insn_pos, "vcomi", 5) == 0 || memcmp(insn_pos, "vucomi", 6) == 0 ||
      memcmp(insn_pos, "ptest", 5) == 0 || memcmp(insn_pos, "vptest", 6) == 0) {
    if (memcmp(insn_pos, "cmpxchg", 7) == 0) {
      return {.kind = MemoryAccessInformation::kCmpxchg,
              .result_reg = nullptr,
              .xmm_reg_index = -1,
              .access_width = access_width,
              .dest_width = dest_width,
              .extension = extension};
    }
    return {.kind = MemoryAccessInformation::kCmp,
            .result_reg = nullptr,
            .xmm_reg_index = -1,
            .access_width = access_width,
            .dest_width = dest_width,
            .extension = extension};
  }

  const char* comma1 = strchr(space_pos + 1, ',');
  if (comma1 == nullptr) {
    if (IsSingleOperandMulDiv(insn_pos, mnem_len)) {
      // Single-operand mul/imul/div/idiv reads memory and writes its result
      // into implicit destination registers: AX for 8-bit operations (leaving
      // RDX untouched), or DX:AX / EDX:EAX / RDX:RAX for 16/32/64-bit
      // operations.
      CHECK(space_pos[1] == '[' && space_pos[strlen(space_pos) - 1] == ']');
      return {.kind = MemoryAccessInformation::kRead,
              .result_reg = &regs.rax,
              .result_reg2 = (suffix == 'b') ? nullptr : &regs.rdx,
              .xmm_reg_index = -1,
              .access_width = access_width,
              .dest_width = (suffix == 'b') ? 2 : dest_width,
              .extension = extension};
    }
    if (IsSingleOperandNotNeg(insn_pos, mnem_len)) {
      // Single-operand not/neg performs an in-place memory read-modify-write
      // with no register destination.
      CHECK(space_pos[1] == '[' && space_pos[strlen(space_pos) - 1] == ']');
      return {.kind = MemoryAccessInformation::kWrite,
              .result_reg = nullptr,
              .xmm_reg_index = -1,
              .access_width = access_width,
              .dest_width = dest_width,
              .extension = extension};
    }
  }

  if (memcmp(insn_pos, "lddqu", 5) == 0 || memcmp(insn_pos, "vlddqu", 6) == 0) {
    access_width = 16;
  }

  // TODO(clemensb): Implement more instructions if necessary.
  auto match_mnem = [&](std::initializer_list<const char*> prefixes) {
    for (const char* prefix : prefixes) {
      if (memcmp(insn_pos, prefix, strlen(prefix)) == 0) return true;
    }
    return false;
  };
  if (!match_mnem({"mov",    "sub",    "add",   "imul", "mulx",   "muls",
                   "mulp",   "divs",   "divp",  "vmov", "or",     "xor",
                   "and",    "vcmp",   "vpcmp", "pcmp", "vadd",   "vsub",
                   "vmul",   "vdiv",   "padd",  "psub", "pmul",   "vor",
                   "vxor",   "vand",   "por",   "pxor", "pand",   "vpbroadcast",
                   "vpinsr", "vpextr", "vpmov", "pmov", "vshuf",  "pshuf",
                   "vunpck", "punpck", "vpack", "pack", "vblend", "pblend",
                   "lddqu",  "vlddqu"})) {
    FATAL("Not a recognized instruction: %s\n", insn_pos);
  }

  CHECK_NOT_NULL(comma1);
  const char* comma2 = strchr(comma1 + 1, ',');
  const char* comma3 = comma2 ? strchr(comma2 + 1, ',') : nullptr;
  CHECK_NULL(comma3 ? strchr(comma3 + 1, ',') : nullptr);

  bool mem_op_on_lhs = false;
  if (comma2 == nullptr) {
    // Two-operand instruction: op1, op2
    bool mem_op1 = space_pos[1] == '[';
    bool mem_op2 = comma1[1] == '[';
    CHECK_EQ(mem_op1, comma1[-1] == ']');
    CHECK_EQ(mem_op2, space_pos[strlen(space_pos) - 1] == ']');
    CHECK_EQ(1, mem_op1 + mem_op2);
    mem_op_on_lhs = mem_op1;
  } else if (comma3 == nullptr) {
    // Three-operand instruction: op1, op2, op3
    bool mem_op1 = space_pos[1] == '[';
    bool mem_op2 = comma1[1] == '[';
    bool mem_op3 = comma2[1] == '[';
    CHECK_EQ(mem_op1, comma1[-1] == ']');
    CHECK_EQ(mem_op2, comma2[-1] == ']');
    CHECK_EQ(mem_op3, space_pos[strlen(space_pos) - 1] == ']');
    CHECK_EQ(1, mem_op1 + mem_op2 + mem_op3);
    mem_op_on_lhs = mem_op1;
  } else {
    // Four-operand instruction: op1, op2, op3, op4
    bool mem_op1 = space_pos[1] == '[';
    bool mem_op2 = comma1[1] == '[';
    bool mem_op3 = comma2[1] == '[';
    bool mem_op4 = comma3[1] == '[';
    CHECK_EQ(mem_op1, comma1[-1] == ']');
    CHECK_EQ(mem_op2, comma2[-1] == ']');
    CHECK_EQ(mem_op3, comma3[-1] == ']');
    CHECK_EQ(mem_op4, space_pos[strlen(space_pos) - 1] == ']');
    CHECK_EQ(1, mem_op1 + mem_op2 + mem_op3 + mem_op4);
    mem_op_on_lhs = mem_op1;
  }

  if (mem_op_on_lhs) {
    return {.kind = MemoryAccessInformation::kWrite,
            .result_reg = nullptr,
            .xmm_reg_index = -1,
            .access_width = access_width,
            .dest_width = dest_width,
            .extension = extension};
  }

  const char* op = space_pos + 1;
  reg_value_type* matched_reg = ParseGPRegister(op, regs);
  if (matched_reg != nullptr) {
    reg_value_type* second_reg = nullptr;
    if (mnem_len == 5 && memcmp(insn_pos, "mulx", 4) == 0) {
      // BMI2 mulx writes both the first (high) and second (low) destination
      // registers; if both name the same register, only the high half is kept.
      CHECK(suffix == 'l' || suffix == 'q');
      CHECK_NOT_NULL(comma2);
      CHECK_NULL(comma3);
      second_reg = ParseGPRegister(comma1 + 1, regs);
      CHECK_NOT_NULL(second_reg);
      if (second_reg == matched_reg) second_reg = nullptr;
    }
    return {.kind = MemoryAccessInformation::kRead,
            .result_reg = matched_reg,
            .result_reg2 = second_reg,
            .xmm_reg_index = -1,
            .access_width = access_width,
            .dest_width = dest_width,
            .extension = extension};
  }

  if (op[0] == 'k' && op[1] >= '0' && op[1] <= '7' &&
      (op[2] == ',' || op[2] == ' ' || op[2] == '\0')) {
    int reg_num = op[1] - '0';
    return {.kind = MemoryAccessInformation::kRead,
            .result_reg = nullptr,
            .xmm_reg_index = -1,
            .k_reg_index = reg_num,
            .access_width = access_width,
            .dest_width = dest_width,
            .extension = extension};
  }

  if (memcmp(space_pos + 1, "xmm", 3) == 0 ||
      memcmp(space_pos + 1, "ymm", 3) == 0) {
    int reg_num = atoi(space_pos + 4);
    CHECK_LE(0, reg_num);
    CHECK_LE(reg_num, 15);
    return {.kind = MemoryAccessInformation::kRead,
            .result_reg = nullptr,
            .xmm_reg_index = reg_num,
            .access_width = access_width,
            .extension = extension};
  }

  FATAL("Could not read register name: %s", insn_pos);
}

}  // namespace v8

#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
