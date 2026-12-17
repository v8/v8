// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/sandbox/generated-code-validator.h"

#ifdef V8_ENABLE_GENERATED_CODE_VALIDATOR

#include "src/base/logging.h"
#include "src/base/ring-buffer.h"
#include "src/builtins/builtins.h"
#include "src/codegen/x64/register-x64.h"
#include "src/objects/code-inl.h"
#include "third_party/fadec/src/fadec.h"

namespace v8::internal {

namespace {

struct FdInstrFormatter {
  static std::string Format(const FdInstr& instr) {
    char formatted_instruction[128] = {'\0'};
    fd_format(&instr, formatted_instruction, 128);
    return formatted_instruction;
  }

  static size_t GetInstructionSize(const FdInstr& instr) {
    return FD_SIZE(&instr);
  }
};

}  // namespace

#define VALIDATOR_CHECK_WITH_INSTRUCTION(condition, message) \
  do {                                                       \
    if (V8_UNLIKELY(!(condition))) {                         \
      violations_reporter_.ReportViolationWithInstruction(   \
          pc, FdInstrFormatter::Format(instr), (message));   \
    }                                                        \
  } while (false)

class InstructionHandler {
  static_assert(kPtrComprCageBaseRegister != no_reg);
  static constexpr int cage_base_register = kPtrComprCageBaseRegister.code();
  static_assert(kRootRegister != no_reg);
  static constexpr int root_register = kRootRegister.code();
  static constexpr int kMaxOperands = 4;

  using ViolationsReporter = GeneratedCodeValidator::ViolationsReporter;
  using Utils = GeneratedCodeValidator::Utils;
  using State = GeneratedCodeValidator::State;
  using BoolValue = State::BoolValue;
  using JumpTableType = GeneratedCodeValidator::JumpTableType;
  using JumpTable = GeneratedCodeValidator::JumpTable;
  using AccessedJumpTable = GeneratedCodeValidator::AccessedJumpTable;
  using Graph = GeneratedCodeValidator::ControlFlowGraph<FdInstr>;
  using Node = Graph::Node;

  // Longest prefix preceding `jmp` in a jump-table sequence is `leaq` +
  // `movsxlq` + `addq` = 3 instructions.
  static constexpr uint8_t kMaxJumpTablePrefixLength = 3;

  struct DecodedInstruction {
    const uint8_t* pc;
    FdInstr instr;
  };

 public:
  InstructionHandler(Isolate* isolate, Tagged<Code> code,
                     ViolationsReporter& violations_reporter)
      : isolate_(isolate),
        code_(code),
        violations_reporter_(violations_reporter) {
    DCHECK_NE(code_->kind(), CodeKind::REGEXP);
  }

  void CheckStateDataFlowIndependent(const uint8_t* pc, const FdInstr& instr) {
    static_assert(kMaxOperands == (sizeof(instr.operands) / sizeof(FdOp)));
    CheckNoSegmentRegisters(pc, instr);
  }

  State UpdateState(const Node& node) {
    State state = node.input_state();
    const FdInstr& instr = node.instr();
    UpdateCageBaseRegisterState(instr, state);
    UpdateRootRegisterState(instr, state);
    return state;
  }

  void CheckState(const Node& node) {
    const uint8_t* pc = node.pc();
    const FdInstr& instr = node.instr();
    const State& state = node.input_state();
    CheckNoWritesToCageBaseRegister(pc, instr, state);
    CheckNoWritesToRootRegister(pc, instr, state);
  }

 private:
  void UpdateCageBaseRegisterState(const FdInstr& instr, State& state) {
    switch (FD_TYPE(&instr)) {
      case FDI_POP:
        if (IsCageBaseReg(instr, 0) &&
            (Utils::IsEntryCode(code_) || Utils::IsDeoptCode(code_))) {
          state.is_cage_base_reg_valid_ = BoolValue::kFalse;
        }
        break;
      case FDI_MOV:
        if (IsCageBaseReg(instr, 0) &&
            IsValidCageBaseRegInitialization(instr)) {
          state.is_cage_base_reg_valid_ = BoolValue::kTrue;
        }
        break;
      default:
        break;
    }
  }

