// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/backend/jump-threading.h"

#include <optional>

#include "src/base/hashing.h"
#include "src/compiler/backend/code-generator-impl.h"
#include "src/zone/zone-containers.h"

namespace v8 {
namespace internal {
namespace compiler {

#define TRACE(...)                                    \
  do {                                                \
    if (v8_flags.trace_turbo_jt) PrintF(__VA_ARGS__); \
  } while (false)

namespace {

struct JumpThreadingState {
  bool forwarded;
  ZoneVector<RpoNumber>& result;
  ZoneStack<RpoNumber>& stack;

  void Clear(size_t count) { result.assign(count, unvisited()); }
  void PushIfUnvisited(RpoNumber num) {
    if (result[num.ToInt()] == unvisited()) {
      stack.push(num);
      result[num.ToInt()] = onstack();
    }
  }
  void Forward(RpoNumber to) {
    RpoNumber from = stack.top();
    RpoNumber to_to = result[to.ToInt()];
    bool pop = true;
    if (to == from) {
      TRACE("  xx %d\n", from.ToInt());
      result[from.ToInt()] = from;
    } else if (to_to == unvisited()) {
      TRACE("  fw %d -> %d (recurse)\n", from.ToInt(), to.ToInt());
      stack.push(to);
      result[to.ToInt()] = onstack();
      pop = false;  // recurse.
    } else if (to_to == onstack()) {
      TRACE("  fw %d -> %d (cycle)\n", from.ToInt(), to.ToInt());
      result[from.ToInt()] = to;  // break the cycle.
      forwarded = true;
    } else {
      TRACE("  fw %d -> %d (forward)\n", from.ToInt(), to.ToInt());
      result[from.ToInt()] = to_to;  // forward the block.
      forwarded = true;
    }
    if (pop) stack.pop();
  }
  RpoNumber unvisited() { return RpoNumber::FromInt(-1); }
  RpoNumber onstack() { return RpoNumber::FromInt(-2); }
};

// Tracks jump-only blocks with non-redundant gap moves during
// ComputeForwarding() so later blocks with identical gap moves and target can
// forward to the first one seen.
class GapJumpRecord {
 public:
  explicit GapJumpRecord(Zone* zone) : gap_jump_records_(zone) {}

  // Records {instr} if no equal gap jump to {target_block} has been seen;
  // otherwise returns the first such block to forward to.
  std::optional<RpoNumber> TryForwardGapJump(const Instruction* instr,
                                             RpoNumber instr_block,
                                             RpoNumber target_block) {
    DCHECK_EQ(instr->arch_opcode(), kArchJmp);
    auto [it, inserted] =
        gap_jump_records_.emplace(instr, target_block, instr_block);
    if (inserted) return std::nullopt;
    return it->block;
  }

 private:
  struct Record {
    Record(const Instruction* instr, RpoNumber target_block, RpoNumber block)
        : instr(instr),
          hash(ComputeHash(target_block, instr)),
          target_block(target_block),
          block(block) {}

    static constexpr Instruction::GapPosition kGapPositions[] = {
        Instruction::START, Instruction::END};
    static_assert(Instruction::FIRST_GAP_POSITION == Instruction::START &&
                  Instruction::LAST_GAP_POSITION == Instruction::END &&
                  Instruction::START + 1 == Instruction::END);

    bool operator==(const Record& other) const {
      if (target_block != other.target_block || hash != other.hash) {
        return false;
      }
      // Compare both lazily-allocated gap move slots (START and END). Treat a
      // nullptr slot and an empty ParallelMove as unequal (matches
      // ComputeHash).
      for (Instruction::GapPosition pos : kGapPositions) {
        const ParallelMove* a = instr->GetParallelMove(pos);
        const ParallelMove* b = other.instr->GetParallelMove(pos);
        if (a == b) continue;
        if (a == nullptr || b == nullptr || !a->Equals(*b)) return false;
      }
      return true;
    }

    struct Hash {
      size_t operator()(const Record& r) const { return r.hash; }
    };

    static size_t ComputeHash(RpoNumber target_block,
                              const Instruction* instr) {
      base::Hasher hasher;
      hasher.Add(target_block.ToInt());
      for (Instruction::GapPosition pos : kGapPositions) {
        const ParallelMove* pm = instr->GetParallelMove(pos);
        hasher.Add(pm != nullptr);
        if (pm != nullptr) hasher.Add(*pm);
      }
      return hasher.hash();
    }

