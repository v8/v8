// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/sandbox/generated-code-validator.h"

#ifdef V8_ENABLE_GENERATED_CODE_VALIDATOR

#include <algorithm>
#include <queue>

#include "absl/container/flat_hash_set.h"
#include "src/codegen/assembler-arch.h"
#include "src/codegen/reloc-info-inl.h"
#include "src/objects/code-inl.h"
#include "src/objects/code-kind.h"
#include "src/sandbox/isolate-inl.h"

namespace v8::internal {

namespace {
bool ShouldValidateCode(Tagged<Code> code) {
  // REGEXP code doesn't follow the V8 ABI and instead uses standard C ABI.
  return v8_flags.validate_generated_code && code->has_instruction_stream() &&
         code->kind() != CodeKind::REGEXP;
}

bool IsConstantPoolAt(const uint8_t* pc) {
#if V8_TARGET_ARCH_ARM64
  // `Instruction` is an empty, stateless wrapper class that reads the 32-bit
  // instruction word at `this` via `base::ReadUnalignedValue<Instr>`.
  return Assembler::IsConstantPoolAt(Instruction::Cast(pc));
#else
  return false;
#endif
}

int ComputeConstantPoolSkipSize(int pool_size) {
  CHECK_GT(pool_size, 0);
  static constexpr int kConstantSize = 4;
  return kConstantSize *
         (pool_size + 1);  // +1 to account for the marker or fence instruction
}

std::optional<JumpTableInfoIterator> CreateJumpTableInfoIterator(
    Tagged<Code> code) {
  static_assert(V8_JUMP_TABLE_INFO_BOOL);
  if (!code->has_jump_table_info()) {
    return std::nullopt;
  }
  return std::make_optional<JumpTableInfoIterator>(
      code->jump_table_info(), code->jump_table_info_size());
}

std::optional<RelocIterator> CreateInternalReferenceRelocIterator(
    Tagged<Code> code) {
  if (!code->has_instruction_stream()) {
    return std::nullopt;
  }
  return std::make_optional<RelocIterator>(
      code, RelocInfo::ModeMask(RelocInfo::INTERNAL_REFERENCE));
}

bool IsInternalCodeReference(RelocInfo* rinfo, const uint8_t* code_start,
                             const uint8_t* code_end) {
  const uint8_t* target =
      reinterpret_cast<const uint8_t*>(rinfo->target_internal_reference());
  return target >= code_start && target < code_end;
}
}  // namespace

#define VALIDATOR_CHECK(condition, reporter, pc, message) \
  do {                                                    \
    if (V8_UNLIKELY(!(condition))) {                      \
      (reporter).ReportViolation((pc), (message));        \
    }                                                     \
  } while (false)

// static
void GeneratedCodeValidator::Validate(Isolate* isolate, Tagged<Code> code) {
  if (!ShouldValidateCode(code)) {
    return;
  }

  DCHECK(!IsValidated(code));

  ValidateImpl(isolate, code);

  code->instruction_stream()->SetValidated();
}

// static
bool GeneratedCodeValidator::IsValidated(Tagged<Code> code) {
  if (!ShouldValidateCode(code)) {
    return true;
  }
  return code->instruction_stream()->IsValidated();
}

GeneratedCodeValidator::InstructionIteratorSkippingData::
    InstructionIteratorSkippingData(Tagged<Code> code,
                                    ViolationsReporter& violations_reporter)
    : start_(reinterpret_cast<const uint8_t*>(code->instruction_start())),
      end_(start_ + code->instruction_size()),
      current_(start_),
      violations_reporter_(violations_reporter),
      jump_table_info_it_(CreateJumpTableInfoIterator(code)),
      reloc_it_(CreateInternalReferenceRelocIterator(code)),
      disasm_(converter_) {
  SkipCheck();
}

void GeneratedCodeValidator::InstructionIteratorSkippingData::Advance(
    int instruction_size) {
  DCHECK(!IsDone());
  DCHECK_GT(instruction_size, 0);
  DCHECK(!IsConstantPoolAt(current_));
  int inline_data_size =
      disasm_.ConstantPoolSizeAt(const_cast<uint8_t*>(current_));
  if (inline_data_size > 0) {
    // On ARM64 simulator builds, `Assembler::debug()` (used by `ASM_LOCATION`)
    // and `CallPrintf` emit an executable `hlt` instruction followed by inline
    // data and a fence instruction. `ConstantPoolSizeAt` returns the size (in
    // 4-byte words) of the `hlt` instruction and inline data, excluding the
    // trailing fence.
    current_ += ComputeConstantPoolSkipSize(inline_data_size);
  } else {
    current_ += instruction_size;
  }
  SkipCheck();
}

void GeneratedCodeValidator::InstructionIteratorSkippingData::SkipCheck() {
  while (!IsDone()) {
    if (jump_table_info_it_) {
      uint32_t offset = static_cast<uint32_t>(current_ - start_);
      if (jump_table_info_it_->HasCurrent() &&
          (jump_table_info_it_->GetPCOffset() < offset)) {
        violations_reporter_.ReportViolation(
            current_, "Instruction overlaps relative jump table");
        while (jump_table_info_it_->HasCurrent() &&
               (jump_table_info_it_->GetPCOffset() < offset)) {
          jump_table_info_it_->Next();
        }
      }
      if (jump_table_info_it_->HasCurrent() &&
          (jump_table_info_it_->GetPCOffset() == offset)) {
        // `JumpTableInfo` yields one entry per 4-byte relative jump-table slot
        // and carries no boundary marker when multiple relative jump tables are
        // emitted back-to-back (e.g. in `CodeGenerator::FinalizeCode`).
        // Aggregate all contiguous entries so we advance past the entire
        // jump-table region in one step and record a single contiguous span for
        // post-disassembly verification.
        const uint8_t* range_start = current_;
        size_t entry_count = 0;
        do {
          if (end_ - current_ < JumpTableInfoEntry::kTargetSize) {
            violations_reporter_.ReportViolation(
                current_, "Relative jump table extends past end of code");
            current_ = end_;
            return;
          }
          current_ += JumpTableInfoEntry::kTargetSize;
          offset += JumpTableInfoEntry::kTargetSize;
          ++entry_count;
          jump_table_info_it_->Next();
        } while (!IsDone() && jump_table_info_it_->HasCurrent() &&
                 (jump_table_info_it_->GetPCOffset() == offset));
        RecordSkippedJumpTable(
            {range_start, entry_count, JumpTableType::kRelative});
        continue;
      }
    }

    if (reloc_it_) {
      Address current_addr = reinterpret_cast<Address>(current_);
      if (!reloc_it_->done() && (reloc_it_->rinfo()->pc() < current_addr)) {
        violations_reporter_.ReportViolation(
            current_, "Instruction overlaps absolute jump table");
        while (!reloc_it_->done() &&
               (reloc_it_->rinfo()->pc() < current_addr)) {
          reloc_it_->next();
        }
      }
      if (!reloc_it_->done() && (reloc_it_->rinfo()->pc() == current_addr)) {
        // Absolute jump tables (`dcptr` on arm64, `dq` on x64) are recorded via
        // `RelocInfo::INTERNAL_REFERENCE` rather than `JumpTableInfo`, with one
        // reloc entry per pointer-sized slot and no boundary marker between
        // back-to-back tables. Aggregate all contiguous internal code
        // references so we skip the entire jump-table region in one step and
        // record a single span for post-disassembly verification.
        const uint8_t* range_start = current_;
        size_t entry_count = 0;
        do {
          if (end_ - current_ < kSystemPointerSize) {
            violations_reporter_.ReportViolation(
                current_, "Absolute jump table extends past end of code");
            current_ = end_;
            return;
          }
          VALIDATOR_CHECK(
              IsInternalCodeReference(reloc_it_->rinfo(), start_, end_),
              violations_reporter_, current_,
              "Absolute jump table entry targets out-of-bounds PC");
          current_ += kSystemPointerSize;
          current_addr += kSystemPointerSize;
          ++entry_count;
          reloc_it_->next();
        } while (!IsDone() && !reloc_it_->done() &&
                 (reloc_it_->rinfo()->pc() == current_addr));
        RecordSkippedJumpTable(
            {range_start, entry_count, JumpTableType::kAbsolute});
        continue;
      }
    }

    if (IsConstantPoolAt(current_)) {
      int pool_size =
          disasm_.ConstantPoolSizeAt(const_cast<uint8_t*>(current_));
      current_ += ComputeConstantPoolSkipSize(pool_size);
      continue;
    }

    // Found an instruction that should not be skipped.
    break;
  }
}

void GeneratedCodeValidator::InstructionIteratorSkippingData::
    RecordSkippedJumpTable(JumpTable table) {
  DCHECK_GT(table.size, 0);
  skipped_jump_tables_.push_back(table);
}

GeneratedCodeValidator::ViolationsReporter::ViolationsReporter(
    Tagged<Code> code)
    : code_(code),
      code_start_(reinterpret_cast<const uint8_t*>(code->instruction_start())) {
}

GeneratedCodeValidator::ViolationsReporter::~ViolationsReporter() {
  PrintEpilogueIfNeeded();
}

void GeneratedCodeValidator::ViolationsReporter::ReportDisassemblyFailed(
    const uint8_t* pc, size_t max_instruction_size) {
  if (v8_flags.validate_generated_code_include_code) {
    RecordDisassembledInstruction(pc, max_instruction_size, "???");
  }
  ReportViolation(pc, "Failed to disassemble invalid instruction.");
}

void GeneratedCodeValidator::ViolationsReporter::ReportViolationWithInstruction(
    const uint8_t* pc, std::string instr, std::string error) {
  ReportViolation(pc, error + ": " + instr);
}

void GeneratedCodeValidator::ViolationsReporter::RecordDisassembledInstruction(
    const uint8_t* pc, size_t instruction_size, std::string instr) {
  DCHECK(v8_flags.validate_generated_code_include_code);
  DCHECK_GT(instruction_size, 0);
  // Print offset in the instruction stream.
  disassembled_instructions_ << "\t" << AsHex(pc - code_start_, 8, true)
                             << "\t";
  // Print raw bytes (with padding if needed).
  for (size_t i = 0; i < instruction_size; ++i) {
    disassembled_instructions_ << AsHex(pc[i], 2, false);
  }
  static constexpr size_t kMaxInstructionSizeForPadding = 8;
  static constexpr char kInstructionPadding[] =
      "              ";  // 14 whitespaces
  if (kMaxInstructionSizeForPadding > instruction_size) {
    disassembled_instructions_.write(
        kInstructionPadding,
        (kMaxInstructionSizeForPadding - instruction_size) * 2);
  }
  // Print disassembled instruction.
  disassembled_instructions_ << "\t" << instr << "\n";
}

namespace {

static constexpr char kGeneratedCodeValidatorTag[] =
    "[Generated code validator]";

std::string GetCodeName(Tagged<Code> code) {
  if (code->is_builtin()) {
    return Builtins::name(code->builtin_id());
  }
  if (code->uses_deoptimization_data()) {
    Tagged<DeoptimizationData> data = code->deoptimization_data();
    if (data->length().value() > 0) {
      std::unique_ptr<char[]> debug_name =
          data->GetSharedFunctionInfo()->DebugNameCStr();
      std::string name(debug_name.get());
      for (char& c : name) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
          c = '_';
        }
      }
      return name;
    }
  }
  return "unknown method";
}

}  // namespace