  void UpdateRootRegisterState(const FdInstr& instr, State& state) {
    switch (FD_TYPE(&instr)) {
      case FDI_POP:
        if (IsRootReg(instr, 0) &&
            (Utils::IsEntryCode(code_) || Utils::IsDeoptCode(code_))) {
          state.is_root_reg_valid_ = BoolValue::kFalse;
        }
        break;
      case FDI_MOV:
      case FDI_MOVABS:
        if (IsRootReg(instr, 0) && Utils::IsEntryCode(code_)) {
          state.is_root_reg_valid_ = IsValidRootRegInitialization(instr)
                                         ? BoolValue::kTrue
                                         : BoolValue::kFalse;
        }
        break;
      default:
        break;
    }
  }

  // Verifies whether the instruction accesses the pointer compression cage base
  // register (r14) directly. The cage base register must remain read-only
  // across all generated code to preserve sandbox integrity and prevent pointer
  // corruption. This will not block using the case base register as a
  // base address for a memory operand.
  void CheckNoWritesToCageBaseRegister(const uint8_t* pc, const FdInstr& instr,
                                       const State& state) {
    switch (FD_TYPE(&instr)) {
      // Cmp is used to assert that a register holds a heap object in the main
      // cage.
      case FDI_CMP:
      // Add and sub instructions are used for decompressing and compressing
      // sandboxed pointers.
      case FDI_ADD:
      case FDI_SUB:
      // Or and Add instructions are used for decompressing tagged pointers.
      case FDI_OR:
        // Check that the target is not the cage base register.
        if (!IsCageBaseReg(instr, 0)) {
          return;
        }
        break;
      // Push is used by entry and deopt builtins to save the cage
      // base register's value in C++ code.
      case FDI_PUSH:
        // Push isn't updating any registers.
        DCHECK_IMPLIES(IsCageBaseReg(instr, 0),
                       Utils::IsEntryCode(code_) || Utils::IsDeoptCode(code_));
        return;
      // Push is used by entry and deopt builtins to restore the cage
      // base register's value in C++ code.
      case FDI_POP:
        if (IsCageBaseReg(instr, 0) &&
            (Utils::IsEntryCode(code_) || Utils::IsDeoptCode(code_))) {
          // TODO(523128533): verify the popped value is the same as the
          // previously pushed value. E.g. track changes to stack register and
          // check that push and pop operate on the same offset (assuming calls
          // don't violate it).
          // TODO(523128533): Deopt builtins save and restore the cage base
          // register so that the deoptimizer can update register values as
          // needed. Since the cage base register is callee saved and should not
          // change, can we avoid saving and restoring it?
          return;
        }
        break;
      // Mov is used by entry builtins to initialize the cage base register.
      // This instructions should only appear once per entry builtin.
      case FDI_MOV:
        if (!IsCageBaseReg(instr, 0)) {
          return;
        }
        VALIDATOR_CHECK_WITH_INSTRUCTION(
            state.is_cage_base_reg_valid_ == BoolValue::kFalse,
            "Instruction overwrites a valid cage base register");
        if (IsValidCageBaseRegInitialization(instr)) {
          VALIDATOR_CHECK_WITH_INSTRUCTION(
              state.is_root_reg_valid_ == BoolValue::kTrue,
              "Cage base register initialization uses invalid root register");
          return;
        }
        break;
      default:
        // All other cases are not expected to accesses the cage base register
        // directly and fall through to the generic handling below.
        break;
    }

    // Check that no operand is the cage base register.
    for (int i = 0; i < kMaxOperands; i++) {
      VALIDATOR_CHECK_WITH_INSTRUCTION(
          !IsCageBaseReg(instr, i),
          std::format("Instruction accesses cage bage register at operand {0}",
                      i));
    }
  }