    const Instruction* instr;
    size_t hash;
    RpoNumber target_block;
    // Payload (excluded from key): storing {block} inline in a flat hash set
    // avoids map-pair padding (24 B vs 32 B/slot) while keeping {hash} cached.
    RpoNumber block;
  };

  ZoneAbslFlatHashSet<Record, Record::Hash> gap_jump_records_;
};

}  // namespace

bool JumpThreading::ComputeForwarding(Zone* local_zone,
                                      ZoneVector<RpoNumber>* result,
                                      InstructionSequence* code) {
  ZoneStack<RpoNumber> stack(local_zone);
  JumpThreadingState state = {false, *result, stack};
  state.Clear(code->InstructionBlockCount());
  RpoNumber empty_deconstruct_frame_return_block = RpoNumber::Invalid();
  int32_t empty_deconstruct_frame_return_size;
  RpoNumber empty_no_deconstruct_frame_return_block = RpoNumber::Invalid();
  int32_t empty_no_deconstruct_frame_return_size;
  GapJumpRecord record(local_zone);

  // Iterate over the blocks forward, pushing the blocks onto the stack.
  for (auto const instruction_block : code->instruction_blocks()) {
    RpoNumber current = instruction_block->rpo_number();
    state.PushIfUnvisited(current);

    // Process the stack, which implements DFS through empty blocks.
    while (!state.stack.empty()) {
      InstructionBlock* block = code->InstructionBlockAt(state.stack.top());
      // Process the instructions in a block up to a non-empty instruction.
      TRACE("jt [%d] B%d\n", static_cast<int>(stack.size()),
            block->rpo_number().ToInt());
      RpoNumber fw = block->rpo_number();
      // Never record or forward a block that constructs a frame: skipping it
      // drops or strands the prologue, and recording it as a gap-jump or return
      // merge target lets framed blocks re-execute frame construction (e.g. a
      // loop backedge into B0).
      if (block->must_construct_frame()) {
        state.Forward(fw);
        continue;
      }
      for (int i = block->code_start(); i < block->code_end(); ++i) {
        Instruction* instr = code->InstructionAt(i);
        if (!instr->AreMovesRedundant()) {
          TRACE("  parallel move");
          // can't skip instructions with non redundant moves, except when we
          // can forward to a block with identical gap-moves.
          if (instr->arch_opcode() == kArchJmp) {
            TRACE(" jmp");
            // Never record or forward a block that deconstructs a frame:
            // skipping it drops the epilogue.
            if (!block->must_deconstruct_frame()) {
              if (std::optional<RpoNumber> forward_to =
                      record.TryForwardGapJump(instr, block->rpo_number(),
                                               code->InputRpo(instr, 0))) {
                DCHECK(forward_to->IsValid());
                fw = *forward_to;
                TRACE("\n  merge B%d into B%d", block->rpo_number().ToInt(),
                      forward_to->ToInt());
              }
            }
          }
          TRACE("\n");
        } else if (FlagsModeField::decode(instr->opcode()) != kFlags_none) {
          // can't skip instructions with flags continuations.
          TRACE("  flags\n");
        } else if (instr->IsNop()) {
          // skip nops.
          TRACE("  nop\n");
          continue;
        } else if (instr->arch_opcode() == kArchJmp) {
          // try to forward the jump instruction.
          TRACE("  jmp\n");
          // If this block deconstructs the frame, we can't forward it.
          if (!block->must_deconstruct_frame()) {
            fw = code->InputRpo(instr, 0);
          }
        } else if (instr->IsRet()) {
          TRACE("  ret\n");
          // Only handle returns with immediate/constant operands, since
          // they must always be the same for all returns in a function.
          // Dynamic return values might use different registers at
          // different return sites and therefore cannot be shared.
          if (instr->InputAt(0)->IsImmediate()) {
            int32_t return_size =
                ImmediateOperand::cast(instr->InputAt(0))->inline_int32_value();
            // Instructions can be shared only for blocks that share
            // the same |must_deconstruct_frame| attribute.
            if (block->must_deconstruct_frame()) {
              if (empty_deconstruct_frame_return_block ==
                  RpoNumber::Invalid()) {
                empty_deconstruct_frame_return_block = block->rpo_number();
                empty_deconstruct_frame_return_size = return_size;
              } else if (empty_deconstruct_frame_return_size == return_size) {
                fw = empty_deconstruct_frame_return_block;
                block->clear_must_deconstruct_frame();
              }
            } else {
              if (empty_no_deconstruct_frame_return_block ==
                  RpoNumber::Invalid()) {
                empty_no_deconstruct_frame_return_block = block->rpo_number();
                empty_no_deconstruct_frame_return_size = return_size;
              } else if (empty_no_deconstruct_frame_return_size ==
                         return_size) {
                fw = empty_no_deconstruct_frame_return_block;
              }
            }
          }
        } else {
          // can't skip other instructions.
          TRACE("  other\n");
        }
        break;
      }
      state.Forward(fw);
    }
  }

#ifdef DEBUG
  for (RpoNumber num : *result) {
    DCHECK(num.IsValid());
  }
#endif

  if (v8_flags.trace_turbo_jt) {
    for (int i = 0; i < static_cast<int>(result->size()); i++) {
      TRACE("B%d ", i);
      int to = (*result)[i].ToInt();
      if (i != to) {
        TRACE("-> B%d\n", to);
      } else {
        TRACE("\n");
      }
    }
  }

  return state.forwarded;
}

void JumpThreading::ApplyForwarding(Zone* local_zone,
                                    ZoneVector<RpoNumber> const& result,
                                    InstructionSequence* code) {
  if (!v8_flags.turbo_jt) return;

  // Skip empty blocks except for the first block.
  int ao = 0;
  for (auto const block : code->ao_blocks()) {
    RpoNumber block_rpo = block->rpo_number();
    int block_num = block_rpo.ToInt();
    RpoNumber result_rpo = result[block_num];
    bool skip = block_rpo != RpoNumber::FromInt(0) && result_rpo != block_rpo;

    if (result_rpo != block_rpo) {
      // ComputeForwarding() never forwards a block that constructs a frame, and
      // clears must_deconstruct_frame() on forwarded returns (forwarding a
      // frameless jump into a block that constructs a frame is valid).
      DCHECK(!block->must_construct_frame());
      DCHECK(!block->must_deconstruct_frame());
      // We need the handler and switch target information to be propagated, so
      // that branch targets are annotated as necessary for control flow
      // integrity checks (when enabled).
      if (code->InstructionBlockAt(block_rpo)->IsHandler()) {
        code->InstructionBlockAt(result_rpo)->MarkHandler();
      }
      if (code->InstructionBlockAt(block_rpo)->IsTableSwitchTarget()) {
        code->InstructionBlockAt(result_rpo)->set_table_switch_target(true);
      }
    }

    if (skip) {
      for (int instr_idx = block->code_start(); instr_idx < block->code_end();
           ++instr_idx) {
        Instruction* instr = code->InstructionAt(instr_idx);
        DCHECK_NE(FlagsModeField::decode(instr->opcode()), kFlags_branch);
        if (instr->arch_opcode() == kArchJmp ||
            instr->arch_opcode() == kArchRet) {
          // Overwrite a redundant jump with a nop.
          TRACE("jt-fw nop @%d\n", instr_idx);
          instr->OverwriteWithNop();
          // Eliminate all the ParallelMoves.
          for (int i = Instruction::FIRST_GAP_POSITION;
               i <= Instruction::LAST_GAP_POSITION; i++) {
            Instruction::GapPosition pos =
                static_cast<Instruction::GapPosition>(i);
            ParallelMove* instr_move = instr->GetParallelMove(pos);
            if (instr_move != nullptr) {
              instr_move->Eliminate();
            }
          }
          // If this block was marked as a handler or a switch target, it can be
          // unmarked now.
          code->InstructionBlockAt(block_rpo)->UnmarkHandler();
          code->InstructionBlockAt(block_rpo)->set_table_switch_target(false);
          code->InstructionBlockAt(block_rpo)->set_omitted_by_jump_threading();
        }
      }
    }

    // Renumber the blocks so that IsNextInAssemblyOrder() will return true,
    // even if there are skipped blocks in-between.
    block->set_ao_number(RpoNumber::FromInt(ao));
    if (!skip) ao++;
  }

  // Patch RPO immediates.
  InstructionSequence::RpoImmediates& rpo_immediates = code->rpo_immediates();
  for (size_t i = 0; i < rpo_immediates.size(); i++) {
    RpoNumber rpo = rpo_immediates[i];
    if (rpo.IsValid()) {
      RpoNumber fw = result[rpo.ToInt()];
      if (fw != rpo) rpo_immediates[i] = fw;
    }
  }
}

#undef TRACE

}  // namespace compiler
}  // namespace internal
}  // namespace v8