void GeneratedCodeValidator::ViolationsReporter::ReportViolation(
    const uint8_t* pc, std::string error) {
  PrintPrologueIfNeeded();
  v8::base::OS::PrintError("%s Offset %.8zx: %s\n", kGeneratedCodeValidatorTag,
                           pc - code_start_, error.c_str());
}

void GeneratedCodeValidator::ViolationsReporter::PrintPrologueIfNeeded() {
  if (violations_found_) {
    // Prologue have already been printed.
    return;
  }
  v8::base::OS::PrintError("%s Violations found for %s compiled at tier %s:\n",
                           kGeneratedCodeValidatorTag,
                           GetCodeName(code_).c_str(),
                           CodeKindToString(code_->kind()));
  violations_found_ = true;
}

void GeneratedCodeValidator::ViolationsReporter::PrintEpilogueIfNeeded() {
  if (!violations_found_) {
    return;
  }

  DCHECK_IMPLIES(!v8_flags.validate_generated_code_include_code,
                 disassembled_instructions_.str().empty());
  if (v8_flags.validate_generated_code_include_code) {
    v8::base::OS::PrintError("%s Disassembled code is:\n%s",
                             kGeneratedCodeValidatorTag,
                             disassembled_instructions_.str().c_str());
  }

  if (v8_flags.validate_generated_code_non_fatal) {
    return;
  }
  FATAL("Generated code validation failed. See stderr output for violations.");
}