  // Verifies whether the instruction writes to the root register (r13)
  // directly. The root register must remain read-only across all generated code
  // to preserve sandbox integrity and prevent pointer corruption. This will not
  // block using the root register as a base address for a memory operand.
  void CheckNoWritesToRootRegister(const uint8_t* pc, const FdInstr& instr,
                                   const State& state) {
    switch (FD_TYPE(&instr)) {
      // Push is used by entry and deopt builtins to save the root register's
      // value in C++ code.
      case FDI_PUSH:
        // Push isn't updating any registers.
        DCHECK_IMPLIES(IsRootReg(instr, 0),
                       Utils::IsEntryCode(code_) || Utils::IsDeoptCode(code_));
        return;
      // Pop is used by entry and deopt builtins to restore the root register's
      // value in C++ code.
      case FDI_POP:
        // TODO(523128533): verify the popped value is the same as the
        // previously pushed value. E.g. track changes to stack register and
        // check that push and pop operate on the same offset (assuming calls
        // don't violate it).
        // TODO(523128533): Deopt builtins save and restore the root
        // register so that the deoptimizer can update register values as
        // needed. Since the root register is callee saved and should not
        // change, can we avoid saving and restoring it?
        if (IsRootReg(instr, 0) &&
            (Utils::IsEntryCode(code_) || Utils::IsDeoptCode(code_))) {
          return;
        }
        break;
      // Mov is used by entry builtins to initialize the root register.
      case FDI_MOV:
      case FDI_MOVABS:
        if (!IsRootReg(instr, 0)) {
          return;
        }
        VALIDATOR_CHECK_WITH_INSTRUCTION(
            state.is_root_reg_valid_ == BoolValue::kFalse,
            "Instruction overwrites a valid root register");
        if (IsValidRootRegInitialization(instr)) {
          return;
        }
        break;
      default:
        // All other cases are not expected to accesses the root register
        // directly and fall through to the generic handling below.
        break;
    }

    // Check that no operand is the cage base register or the root register.
    for (int i = 0; i < kMaxOperands; i++) {
      VALIDATOR_CHECK_WITH_INSTRUCTION(
          !IsRootReg(instr, i),
          std::format("Instruction accesses root register at operand {0}", i));
    }
  }

  // Verifies that the instruction does not use segment override prefixes or
  // segment register operands. V8 executes in a flat 64-bit address space where
  // segmentation is unused; manipulating segment registers is either privileged
  // or reserved for OS/runtime thread-local storage (TLS) and can be used to
  // escape the sandbox.
  void CheckNoSegmentRegisters(const uint8_t* pc, const FdInstr& instr) {
    VALIDATOR_CHECK_WITH_INSTRUCTION(FD_SEGMENT(&instr) == FD_REG_NONE,
                                     "Instruction uses a segment register");
    for (int i = 0; i < kMaxOperands; ++i) {
      VALIDATOR_CHECK_WITH_INSTRUCTION(
          !(FD_OP_TYPE(&instr, i) == FD_OT_REG &&
            FD_OP_REG_TYPE(&instr, i) == FD_RT_SEG),
          std::format("Instruction uses a segment register at operand {0}", i));
    }
  }

  static bool IsExpectedReg(const FdInstr& instr, int op_idx,
                            int expected_reg) {
    return FD_OP_TYPE(&instr, op_idx) == FD_OT_REG &&
           (FD_OP_REG_TYPE(&instr, op_idx) == FD_RT_GPL ||
            FD_OP_REG_TYPE(&instr, op_idx) == FD_RT_GPH) &&
           FD_OP_REG(&instr, op_idx) == expected_reg;
  }

  static bool IsRootReg(const FdInstr& instr, int op_idx) {
    return IsExpectedReg(instr, op_idx, root_register);
  }

  static bool IsCageBaseReg(const FdInstr& instr, int op_idx) {
    return IsExpectedReg(instr, op_idx, cage_base_register);
  }

  static bool IsExpectedMemoryOperand(const FdInstr& instr, int op_idx,
                                      int base, int index, int scale,
                                      int displacement) {
    return (FD_OP_TYPE(&instr, op_idx) == FD_OT_MEM) &&
           (FD_OP_BASE(&instr, op_idx) == base) &&
           (FD_OP_INDEX(&instr, op_idx) == index) &&
           (FD_OP_SCALE(&instr, op_idx) == scale) &&
           (FD_OP_DISP(&instr, op_idx) == displacement);
  }

