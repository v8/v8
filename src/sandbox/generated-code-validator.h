// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_SANDBOX_GENERATED_CODE_VALIDATOR_H_
#define V8_SANDBOX_GENERATED_CODE_VALIDATOR_H_

#ifdef V8_ENABLE_GENERATED_CODE_VALIDATOR

#include <algorithm>
#include <optional>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "src/base/functional/function-ref.h"
#include "src/base/small-vector.h"
#include "src/codegen/jump-table-info.h"
#include "src/codegen/reloc-info.h"
#include "src/diagnostics/disasm.h"
#include "src/objects/code.h"

namespace v8::internal {

class InstructionHandler;

class GeneratedCodeValidator {
 public:
  static V8_EXPORT_PRIVATE void Validate(Isolate* isolate, Tagged<Code> code);
  static V8_EXPORT_PRIVATE bool IsValidated(Tagged<Code> code);

 private:
  enum class JumpTableType : uint8_t {
    kAbsolute,
    kRelative,
  };

  struct JumpTable {
    const uint8_t* address;
    size_t size = 0;  // Number of entries.
    JumpTableType type;

    size_t EntrySize() const {
      switch (type) {
        case JumpTableType::kAbsolute:
          return kSystemPointerSize;
        case JumpTableType::kRelative:
          return JumpTableInfoEntry::kTargetSize;
      }
    }
    const uint8_t* end() const { return address + size * EntrySize(); }

    bool operator==(const JumpTable& other) const = default;
  };

  struct AccessedJumpTable {
    JumpTable table;
    const uint8_t* prefix_start_pc;
    int index_reg;
  };

  class ViolationsReporter;

  // Helper class to iterate over the instructions of a Code object while
  // skipping inline data payload such as constant pools, jump tables, and
  // internal references.
  class InstructionIteratorSkippingData {
   public:
    InstructionIteratorSkippingData(Tagged<Code> code,
                                    ViolationsReporter& violations_reporter);

    bool IsDone() const { return current_ >= end_; }
    const uint8_t* GetCurrent() const {
      DCHECK(!IsDone());
      return current_;
    }
    // Advances the iterator by `instruction_size` bytes, and then checks if
    // the new position points to data that needs to be skipped.
    void Advance(int instruction_size);

    const std::vector<JumpTable>& skipped_jump_tables() const {
      return skipped_jump_tables_;
    }

   private:
    // Checks if the current position points to data (jump table, reloc info,
    // constant pool) and if so, advances `current_` past it. Loops until
    // `current_` points to an instruction or `end_`.
    void SkipCheck();
    void RecordSkippedJumpTable(JumpTable table);

    const uint8_t* const start_;
    const uint8_t* const end_;
    const uint8_t* current_;
    ViolationsReporter& violations_reporter_;
    std::vector<JumpTable> skipped_jump_tables_;

    std::optional<JumpTableInfoIterator> jump_table_info_it_;
    std::optional<RelocIterator> reloc_it_;
    disasm::NameConverter converter_;
    disasm::Disassembler disasm_;
  };

  class ViolationsReporter {
   public:
    explicit ViolationsReporter(Tagged<Code> code);
    ~ViolationsReporter();

    void ReportDisassemblyFailed(const uint8_t* pc,
                                 size_t max_instruction_size);
    void ReportViolationWithInstruction(const uint8_t* pc, std::string instr,
                                        std::string error);
    void ReportViolation(const uint8_t* pc, std::string error);
    void RecordDisassembledInstruction(const uint8_t* pc,
                                       size_t instruction_size,
                                       std::string instr);

    bool has_violations() const { return violations_found_; }

   private:
    void PrintPrologueIfNeeded();
    void PrintEpilogueIfNeeded();

    const Tagged<Code> code_;
    const uint8_t* const code_start_;
    std::stringstream disassembled_instructions_;
    bool violations_found_ = false;
  };

  class Utils {
   public:
    static bool IsEntryCode(const Tagged<Code> code);
    static bool IsDeoptCode(const Tagged<Code> code);
  };

  struct State {
    enum class BoolValue : uint8_t {
      kFalse,
      kTrue,
      kMixed,
    };

    static State CreateNewState(const Tagged<Code> code);
    static State Merge(const State& state1, const State& state2);
    static BoolValue MergeBoolValues(BoolValue v1, BoolValue v2) {
      return v1 == v2 ? v1 : BoolValue::kMixed;
    }

    bool operator==(const State& other) const = default;

    BoolValue is_root_reg_valid_;
    // TODO(523128533): Check this field when checking memory writes to sandbox.
    BoolValue is_cage_base_reg_valid_;
#if V8_TARGET_ARCH_ARM64
    struct RootRegisterInitState {
      static RootRegisterInitState Merge(const RootRegisterInitState& state1,
                                         const RootRegisterInitState& state2);

      bool operator==(const RootRegisterInitState& other) const = default;

      Address current_value = kNullAddress;
      BoolValue in_progress = BoolValue::kFalse;
    } root_reg_init_state_;
#endif  // V8_TARGET_ARCH_ARM64
  };

  class ControlFlowGraphBase {
   public:
    class NodeBase {
     public:
      NodeBase(const uint8_t* pc,
               base::SmallVector<const uint8_t*, 2> successors,
               std::optional<AccessedJumpTable> jump_table = std::nullopt)
          : pc_(pc),
            successors_(std::move(successors)),
            jump_table_(jump_table) {}