// static
bool GeneratedCodeValidator::Utils::IsEntryCode(const Tagged<Code> code) {
  switch (code->kind()) {
#if V8_ENABLE_WEBASSEMBLY
    case CodeKind::C_WASM_ENTRY:
#endif  // V8_ENABLE_WEBASSEMBLY
    case CodeKind::FOR_TESTING:
      return true;
    case CodeKind::BUILTIN:
      DCHECK(code->is_builtin());
      static constexpr Builtin entry_builtins[] = {
          Builtin::kJSEntry, Builtin::kJSConstructEntry,
          Builtin::kJSRunMicrotasksEntry, Builtin::kJSBuiltinEntry};
      return std::find(std::begin(entry_builtins), std::end(entry_builtins),
                       code->builtin_id()) != std::end(entry_builtins);
    default:
      return false;
  }
}

// static
bool GeneratedCodeValidator::Utils::IsDeoptCode(const Tagged<Code> code) {
  static constexpr Builtin entry_builtins[] = {
      Builtin::kDeoptimizationEntry_Eager, Builtin::kDeoptimizationEntry_Lazy,
      Builtin::kDeoptimizationEntry_LazyAfterFastCall};
  return code->is_builtin() &&
         std::find(std::begin(entry_builtins), std::end(entry_builtins),
                   code->builtin_id()) != std::end(entry_builtins);
}