  bool IsValidCageBaseRegInitialization(const FdInstr& instr) const {
    DCHECK(IsCageBaseReg(instr, 0));
    return Utils::IsEntryCode(code_) && (FD_TYPE(&instr) == FDI_MOV) &&
           IsExpectedMemoryOperand(instr, 1, root_register, FD_REG_NONE, 0,
                                   IsolateData::cage_base_offset());
  }

  bool IsValidRootRegInitialization(const FdInstr& instr) const {
    DCHECK(IsRootReg(instr, 0));
    if (!Utils::IsEntryCode(code_)) {
      return false;
    }
    switch (FD_TYPE(&instr)) {
      case FDI_MOVABS: {
        DCHECK_EQ(FD_OT_IMM, FD_OP_TYPE(&instr, 1));
        const int64_t imm_value = FD_OP_IMM(&instr, 1);
        return static_cast<const uint64_t>(imm_value) ==
               ExternalReference::isolate_root(isolate_).raw();
      }
      case FDI_MOV:
        // Assumes builtins receive the correct value as their first
        // argument.
        return (code_->kind() == CodeKind::BUILTIN) &&
               IsExpectedReg(instr, 1, kCArgRegs[0].code());
      default:
        UNREACHABLE();
    }
  }

 public:
  struct ControlFlowInfo {
    base::SmallVector<const uint8_t*, 2> successors;
    std::optional<AccessedJumpTable> jump_table;
  };

  // TODO(523128533): Handle indirect calls and tail calls.
  ControlFlowInfo AnalyzeControlFlow(const uint8_t* pc, const FdInstr& instr,
                                     const uint8_t* next_pc) {
    bool falls_through = true;
    const uint8_t* jump_target = nullptr;
    std::optional<AccessedJumpTable> jump_table;
    switch (FD_TYPE(&instr)) {
      // Unconditional jumps.
      case FDI_JMP:
        falls_through = false;
        if (FD_OP_TYPE(&instr, 0) == FD_OT_OFF) {
          jump_target = pc + FD_SIZE(&instr) + FD_OP_IMM(&instr, 0);
        } else {
          jump_table = TryMatchJumpTable(pc, instr);
          // TODO(523128533): Handle non-jump-table indirect jumps.
        }
        break;
      case FDI_JMPF:
        // TODO(523128533): Handle indirect jumps.
        falls_through = false;
        break;
      // Conditional direct jumps.
      case FDI_JA:
      case FDI_JBE:
      case FDI_JC:
      case FDI_JCXZ:
      case FDI_JG:
      case FDI_JGE:
      case FDI_JL:
      case FDI_JLE:
      case FDI_JNC:
      case FDI_JNO:
      case FDI_JNP:
      case FDI_JNS:
      case FDI_JNZ:
      case FDI_JO:
      case FDI_JP:
      case FDI_JS:
      case FDI_JZ:
      case FDI_LOOP:
      case FDI_LOOPNZ:
      case FDI_LOOPZ:
        DCHECK_EQ(FD_OP_TYPE(&instr, 0), FD_OT_OFF);
        jump_target = pc + FD_SIZE(&instr) + FD_OP_IMM(&instr, 0);
        break;
      // Return instructions.
      case FDI_RET:
      case FDI_RETF:
      case FDI_IRET:
      case FDI_UIRET:
      case FDI_ERETS:
      case FDI_ERETU:
      case FDI_SYSRET:
      case FDI_SYSEXIT:
      case FDI_RSM:
      case FDI_SEAMRET:
        falls_through = false;
        break;
      // Call instructions are treated as non-control-flow to keep the graph
      // intra-procedural.
      // TODO(523128533): Properly handle calls, including handling of register
      // values across calls.
      case FDI_CALL:
      case FDI_CALLF:
        DCHECK(falls_through);
        break;
      default:
        break;
    }
    base::SmallVector<const uint8_t*, 2> successors;
    if (falls_through && next_pc != nullptr) {
      successors.push_back(next_pc);
    }
    if (jump_target != nullptr && (!falls_through || jump_target != next_pc)) {
      successors.push_back(jump_target);
    }
    recent_instructions_.Push({pc, instr});
    return {std::move(successors), jump_table};
  }