      const uint8_t* pc() const { return pc_; }
      const base::SmallVector<const uint8_t*, 2>& successors() const {
        return successors_;
      }
      void AddSuccessor(const uint8_t* successor) {
        DCHECK(std::find(successors_.begin(), successors_.end(), successor) ==
               successors_.end());
        successors_.push_back(successor);
      }

      const AccessedJumpTable& jump_table() const { return *jump_table_; }
      void set_jump_table_size(size_t size) { jump_table_->table.size = size; }

      bool has_input_state() const { return input_state_.has_value(); }
      const State& input_state() const {
        DCHECK(input_state_.has_value());
        return *input_state_;
      }
      bool MergeInputState(const State& state);
      bool UpdateOutputState(const State& state);

      bool is_pending() const { return is_pending_; }
      void set_is_pending(bool is_pending) { is_pending_ = is_pending; }

     private:
      const uint8_t* const pc_;
      base::SmallVector<const uint8_t*, 2> successors_;
      // TODO(523128533): Check that the index register never exceeds the jump
      // table.
      std::optional<AccessedJumpTable> jump_table_;
      std::optional<State> input_state_;
      std::optional<State> output_state_;
      bool is_pending_ = false;
    };

    explicit ControlFlowGraphBase(Tagged<Code> code);
    virtual ~ControlFlowGraphBase() = default;

    std::vector<JumpTable> ResolveJumpTables(
        ViolationsReporter& violations_reporter);

   protected:
    void RecordNodePc(const uint8_t* pc) {
      DCHECK(recorded_pcs_.empty() || pc > recorded_pcs_.back());
      recorded_pcs_.push_back(pc);
    }
    void RecordJumpTableNode(const uint8_t* jump_pc) {
      jump_table_pcs_.push_back(jump_pc);
    }
    virtual NodeBase* GetNodeAt(const uint8_t* pc) = 0;
    void ValidateNodes(base::FunctionRef<State(const NodeBase&)> update_state,
                       base::FunctionRef<void(const NodeBase&)> check_state);
    bool IsPcInBounds(const uint8_t* pc) const {
      return pc >= code_start_ && pc < code_end_;
    }

   private:
    void VerifyJumpTablePrefixes(ViolationsReporter& violations_reporter);
    void PropagateStates(
        base::FunctionRef<State(const NodeBase&)> update_state);
    void CheckStates(base::FunctionRef<void(const NodeBase&)> check_state);

    const Tagged<Code> code_;
    const uint8_t* const code_start_;
    const uint8_t* const code_end_;
    // Store PCs rather than `NodeBase*` pointers because `ControlFlowGraph`'s
    // `absl::flat_hash_map` does not guarantee pointer stability across
    // rehashes (e.g. on x64 if instruction count exceeds
    // `EstimateInstructionCount`).
    std::vector<const uint8_t*> recorded_pcs_;
    std::vector<const uint8_t*> jump_table_pcs_;
    bool jump_tables_resolved_ = false;
  };

  template <typename Instr>
  class ControlFlowGraph : public ControlFlowGraphBase {
   public:
    class Node : public NodeBase {
     public:
      Node(const uint8_t* pc, const Instr& instr,
           base::SmallVector<const uint8_t*, 2> successors,
           std::optional<AccessedJumpTable> jump_table = std::nullopt)
          : NodeBase(pc, std::move(successors), jump_table), instr_(instr) {}

      const Instr& instr() const { return instr_; }

     private:
      const Instr instr_;
    };

    explicit ControlFlowGraph(Tagged<Code> code) : ControlFlowGraphBase(code) {
      nodes_.reserve(EstimateInstructionCount(code));
    }

    void AddNode(const uint8_t* pc, const Instr& instr,
                 base::SmallVector<const uint8_t*, 2> successors,
                 std::optional<AccessedJumpTable> jump_table = std::nullopt) {
      const bool has_jump_table = jump_table.has_value();
      auto [it, inserted] =
          nodes_.try_emplace(pc, pc, instr, std::move(successors), jump_table);
      DCHECK(inserted);
      USE(inserted);
      RecordNodePc(pc);
      if (has_jump_table) {
        RecordJumpTableNode(pc);
      }
    }

    template <typename InstructionHandler>
    void Validate(InstructionHandler& instruction_handler) {
      ValidateNodes(
          [&](const NodeBase& node) {
            return instruction_handler.UpdateState(
                static_cast<const Node&>(node));
          },
          [&](const NodeBase& node) {
            instruction_handler.CheckState(static_cast<const Node&>(node));
          });
    }

   protected:
    Node* GetNodeAt(const uint8_t* pc) override {
      auto it = nodes_.find(pc);
      return it != nodes_.end() ? &it->second : nullptr;
    }

   private:
    absl::flat_hash_map<const uint8_t*, Node> nodes_;
  };

  static void VerifyJumpTables(const std::vector<JumpTable>& skipped_tables,
                               const std::vector<JumpTable>& resolved_tables,
                               ViolationsReporter& violations_reporter);
  static size_t EstimateInstructionCount(Tagged<Code> code);
  static void ValidateImpl(Isolate* isolate, Tagged<Code> code);

  friend class InstructionHandler;
};

}  // namespace v8::internal

#endif  // V8_ENABLE_GENERATED_CODE_VALIDATOR

#endif  // V8_SANDBOX_GENERATED_CODE_VALIDATOR_H_