// static
GeneratedCodeValidator::State GeneratedCodeValidator::State::CreateNewState(
    const Tagged<Code> code) {
  const BoolValue initial_reg_state =
      Utils::IsEntryCode(code) ? BoolValue::kFalse : BoolValue::kTrue;
  return {
      .is_root_reg_valid_ = initial_reg_state,
      .is_cage_base_reg_valid_ = initial_reg_state,
#if V8_TARGET_ARCH_ARM64
      .root_reg_init_state_ = {},
#endif  // V8_TARGET_ARCH_ARM64
  };
}

#if V8_TARGET_ARCH_ARM64
// static
GeneratedCodeValidator::State::RootRegisterInitState
GeneratedCodeValidator::State::RootRegisterInitState::Merge(
    const RootRegisterInitState& state1, const RootRegisterInitState& state2) {
  return {
      .current_value = state1.current_value & state2.current_value,
      .in_progress = MergeBoolValues(state1.in_progress, state2.in_progress),
  };
}
#endif  // V8_TARGET_ARCH_ARM64

// static
GeneratedCodeValidator::State GeneratedCodeValidator::State::Merge(
    const State& state1, const State& state2) {
  return {
      .is_root_reg_valid_ =
          MergeBoolValues(state1.is_root_reg_valid_, state2.is_root_reg_valid_),
      .is_cage_base_reg_valid_ = MergeBoolValues(
          state1.is_cage_base_reg_valid_, state2.is_cage_base_reg_valid_),
#if V8_TARGET_ARCH_ARM64
      .root_reg_init_state_ = RootRegisterInitState::Merge(
          state1.root_reg_init_state_, state2.root_reg_init_state_),
#endif  // V8_TARGET_ARCH_ARM64
  };
}