 private:
  const DecodedInstruction* GetPreviousContiguous(
      size_t reverse_index, const uint8_t* expected_end_pc) const {
    const DecodedInstruction* entry = recent_instructions_.Get(reverse_index);
    if (entry == nullptr ||
        entry->pc + FD_SIZE(&entry->instr) != expected_end_pc) {
      return nullptr;
    }
    return entry;
  }

  static bool IsReg64(const FdInstr& instr, int op_idx) {
    return FD_OP_TYPE(&instr, op_idx) == FD_OT_REG &&
           FD_OP_REG_TYPE(&instr, op_idx) == FD_RT_GPL &&
           FD_OP_SIZE(&instr, op_idx) == kSystemPointerSize;
  }

  // LINT.IfChange(TryMatchJumpTable)
  static std::optional<const uint8_t*> TryMatchLeaRip(
      const DecodedInstruction* entry, int table_reg) {
    if (entry == nullptr) {
      // Bail out if there is no contiguous instruction at the expected `leaq`
      // position.
      return std::nullopt;
    }
    const FdInstr& instr = entry->instr;
    if (FD_TYPE(&instr) == FDI_LEA &&
        FD_ADDRSIZE(&instr) == kSystemPointerSize && IsReg64(instr, 0) &&
        FD_OP_REG(&instr, 0) == table_reg &&
        FD_OP_TYPE(&instr, 1) == FD_OT_MEM &&
        FD_OP_BASE(&instr, 1) == FD_REG_IP &&
        FD_OP_INDEX(&instr, 1) == FD_REG_NONE) {
      return entry->pc + FD_SIZE(&instr) + FD_OP_DISP(&instr, 1);
    }
    // Bail out if the instruction is not `leaq <table_reg>, [rip + disp32]`.
    return std::nullopt;
  }

  static bool HasPrefixBeforeOpcode(const uint8_t* pc, const FdInstr& instr,
                                    uint8_t prefix, uint8_t opcode) {
    const size_t size = FD_SIZE(&instr);
    for (size_t i = 0; i < size; ++i) {
      if (pc[i] == opcode) {
        return false;
      }
      if (pc[i] == prefix) {
        return true;
      }
    }
    UNREACHABLE();
  }

  std::optional<AccessedJumpTable> TryMatchJumpTable(
      const uint8_t* pc, const FdInstr& instr) const {
    DCHECK_EQ(FD_TYPE(&instr), FDI_JMP);
    DCHECK_NE(FD_OP_TYPE(&instr, 0), FD_OT_OFF);

    // `fadec` decodes `JMP r/m64` (`FF /4`) with Intel's `F64` semantics,
    // reporting `FD_OP_SIZE == 8` even when a `0x66` operand-size override
    // prefix is present, whereas AMD64 executes `66 FF /4` as a 16-bit jump.
    // Reject any `0x66` prefix before the `0xFF` opcode.
    static constexpr uint8_t kOperandSizeOverridePrefix = 0x66;
    static constexpr uint8_t kIndirectJmpOpcode = 0xFF;
    if (HasPrefixBeforeOpcode(pc, instr, kOperandSizeOverridePrefix,
                              kIndirectJmpOpcode)) {
      return std::nullopt;
    }

    // Pattern 1 (`MacroAssembler::Switch` and non-builtin
    // `CodeGenerator::AssembleArchTableSwitch`):
    //   leaq <table_reg>, [rip + disp32]
    //   jmp  [<table_reg> + <idx_reg> * 8]
    if (FD_OP_TYPE(&instr, 0) == FD_OT_MEM) {
      const int table_reg = FD_OP_BASE(&instr, 0);
      const int index_reg = FD_OP_INDEX(&instr, 0);
      if (FD_ADDRSIZE(&instr) == kSystemPointerSize &&
          FD_OP_SIZE(&instr, 0) == kSystemPointerSize &&
          table_reg != FD_REG_NONE && table_reg != FD_REG_IP &&
          index_reg != FD_REG_NONE && table_reg != index_reg &&
          FD_OP_SCALE(&instr, 0) == kSystemPointerSizeLog2 &&
          FD_OP_DISP(&instr, 0) == 0) {
        const DecodedInstruction* prev1 = GetPreviousContiguous(0, pc);
        if (std::optional<const uint8_t*> table_addr =
                TryMatchLeaRip(prev1, table_reg)) {
          return AccessedJumpTable{.table = {.address = *table_addr,
                                             .type = JumpTableType::kAbsolute},
                                   .prefix_start_pc = prev1->pc,
                                   .index_reg = index_reg};
        }
      }
      // Bail out if the memory `jmp` operand is not `[<table_reg> + <idx_reg> *
      // 8]` (with distinct GPRs) preceded by `leaq <table_reg>, [rip +
      // disp32]`.
      return std::nullopt;
    }

    // Pattern 2 (table-relative 32-bit offsets; builtin
    // `CodeGenerator::AssembleArchTableSwitch`):
    //   leaq    <table_reg>, [rip + disp32]
    //   movsxlq <offset_reg>, [<table_reg> + <idx_reg> * 4]
    //   addq    <offset_reg>, <table_reg>
    //   jmp     <offset_reg>
    static constexpr int kInt32SizeLog2 = 2;
    if (IsReg64(instr, 0)) {
      const int target_reg = FD_OP_REG(&instr, 0);
      const DecodedInstruction* prev1 = GetPreviousContiguous(0, pc);
      if (prev1 == nullptr) {
        // Bail out if there is no contiguous instruction immediately before
        // `jmp`.
        return std::nullopt;
      }
      const FdInstr& add_instr = prev1->instr;
      if (FD_TYPE(&add_instr) != FDI_ADD || !IsReg64(add_instr, 0) ||
          FD_OP_REG(&add_instr, 0) != target_reg || !IsReg64(add_instr, 1)) {
        // Bail out if the instruction preceding `jmp <target_reg>` is not a
        // 64-bit register-to-register `addq` writing to `<target_reg>`.
        return std::nullopt;
      }
      const int add_rhs_reg = FD_OP_REG(&add_instr, 1);
      if (add_rhs_reg == target_reg) {
        // Bail out if `addq` adds a register to itself: `<offset_reg>` and
        // `<table_reg>` must be distinct so `movsxlq` does not clobber
        // `<table_reg>`.
        return std::nullopt;
      }

      const DecodedInstruction* prev2 = GetPreviousContiguous(1, prev1->pc);
      if (prev2 == nullptr) {
        // Bail out if there is no contiguous instruction immediately before
        // `addq`.
        return std::nullopt;
      }
      const FdInstr& movsx_instr = prev2->instr;
      if (FD_TYPE(&movsx_instr) != FDI_MOVSX ||
          FD_ADDRSIZE(&movsx_instr) != kSystemPointerSize ||
          !IsReg64(movsx_instr, 0) ||
          FD_OP_TYPE(&movsx_instr, 1) != FD_OT_MEM ||
          FD_OP_SIZE(&movsx_instr, 1) != kInt32Size ||
          FD_OP_SCALE(&movsx_instr, 1) != kInt32SizeLog2 ||
          FD_OP_DISP(&movsx_instr, 1) != 0 ||
          FD_OP_INDEX(&movsx_instr, 1) == FD_REG_NONE) {
        // Bail out if the instruction preceding `addq` is not `movsxlq
        // <offset_reg>, [<table_reg> + <idx_reg> * 4]`.
        return std::nullopt;
      }
      const int offset_reg = FD_OP_REG(&movsx_instr, 0);
      const int table_reg = FD_OP_BASE(&movsx_instr, 1);
      const int index_reg = FD_OP_INDEX(&movsx_instr, 1);
      if (table_reg == index_reg) {
        // Bail out if `<table_reg>` and `<idx_reg>` alias, as the preceding
        // `leaq` into `<table_reg>` would have overwritten `<idx_reg>`.
        return std::nullopt;
      }
      // Verify that `addq` adds `<table_reg>` (verified below via
      // `TryMatchLeaRip` to hold the RIP-relative table address) into
      // `<offset_reg>` (the table-relative 32-bit offset loaded by `movsxlq`).
      if (offset_reg == target_reg && table_reg == add_rhs_reg) {
        const DecodedInstruction* prev3 = GetPreviousContiguous(2, prev2->pc);
        if (std::optional<const uint8_t*> table_addr =
                TryMatchLeaRip(prev3, table_reg)) {
          return AccessedJumpTable{.table = {.address = *table_addr,
                                             .type = JumpTableType::kRelative},
                                   .prefix_start_pc = prev3->pc,
                                   .index_reg = index_reg};
        }
      }
      // Bail out if `addq` does not combine `<table_reg>` and `<offset_reg>` or
      // is not preceded by `leaq <table_reg>, [rip + disp32]`.
      return std::nullopt;
    }

    // Bail out if `jmp` does not match any supported jump-table dispatch
    // pattern.
    return std::nullopt;
  }
  // clang-format off
  // LINT.ThenChange(
  //   /src/codegen/x64/macro-assembler-x64.cc:SwitchJumpTable,
  //   /src/compiler/backend/x64/code-generator-x64.cc:TableSwitch)
  // clang-format on