bool GeneratedCodeValidator::ControlFlowGraphBase::NodeBase::MergeInputState(
    const State& state) {
  if (!input_state_.has_value()) {
    input_state_ = state;
    return true;
  }
  if (*input_state_ == state) {
    return false;
  }
  State merged = State::Merge(*input_state_, state);
  if (*input_state_ == merged) {
    return false;
  }
  input_state_ = merged;
  return true;
}

bool GeneratedCodeValidator::ControlFlowGraphBase::NodeBase::UpdateOutputState(
    const State& state) {
  if (output_state_.has_value() && *output_state_ == state) {
    return false;
  }
  output_state_ = state;
  return true;
}

GeneratedCodeValidator::ControlFlowGraphBase::ControlFlowGraphBase(
    Tagged<Code> code)
    : code_(code),
      code_start_(reinterpret_cast<const uint8_t*>(code->instruction_start())),
      code_end_(code_start_ + code->instruction_size()) {
  recorded_pcs_.reserve(EstimateInstructionCount(code));
}

void GeneratedCodeValidator::ControlFlowGraphBase::ValidateNodes(
    base::FunctionRef<State(const NodeBase&)> update_state,
    base::FunctionRef<void(const NodeBase&)> check_state) {
  DCHECK(jump_tables_resolved_);

  // TODO(523128533): Enable successor checks once tail calls are properly
  // handled.
  // #ifdef DEBUG
  //   for (const uint8_t* pc : recorded_pcs_) {
  //     const NodeBase* node = GetNodeAt(pc);
  //     DCHECK_NOT_NULL(node);
  //     for (const uint8_t* successor_pc : node->successors()) {
  //       DCHECK_NOT_NULL(GetNodeAt(successor_pc));
  //     }
  //   }
  // #endif  // DEBUG

  // Validation is split into two passes:
  // 1. Data-flow analysis propagates and merges validation states along CFG
  //    edges until a fixed point is reached for all reachable nodes.
  // 2. Violation checking iterates over all nodes in ascending PC order and
  //    validates each instruction against its converged input state.
  // Separating the two passes ensures that nodes visited multiple times during
  // fixed-point iteration are not checked against transient pre-convergence
  // states or reported multiple times, and that violations are reported
  // deterministically in PC order.
  PropagateStates(update_state);
  CheckStates(check_state);
}

// static
void GeneratedCodeValidator::VerifyJumpTables(
    const std::vector<JumpTable>& skipped_tables,
    const std::vector<JumpTable>& resolved_tables,
    ViolationsReporter& violations_reporter) {
  // When multiple jump tables of the same type are emitted back-to-back (e.g.
  // out-of-line jump tables in `CodeGenerator::FinalizeCode`), neither
  // `JumpTableInfo` nor `RelocInfo::INTERNAL_REFERENCE` marks the boundary
  // between them. `InstructionIteratorSkippingData` therefore aggregates
  // contiguous entries of the same type into a single `JumpTable`, whereas
  // `ResolveJumpTables` resolves each table individually from its dispatch
  // sequence's base address. Aggregate adjacent same-type resolved tables
  // before comparing against `skipped_tables`.
  size_t resolved_idx = 0;
  for (const JumpTable& skipped : skipped_tables) {
    if (resolved_idx >= resolved_tables.size()) {
      violations_reporter.ReportViolation(
          skipped.address,
          "Skipped jump table has no matching dispatch sequence");
      return;
    }
    JumpTable aggregated = resolved_tables[resolved_idx++];
    if (aggregated.type != skipped.type ||
        aggregated.address != skipped.address) {
      violations_reporter.ReportViolation(
          skipped.address,
          "Skipped jump table does not match resolved jump table");
      return;
    }
    while (resolved_idx < resolved_tables.size() &&
           resolved_tables[resolved_idx].type == aggregated.type &&
           resolved_tables[resolved_idx].address == aggregated.end()) {
      aggregated.size += resolved_tables[resolved_idx].size;
      ++resolved_idx;
    }
    if (aggregated != skipped) {
      violations_reporter.ReportViolation(
          skipped.address,
          "Skipped jump table size does not match resolved jump table");
      return;
    }
  }
  VALIDATOR_CHECK(resolved_idx == resolved_tables.size(), violations_reporter,
                  resolved_tables[resolved_idx].address,
                  "Resolved jump table was not skipped during disassembly");
}

std::vector<GeneratedCodeValidator::JumpTable>
GeneratedCodeValidator::ControlFlowGraphBase::ResolveJumpTables(
    ViolationsReporter& violations_reporter) {
  DCHECK(!jump_tables_resolved_);
  jump_tables_resolved_ = true;

  std::optional<JumpTableInfoIterator> jump_table_info_it =
      CreateJumpTableInfoIterator(code_);
  std::optional<RelocIterator> reloc_it =
      CreateInternalReferenceRelocIterator(code_);

  std::vector<NodeBase*> jump_nodes;
  jump_nodes.reserve(jump_table_pcs_.size());
  for (const uint8_t* jump_pc : jump_table_pcs_) {
    NodeBase* node = GetNodeAt(jump_pc);
    DCHECK_NOT_NULL(node);
    jump_nodes.push_back(node);
  }
  std::sort(jump_nodes.begin(), jump_nodes.end(),
            [](const NodeBase* a, const NodeBase* b) {
              return a->jump_table().table.address <
                     b->jump_table().table.address;
            });

  std::vector<JumpTable> resolved_tables;
  resolved_tables.reserve(jump_nodes.size());
  for (size_t i = 0; i < jump_nodes.size(); ++i) {
    NodeBase* jump_node = jump_nodes[i];
    const JumpTableType table_type = jump_node->jump_table().table.type;
    const uint8_t* const table_start = jump_node->jump_table().table.address;
    if (!IsPcInBounds(table_start)) {
      violations_reporter.ReportViolation(
          jump_node->pc(), "Jump table address is out of bounds");
      continue;
    }
    const uint8_t* const max_end =
        (i + 1 < jump_nodes.size())
            ? jump_nodes[i + 1]->jump_table().table.address
            : code_end_;

    const uint8_t* current_pc = table_start;
    size_t entry_count = 0;
    // Multiple slots in a jump table can point to the same basic block (e.g.
    // `default` holes in a sparse switch or shared case bodies); deduplicate
    // targets so each CFG successor edge is added only once.
    absl::flat_hash_set<const uint8_t*> unique_targets;

    switch (table_type) {
      case JumpTableType::kRelative: {
        // 32-bit table-relative jump tables do not need relocation when the
        // `InstructionStream` moves and are tracked via `JumpTableInfo`.
        if (!jump_table_info_it.has_value()) {
          violations_reporter.ReportViolation(
              jump_node->pc(), "Relative jump table has no jump table info");
          continue;
        }
        while (current_pc < max_end && jump_table_info_it->HasCurrent() &&
               code_start_ + jump_table_info_it->GetPCOffset() == current_pc) {
          if (max_end - current_pc < JumpTableInfoEntry::kTargetSize) {
            violations_reporter.ReportViolation(
                current_pc, "Relative jump table entry exceeds table bounds");
            break;
          }
          int32_t relative_offset = base::ReadUnalignedValue<int32_t>(
              reinterpret_cast<Address>(current_pc));
          const uint8_t* target_pc =
              code_start_ + jump_table_info_it->GetTarget();
          if (target_pc != table_start + relative_offset) {
            violations_reporter.ReportViolation(
                current_pc,
                "Relative jump table entry mismatches jump table info");
          } else if (!IsPcInBounds(target_pc)) {
            violations_reporter.ReportViolation(
                current_pc, "Jump table entry targets out-of-bounds PC");
          } else if (unique_targets.insert(target_pc).second) {
            if (GetNodeAt(target_pc) == nullptr) {
              violations_reporter.ReportViolation(
                  current_pc,
                  "Jump table entry targets non-instruction address");
            } else {
              jump_node->AddSuccessor(target_pc);
            }
          }
          ++entry_count;
          current_pc += JumpTableInfoEntry::kTargetSize;
          jump_table_info_it->Next();
        }
        break;
      }
      case JumpTableType::kAbsolute: {
        if (!reloc_it.has_value()) {
          violations_reporter.ReportViolation(
              jump_node->pc(), "Absolute jump table has no relocation info");
          continue;
        }
        while (current_pc < max_end && !reloc_it->done() &&
               reinterpret_cast<const uint8_t*>(reloc_it->rinfo()->pc()) ==
                   current_pc) {
          if (max_end - current_pc < kSystemPointerSize) {
            violations_reporter.ReportViolation(
                current_pc, "Absolute jump table entry exceeds table bounds");
            break;
          }
          const uint8_t* target_pc = reinterpret_cast<const uint8_t*>(
              reloc_it->rinfo()->target_internal_reference());
          if (!IsPcInBounds(target_pc)) {
            violations_reporter.ReportViolation(
                current_pc, "Jump table entry targets out-of-bounds PC");
          } else if (unique_targets.insert(target_pc).second) {
            if (GetNodeAt(target_pc) == nullptr) {
              violations_reporter.ReportViolation(
                  current_pc,
                  "Jump table entry targets non-instruction address");
            } else {
              jump_node->AddSuccessor(target_pc);
            }
          }
          ++entry_count;
          current_pc += kSystemPointerSize;
          reloc_it->next();
        }
        break;
      }
    }

    if (entry_count == 0) {
      violations_reporter.ReportViolation(
          jump_node->pc(), "Jump table has no matching metadata entries");
      continue;
    }
    jump_node->set_jump_table_size(entry_count);
    resolved_tables.push_back(jump_node->jump_table().table);
  }

  auto pc_or_start = [&](const uint8_t* pc) {
    return IsPcInBounds(pc) ? pc : code_start_;
  };
  VALIDATOR_CHECK(
      !jump_table_info_it.has_value() || !jump_table_info_it->HasCurrent(),
      violations_reporter,
      pc_or_start(code_start_ + jump_table_info_it->GetPCOffset()),
      "Unreferenced relative jump table entries");
  VALIDATOR_CHECK(
      !reloc_it.has_value() || reloc_it->done(), violations_reporter,
      pc_or_start(reinterpret_cast<const uint8_t*>(reloc_it->rinfo()->pc())),
      "Unreferenced absolute jump table entries");
  VerifyJumpTablePrefixes(violations_reporter);
  return resolved_tables;
}