  Isolate* const isolate_;
  const Tagged<Code> code_;
  ViolationsReporter& violations_reporter_;
  base::RingBuffer<DecodedInstruction, kMaxJumpTablePrefixLength>
      recent_instructions_;
};

// static
size_t GeneratedCodeValidator::EstimateInstructionCount(Tagged<Code> code) {
  static constexpr size_t kAverageInstructionSize = 4;
  return code->instruction_size() / kAverageInstructionSize;
}

void GeneratedCodeValidator::ValidateImpl(Isolate* isolate, Tagged<Code> code) {
  const uint8_t* const code_start =
      reinterpret_cast<const uint8_t*>(code->instruction_start());
  const uint8_t* const code_end = code_start + code->instruction_size();

  ViolationsReporter reporter(code);
  InstructionHandler instruction_handler(isolate, code, reporter);
  ControlFlowGraph<FdInstr> graph(code);

  InstructionIteratorSkippingData it(code, reporter);

  while (!it.IsDone()) {
    const uint8_t* pc = it.GetCurrent();
    FdInstr instr;
    size_t remaining_length = code_end - pc;
    int res = fd_decode(pc, remaining_length, 64, 0, &instr);
    if (res < 0) {
      static constexpr size_t kMaxInstructionSize = 15;
      reporter.ReportDisassemblyFailed(
          pc, std::min(remaining_length, kMaxInstructionSize));
      return;
    }
    DCHECK_LE(res, remaining_length);
    if (v8_flags.validate_generated_code_include_code) {
      reporter.RecordDisassembledInstruction(pc, res,
                                             FdInstrFormatter::Format(instr));
    }
    instruction_handler.CheckStateDataFlowIndependent(pc, instr);
    it.Advance(res);
    const uint8_t* next_pc = it.IsDone() ? nullptr : it.GetCurrent();
    auto [successors, jump_table] =
        instruction_handler.AnalyzeControlFlow(pc, instr, next_pc);
    graph.AddNode(pc, instr, std::move(successors), jump_table);
  }

  std::vector<JumpTable> resolved_jump_tables =
      graph.ResolveJumpTables(reporter);
  VerifyJumpTables(it.skipped_jump_tables(), resolved_jump_tables, reporter);
  if (reporter.has_violations()) {
    return;
  }
  graph.Validate(instruction_handler);
}

}  // namespace v8::internal

#undef VALIDATOR_CHECK_WITH_INSTRUCTION

#endif  // V8_ENABLE_GENERATED_CODE_VALIDATOR