void GeneratedCodeValidator::ControlFlowGraphBase::VerifyJumpTablePrefixes(
    ViolationsReporter& violations_reporter) {
  DCHECK(jump_tables_resolved_);
  if (jump_table_pcs_.empty()) {
    return;
  }

  struct PrefixRange {
    const uint8_t* start_pc;
    const uint8_t* jump_pc;
  };
  std::vector<PrefixRange> prefixes;
  prefixes.reserve(jump_table_pcs_.size());
  for (const uint8_t* jump_pc : jump_table_pcs_) {
    const NodeBase* node = GetNodeAt(jump_pc);
    DCHECK_NOT_NULL(node);
    const uint8_t* start_pc = node->jump_table().prefix_start_pc;
    DCHECK_LT(start_pc, jump_pc);
    prefixes.push_back({start_pc, jump_pc});
  }
  std::sort(prefixes.begin(), prefixes.end(),
            [](const PrefixRange& a, const PrefixRange& b) {
              return a.start_pc < b.start_pc;
            });
  for (size_t i = 1; i < prefixes.size(); ++i) {
    if (prefixes[i].start_pc <= prefixes[i - 1].jump_pc) {
      violations_reporter.ReportViolation(
          prefixes[i].start_pc, "Overlapping jump table dispatch sequences");
      return;
    }
  }

  // Verify that no control-flow edge (from a direct branch or a resolved jump
  // table) enters the interior `(start_pc, jump_pc]` of any jump-table dispatch
  // sequence, except the sequential fallthrough between adjacent prefix
  // instructions.
  const uint8_t* const min_start = prefixes.front().start_pc;
  const uint8_t* const max_jump = prefixes.back().jump_pc;
  for (size_t i = 0; i < recorded_pcs_.size(); ++i) {
    const uint8_t* pc = recorded_pcs_[i];
    const uint8_t* next_pc =
        (i + 1 < recorded_pcs_.size()) ? recorded_pcs_[i + 1] : nullptr;
    const NodeBase* node = GetNodeAt(pc);
    DCHECK_NOT_NULL(node);
    for (const uint8_t* successor_pc : node->successors()) {
      if (successor_pc <= min_start || successor_pc > max_jump) {
        continue;
      }
      // Find the last prefix with `start_pc < successor_pc` (guaranteed to
      // exist since `successor_pc > min_start`). Because prefixes are sorted
      // and non-overlapping, this is the only prefix whose interior
      // `(start_pc, jump_pc]` can contain `successor_pc`.
      auto it =
          std::lower_bound(prefixes.begin(), prefixes.end(), successor_pc,
                           [](const PrefixRange& range, const uint8_t* addr) {
                             return range.start_pc < addr;
                           });
      DCHECK(it != prefixes.begin());
      const PrefixRange& range = *std::prev(it);
      DCHECK_LT(range.start_pc, successor_pc);
      if (successor_pc <= range.jump_pc) {
        VALIDATOR_CHECK(
            pc >= range.start_pc && successor_pc == next_pc,
            violations_reporter, pc,
            "Control flow edge targets interior of jump table dispatch "
            "sequence");
      }
    }
  }
}

void GeneratedCodeValidator::ControlFlowGraphBase::PropagateStates(
    base::FunctionRef<State(const NodeBase&)> update_state) {
  NodeBase* entry_node = GetNodeAt(code_start_);
  DCHECK_NOT_NULL(entry_node);

  std::queue<NodeBase*> worklist;

  auto push_node = [&worklist](NodeBase* node) {
    if (!node->is_pending()) {
      node->set_is_pending(true);
      worklist.push(node);
    }
  };

  entry_node->MergeInputState(State::CreateNewState(code_));
  push_node(entry_node);

  while (!worklist.empty()) {
    NodeBase* node = worklist.front();
    worklist.pop();
    DCHECK(node->is_pending());
    node->set_is_pending(false);
    State output_state = update_state(*node);
    if (node->UpdateOutputState(output_state)) {
      for (const uint8_t* successor_pc : node->successors()) {
        if (!IsPcInBounds(successor_pc)) {
          // TODO(523128533): Handle tail calls.
          continue;
        }
        NodeBase* successor = GetNodeAt(successor_pc);
        DCHECK_NOT_NULL(successor);
        if (successor->MergeInputState(output_state)) {
          push_node(successor);
        }
      }
    }
  }
}

void GeneratedCodeValidator::ControlFlowGraphBase::CheckStates(
    base::FunctionRef<void(const NodeBase&)> check_state) {
  for (const uint8_t* pc : recorded_pcs_) {
    const NodeBase* node = GetNodeAt(pc);
    DCHECK_NOT_NULL(node);
    // TODO(523128533): Check that all instructions have an input state once
    // jump tables and indirect jumps are handled.
    if (node->has_input_state()) {
      check_state(*node);
    }
  }
}

}  // namespace v8::internal

#undef VALIDATOR_CHECK

#endif  // V8_ENABLE_GENERATED_CODE_VALIDATOR
