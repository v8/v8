// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/sandbox/generated-code-validator.h"

#ifdef V8_ENABLE_GENERATED_CODE_VALIDATOR

#include "src/codegen/macro-assembler-inl.h"
#include "src/heap/factory-inl.h"
#include "test/common/assembler-tester.h"
#include "test/unittests/test-utils.h"

namespace v8 {
namespace internal {

using GeneratedCodeValidatorTest = TestWithContext;

namespace {

void CheckValidationSucceeds(Isolate* i_isolate, MacroAssembler& masm) {
  // Delay validation until we're ready to call it explicitly.
  v8_flags.validate_generated_code.Set(false);
  CodeDesc desc;
  masm.GetCode(i_isolate, &desc);
  DirectHandle<Code> code =
      Factory::CodeBuilder(i_isolate, desc, CodeKind::FOR_TESTING).Build();

  // This should not crash.
  v8_flags.validate_generated_code.Set(true);
  v8_flags.validate_generated_code_non_fatal.Set(false);
  GeneratedCodeValidator::Validate(i_isolate, *code);
}

void CheckValidationFails(Isolate* i_isolate, MacroAssembler& masm,
                          std::string expected_error) {
  // Delay validation until we're ready to call it explicitly.
  v8_flags.validate_generated_code.Set(false);
  CodeDesc desc;
  masm.GetCode(i_isolate, &desc);
  DirectHandle<Code> code =
      Factory::CodeBuilder(i_isolate, desc, CodeKind::FOR_TESTING).Build();

  // This should not crash.
  v8_flags.validate_generated_code.Set(true);
  v8_flags.validate_generated_code_non_fatal.Set(false);
  ASSERT_DEATH_IF_SUPPORTED(GeneratedCodeValidator::Validate(i_isolate, *code),
                            expected_error);
}

}  // namespace

#define __ masm.

TEST_F(GeneratedCodeValidatorTest, DisassembleValidCode) {
  // This validation until we're ready to call it explicitly.
  v8_flags.validate_generated_code.Set(false);
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

#if V8_TARGET_ARCH_X64
  __ nop();
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  __ nop();
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationSucceeds(i_isolate, masm);
}

TEST_F(GeneratedCodeValidatorTest, SkipsRegExpCode) {
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

#if V8_TARGET_ARCH_X64
  // Instructions that would otherwise fail validation (root register write and
  // segment override).
  __ movq(kRootRegister, Immediate(0));
  __ db(0x64);
  __ db(0x48);
  __ db(0x8B);
  __ db(0x00);
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  // Instructions that would otherwise fail validation (root register write and
  // system register write).
  __ Add(kRootRegister, x13, 0);
  __ Msr(NZCV, x0);
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  v8_flags.validate_generated_code.Set(false);
  CodeDesc desc;
  masm.GetCode(i_isolate, &desc);
  DirectHandle<Code> code =
      Factory::CodeBuilder(i_isolate, desc, CodeKind::REGEXP)
          .set_empty_source_position_table()
          .Build();

  v8_flags.validate_generated_code.Set(true);
  v8_flags.validate_generated_code_non_fatal.Set(false);
  GeneratedCodeValidator::Validate(i_isolate, *code);
  EXPECT_TRUE(GeneratedCodeValidator::IsValidated(*code));
}

TEST_F(GeneratedCodeValidatorTest, DisassembleInvalidCode) {
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

#if V8_TARGET_ARCH_X64
  // Write a partial instruction (LOCK prefix only) to trigger decode error.
  __ db(0xF0);
#elif V8_TARGET_ARCH_ARM64
  // Write an instruction that is DA64I_UNKNOWN.
  // 0x0b205400 is known to be decoded as DA64I_UNKNOWN.
  __ db(0x00);
  __ db(0x54);
  __ db(0x20);
  __ db(0x0b);
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationFails(i_isolate, masm,
                       "Failed to disassemble invalid instruction");
}

TEST_F(GeneratedCodeValidatorTest, ValidateCageBaseModificationFails) {
  static_assert(kPtrComprCageBaseRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

#if V8_TARGET_ARCH_X64
  __ movq(kPtrComprCageBaseRegister, Immediate(0));
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  __ Mov(kPtrComprCageBaseRegister, 0);
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationFails(i_isolate, masm,
                       "Instruction accesses cage bage register at operand 0");
}

TEST_F(GeneratedCodeValidatorTest, ValidateRootRegisterModificationFails) {
  static_assert(kRootRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

#if V8_TARGET_ARCH_X64
  __ movq(kRootRegister, Immediate(0));
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  __ Add(kRootRegister, x13, 0);
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationFails(i_isolate, masm,
                       "Instruction accesses root register at operand 0");
}

TEST_F(GeneratedCodeValidatorTest, ValidateCageBaseRegInitWithoutRootRegFails) {
  static_assert(kRootRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());

  CheckValidationFails(
      i_isolate, masm,
      "Cage base register initialization uses invalid root register");
}

TEST_F(GeneratedCodeValidatorTest, ValidateOverwritingCageBaseRegFails) {
  static_assert(kRootRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

#if V8_TARGET_ARCH_X64
  __ movq(kRootRegister, kCArgRegs[0]);
#elif V8_TARGET_ARCH_ARM64
  __ Mov(kRootRegister, x0);
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());

  CheckValidationFails(i_isolate, masm,
                       "Instruction overwrites a valid cage base register");
}

TEST_F(GeneratedCodeValidatorTest, ValidateDecompressionPasses) {
  static_assert(kPtrComprCageBaseRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

#if V8_TARGET_ARCH_X64
  __ orq(rcx, kPtrComprCageBaseRegister);
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  __ Orr(x13, kPtrComprCageBaseRegister, x13);
  __ DecompressTagged(x13, x13);
  __ Add(x13, kPtrComprCageBaseRegister, Operand(w13, UXTW, 0));
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationSucceeds(i_isolate, masm);
}

TEST_F(GeneratedCodeValidatorTest, ValidateControlFlowJumpToInitSucceeds) {
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

  Label init, use_root_reg;
#if V8_TARGET_ARCH_X64
  __ jmp(&init);

  __ bind(&use_root_reg);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret(0);

  __ bind(&init);
  __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
  __ jmp(&use_root_reg);
#elif V8_TARGET_ARCH_ARM64
  __ B(&init);

  __ Bind(&use_root_reg);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret();

  __ Bind(&init);
  __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
  __ B(&use_root_reg);
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationSucceeds(i_isolate, masm);
}

TEST_F(GeneratedCodeValidatorTest, ValidateControlFlowJumpOverInitFails) {
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

  Label skip_init;
#if V8_TARGET_ARCH_X64
  __ jmp(&skip_init);
  __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
  __ ret(0);

  __ bind(&skip_init);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  __ B(&skip_init);
  __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
  __ ret();

  __ Bind(&skip_init);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationFails(
      i_isolate, masm,
      "Cage base register initialization uses invalid root register");
}

TEST_F(GeneratedCodeValidatorTest,
       ValidateControlFlowConditionalBranchSeparatePathsSucceeds) {
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

  Label second_path;
#if V8_TARGET_ARCH_X64
  __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
  __ j(equal, &second_path);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret(0);

  __ bind(&second_path);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
  __ Cbz(x0, &second_path);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret();

  __ Bind(&second_path);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationSucceeds(i_isolate, masm);
}

TEST_F(GeneratedCodeValidatorTest, ValidateControlFlowMergeStatesSucceeds) {
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

  Label second_path, merge_block;
#if V8_TARGET_ARCH_X64
  __ j(equal, &second_path);
  __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
  __ jmp(&merge_block);

  __ bind(&second_path);
  __ movq_imm64(kRootRegister,
                ExternalReference::isolate_root(i_isolate).raw());

  __ bind(&merge_block);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret(0);
#elif V8_TARGET_ARCH_ARM64
  __ B(eq, &second_path);
  __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
  __ B(&merge_block);

  __ Bind(&second_path);
  __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));

  __ Bind(&merge_block);
  __ LoadRootRelative(kPtrComprCageBaseRegister,
                      IsolateData::cage_base_offset());
  __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

  CheckValidationSucceeds(i_isolate, masm);
}

TEST_F(GeneratedCodeValidatorTest, ValidateControlFlowMergeStatesFails) {
  Isolate* i_isolate = this->i_isolate();

  // Case 1: One path skips root register initialization before converging at
  // `merge_block`.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    Label merge_block;
#if V8_TARGET_ARCH_X64
    __ j(equal, &merge_block);
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));

    __ bind(&merge_block);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ B(eq, &merge_block);
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));

    __ Bind(&merge_block);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

    CheckValidationFails(
        i_isolate, masm,
        "Cage base register initialization uses invalid root register");
  }

  // Case 2: Root register is valid on the first incoming edge to `merge_block`,
  // but invalidated on the second incoming edge.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    Label merge_block;
#if V8_TARGET_ARCH_X64
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ j(equal, &merge_block);
    __ popq(kRootRegister);

    __ bind(&merge_block);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ B(eq, &merge_block);
    __ Ldp(kRootRegister, xzr, MemOperand(sp, 16, PostIndex));

    __ Bind(&merge_block);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

    CheckValidationFails(
        i_isolate, masm,
        "Cage base register initialization uses invalid root register");
  }

  // Case 3: One path initializes the root register and the other skips it
  // before converging at `merge_block`, where re-initializing the root
  // register overwrites the valid path.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    Label merge_block;
#if V8_TARGET_ARCH_X64
    __ j(equal, &merge_block);
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));

    __ bind(&merge_block);
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ B(eq, &merge_block);
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));

    __ Bind(&merge_block);
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif

    CheckValidationFails(i_isolate, masm,
                         "Instruction overwrites a valid root register");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateControlFlowLoop) {
  Isolate* i_isolate = this->i_isolate();

  // Valid loop: state converges at `loop` header and fixed-point terminates.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label loop;
#if V8_TARGET_ARCH_X64
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ bind(&loop);
    __ nop();
    __ j(equal, &loop);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ Bind(&loop);
    __ nop();
    __ B(eq, &loop);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationSucceeds(i_isolate, masm);
  }

  // Invalid loop: back-edge invalidates the root register, which propagates to
  // the loop header and then to the loop exit.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label loop, loop_exit;
#if V8_TARGET_ARCH_X64
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ bind(&loop);
    __ j(equal, &loop_exit);
    __ popq(kRootRegister);
    __ jmp(&loop);

    __ bind(&loop_exit);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ Bind(&loop);
    __ B(eq, &loop_exit);
    __ Ldp(kRootRegister, xzr, MemOperand(sp, 16, PostIndex));
    __ B(&loop);

    __ Bind(&loop_exit);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(
        i_isolate, masm,
        "Cage base register initialization uses invalid root register");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateControlFlowSwitch) {
  Isolate* i_isolate = this->i_isolate();

  // Valid switch: state before `Switch` propagates through the jump table to
  // all case targets (including duplicate jump-table entries and embedded
  // read-only object references).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label case_0, case_1, done;
    Label* cases[] = {&case_0, &case_1, &case_0};
#if V8_TARGET_ARCH_X64
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ Switch(rcx, rax, 0, cases, 3);
    __ ret(0);

    __ bind(&case_0);
    __ jmp(&done);

    __ bind(&case_1);
    __ nop();

    __ bind(&done);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ Move(rdx, i_isolate->factory()->undefined_value());
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ Switch(x1, x0, 0, cases, 3);
    __ ret();

    __ Bind(&case_0);
    __ B(&done);

    __ Bind(&case_1);
    __ nop();

    __ Bind(&done);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ Ldr(x2, i_isolate->factory()->undefined_value());
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationSucceeds(i_isolate, masm);
  }

  // Invalid switch: uninitialized root register state propagates through the
  // jump table into `case_1` (which is only reachable via the jump table).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label case_0, case_1;
    Label* cases[] = {&case_0, &case_1};
#if V8_TARGET_ARCH_X64
    __ Switch(rcx, rax, 0, cases, 2);
    __ ret(0);

    __ bind(&case_0);
    __ ret(0);

    __ bind(&case_1);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ Switch(x1, x0, 0, cases, 2);
    __ ret();

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(
        i_isolate, masm,
        "Cage base register initialization uses invalid root register");
  }

  // Invalid merge after switch: `case_0` initializes the root register, while
  // `case_1` does not before both converge at `merge_block`.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label case_0, case_1, merge_block;
    Label* cases[] = {&case_0, &case_1};
#if V8_TARGET_ARCH_X64
    __ Switch(rcx, rax, 0, cases, 2);
    __ ret(0);

    __ bind(&case_0);
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ jmp(&merge_block);

    __ bind(&case_1);
    __ nop();

    __ bind(&merge_block);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);
#elif V8_TARGET_ARCH_ARM64
    __ Switch(x1, x0, 0, cases, 2);
    __ ret();

    __ Bind(&case_0);
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ B(&merge_block);

    __ Bind(&case_1);
    __ nop();

    __ Bind(&merge_block);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(
        i_isolate, masm,
        "Cage base register initialization uses invalid root register");
  }

  // Contiguous out-of-line 8-byte absolute jump tables (as emitted by
  // `CodeGenerator::FinalizeCode` on x64 non-builtins).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table_1, table_2, case_0, case_1, case_2, case_3, case_4;
#if V8_TARGET_ARCH_X64
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ leaq(rcx, Operand(&table_1));
    __ jmp(Operand(rcx, rax, times_8, 0));

    __ bind(&case_0);
    __ ret(0);

    __ bind(&case_1);
    __ leaq(rcx, Operand(&table_2));
    __ jmp(Operand(rcx, rdx, times_8, 0));

    __ bind(&case_2);
    __ ret(0);

    __ bind(&case_3);
    __ ret(0);

    __ bind(&case_4);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);

    __ Align(kSystemPointerSize);
    __ bind(&table_2);
    __ dq(&case_2);
    __ dq(&case_3);
    __ dq(&case_4);
    __ bind(&table_1);
    __ dq(&case_0);
    __ dq(&case_1);
#elif V8_TARGET_ARCH_ARM64
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ Adr(x1, &table_1);
    __ Ldr(x1, MemOperand(x1, x0, LSL, kSystemPointerSizeLog2));
    __ Br(x1);

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ Adr(x1, &table_2);
    __ Ldr(x1, MemOperand(x1, x2, LSL, kSystemPointerSizeLog2));
    __ Br(x1);

    __ Bind(&case_2);
    __ ret();

    __ Bind(&case_3);
    __ ret();

    __ Bind(&case_4);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Align(kSystemPointerSize);
      __ Bind(&table_2);
      __ dcptr(&case_2);
      __ dcptr(&case_3);
      __ dcptr(&case_4);
      __ Bind(&table_1);
      __ dcptr(&case_0);
      __ dcptr(&case_1);
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationSucceeds(i_isolate, masm);
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateControlFlowRelativeJumpTable) {
  Isolate* i_isolate = this->i_isolate();

  // Valid out-of-line 4-byte relative jump tables emitted contiguously at the
  // end of the code.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table_1, table_2, case_0, case_1, case_2, case_3;
#if V8_TARGET_ARCH_X64
    __ Move(kRootRegister, ExternalReference::isolate_root(i_isolate));
    __ leaq(rcx, Operand(&table_1));
    __ movsxlq(rax, Operand(rcx, rax, times_4, 0));
    __ addq(rax, rcx);
    __ jmp(rax);

    __ bind(&case_0);
    __ ret(0);

    __ bind(&case_1);
    __ leaq(rcx, Operand(&table_2));
    __ movsxlq(rdx, Operand(rcx, rdx, times_4, 0));
    __ addq(rdx, rcx);
    __ jmp(rdx);

    __ bind(&case_2);
    __ ret(0);

    __ bind(&case_3);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);

    __ Align(4);
    __ bind(&table_1);
    __ WriteBuiltinJumpTableEntry(&case_0, table_1.pos());
    __ WriteBuiltinJumpTableEntry(&case_1, table_1.pos());
    __ bind(&table_2);
    __ WriteBuiltinJumpTableEntry(&case_2, table_2.pos());
    __ WriteBuiltinJumpTableEntry(&case_3, table_2.pos());
    __ WriteBuiltinJumpTableEntry(&case_2, table_2.pos());
#elif V8_TARGET_ARCH_ARM64
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ Adr(x1, &table_1, MacroAssembler::kAdrFar);
    __ Ldrsw(x2, MemOperand(x1, x0, LSL, 2));
    __ Add(x2, x1, x2);
    __ Br(x2);

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ Adr(x1, &table_2);
    __ Ldrsw(x2, MemOperand(x1, x3, LSL, 2));
    __ Add(x2, x1, x2);
    __ Br(x2);

    __ Bind(&case_2);
    __ ret();

    __ Bind(&case_3);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table_1);
      __ WriteJumpTableEntry(&case_0, table_1.pos());
      __ WriteJumpTableEntry(&case_1, table_1.pos());
      __ Bind(&table_2);
      __ WriteJumpTableEntry(&case_2, table_2.pos());
      __ WriteJumpTableEntry(&case_3, table_2.pos());
      __ WriteJumpTableEntry(&case_2, table_2.pos());
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationSucceeds(i_isolate, masm);
  }

  // Invalid state propagated through a 4-byte relative jump table.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
#if V8_TARGET_ARCH_X64
    __ leaq(rcx, Operand(&table));
    __ movsxlq(rax, Operand(rcx, rax, times_4, 0));
    __ addq(rax, rcx);
    __ jmp(rax);

    __ bind(&case_0);
    __ ret(0);

    __ bind(&case_1);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret(0);

    __ Align(4);
    __ bind(&table);
    __ WriteBuiltinJumpTableEntry(&case_0, table.pos());
    __ WriteBuiltinJumpTableEntry(&case_1, table.pos());
#elif V8_TARGET_ARCH_ARM64
    __ Adr(x1, &table, MacroAssembler::kAdrFar);
    __ Ldrsw(x2, MemOperand(x1, x0, LSL, 2));
    __ Add(x2, x1, x2);
    __ Br(x2);

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table);
      __ WriteJumpTableEntry(&case_0, table.pos());
      __ WriteJumpTableEntry(&case_1, table.pos());
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(
        i_isolate, masm,
        "Cage base register initialization uses invalid root register");
  }

  // Jump table entry targeting non-instruction data fails validation.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0;
#if V8_TARGET_ARCH_X64
    __ leaq(rcx, Operand(&table));
    __ movsxlq(rax, Operand(rcx, rax, times_4, 0));
    __ addq(rax, rcx);
    __ jmp(rax);

    __ bind(&case_0);
    __ ret(0);

    __ Align(4);
    __ bind(&table);
    __ WriteBuiltinJumpTableEntry(&case_0, table.pos());
    __ WriteBuiltinJumpTableEntry(&table, table.pos());
#elif V8_TARGET_ARCH_ARM64
    __ Adr(x1, &table, MacroAssembler::kAdrFar);
    __ Ldrsw(x2, MemOperand(x1, x0, LSL, 2));
    __ Add(x2, x1, x2);
    __ Br(x2);

    __ Bind(&case_0);
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table);
      __ WriteJumpTableEntry(&case_0, table.pos());
      __ WriteJumpTableEntry(&table, table.pos());
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(i_isolate, masm,
                         "Jump table entry targets non-instruction address");
  }

  // Jump table whose dispatch sequence does not strictly match (e.g. broken by
  // an intervening `nop`) leaves an unmatched skipped jump table and fails
  // validation.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
#if V8_TARGET_ARCH_X64
    __ leaq(rcx, Operand(&table));
    __ movsxlq(rax, Operand(rcx, rax, times_4, 0));
    __ nop();
    __ addq(rax, rcx);
    __ jmp(rax);

    __ bind(&case_0);
    __ ret(0);

    __ bind(&case_1);
    __ ret(0);

    __ Align(4);
    __ bind(&table);
    __ WriteBuiltinJumpTableEntry(&case_0, table.pos());
    __ WriteBuiltinJumpTableEntry(&case_1, table.pos());
#elif V8_TARGET_ARCH_ARM64
    __ Adr(x1, &table, MacroAssembler::kAdrFar);
    __ Ldrsw(x2, MemOperand(x1, x0, LSL, 2));
    __ nop();
    __ Add(x2, x1, x2);
    __ Br(x2);

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table);
      __ WriteJumpTableEntry(&case_0, table.pos());
      __ WriteJumpTableEntry(&case_1, table.pos());
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }
}

TEST_F(GeneratedCodeValidatorTest,
       ValidateControlFlowJumpTablePrefixInteriorTargetFails) {
  Isolate* i_isolate = this->i_isolate();

  // Direct branch targeting the middle of a jump-table dispatch sequence
  // (skipping `leaq`/`adr`) fails validation.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, mid_prefix, case_0, case_1;
#if V8_TARGET_ARCH_X64
    __ j(equal, &mid_prefix);
    __ leaq(rcx, Operand(&table));
    __ bind(&mid_prefix);
    __ jmp(Operand(rcx, rax, times_8, 0));

    __ bind(&case_0);
    __ ret(0);

    __ bind(&case_1);
    __ ret(0);

    __ Align(kSystemPointerSize);
    __ bind(&table);
    __ dq(&case_0);
    __ dq(&case_1);
#elif V8_TARGET_ARCH_ARM64
    __ B(eq, &mid_prefix);
    {
      Assembler::BlockPoolsScope block_pools(&masm, 3 * kInstrSize);
      __ Adr(x1, &table);
      __ Bind(&mid_prefix);
      __ Ldr(x1, MemOperand(x1, x0, LSL, kSystemPointerSizeLog2));
      __ Br(x1);
    }

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Align(kSystemPointerSize);
      __ Bind(&table);
      __ dcptr(&case_0);
      __ dcptr(&case_1);
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(
        i_isolate, masm,
        "Control flow edge targets interior of jump table dispatch sequence");
  }

  // Jump-table entry targeting the `jmp`/`br` instruction of its own dispatch
  // sequence fails validation.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, jump_instr, case_0;
#if V8_TARGET_ARCH_X64
    __ leaq(rcx, Operand(&table));
    __ movsxlq(rax, Operand(rcx, rax, times_4, 0));
    __ addq(rax, rcx);
    __ bind(&jump_instr);
    __ jmp(rax);

    __ bind(&case_0);
    __ ret(0);

    __ Align(4);
    __ bind(&table);
    __ WriteBuiltinJumpTableEntry(&case_0, table.pos());
    __ WriteBuiltinJumpTableEntry(&jump_instr, table.pos());
#elif V8_TARGET_ARCH_ARM64
    {
      Assembler::BlockPoolsScope block_pools(
          &masm, (PatchingAssembler::kAdrFarPatchableNInstrs + 3) * kInstrSize);
      __ Adr(x1, &table, MacroAssembler::kAdrFar);
      __ Ldrsw(x2, MemOperand(x1, x0, LSL, 2));
      __ Add(x2, x1, x2);
      __ Bind(&jump_instr);
      __ Br(x2);
    }

    __ Bind(&case_0);
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table);
      __ WriteJumpTableEntry(&case_0, table.pos());
      __ WriteJumpTableEntry(&jump_instr, table.pos());
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationFails(
        i_isolate, masm,
        "Control flow edge targets interior of jump table dispatch sequence");
  }

  // Branch targeting the start (`prefix_start_pc`) of a jump-table dispatch
  // sequence is valid.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, prefix_start, case_0, case_1;
#if V8_TARGET_ARCH_X64
    __ j(equal, &prefix_start);
    __ nop();
    __ bind(&prefix_start);
    __ leaq(rcx, Operand(&table));
    __ jmp(Operand(rcx, rax, times_8, 0));

    __ bind(&case_0);
    __ ret(0);

    __ bind(&case_1);
    __ ret(0);

    __ Align(kSystemPointerSize);
    __ bind(&table);
    __ dq(&case_0);
    __ dq(&case_1);
#elif V8_TARGET_ARCH_ARM64
    __ B(eq, &prefix_start);
    __ nop();
    {
      Assembler::BlockPoolsScope block_pools(&masm, 3 * kInstrSize);
      __ Bind(&prefix_start);
      __ Adr(x1, &table);
      __ Ldr(x1, MemOperand(x1, x0, LSL, kSystemPointerSizeLog2));
      __ Br(x1);
    }

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ ret();

    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Align(kSystemPointerSize);
      __ Bind(&table);
      __ dcptr(&case_0);
      __ dcptr(&case_1);
    }
#else
#error "Unsupported architecture for GeneratedCodeValidatorTest"
#endif
    CheckValidationSucceeds(i_isolate, masm);
  }
}

#if V8_TARGET_ARCH_ARM64

TEST_F(GeneratedCodeValidatorTest, ValidateConstantPool) {
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

  // The constant pool after the return is data, which validation skips.
  __ Ldr(x0, i_isolate->factory()->undefined_value());
  __ ret();

  CheckValidationSucceeds(i_isolate, masm);
}

TEST_F(GeneratedCodeValidatorTest, ValidateCageBaseWritebackFails) {
  static_assert(kPtrComprCageBaseRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                      buffer->CreateView());

  // Pre-indexed load with writeback updating the cage base register.
  __ Ldr(x0, MemOperand(kPtrComprCageBaseRegister, 16, PreIndex));
  __ ret();

  CheckValidationFails(i_isolate, masm,
                       "Instruction accesses cage bage register at operand 1");
}

TEST_F(GeneratedCodeValidatorTest, ValidateRootRegisterPartialInitFails) {
  static_assert(kRootRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  const Address isolate_root = ExternalReference::isolate_root(i_isolate).raw();

  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    __ movz(kRootRegister, isolate_root & 0xFFFF, 0);
    __ ret();

    CheckValidationFails(i_isolate, masm,
                         "Root register initialization interrupted");
  }

  // `movk` without a preceding `movz`.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    __ movk(kRootRegister, isolate_root & 0xFFFF, 0);
    __ ret();

    CheckValidationFails(i_isolate, masm,
                         "Instruction accesses root register at operand 0");
  }

  // `movz` while root register initialization is already in progress.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    __ movz(kRootRegister, isolate_root & 0xFFFF, 0);
    __ movz(kRootRegister, (isolate_root >> 16) & 0xFFFF, 16);
    __ ret();

    CheckValidationFails(i_isolate, masm,
                         "Instruction accesses root register at operand 0");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateRootRegisterPartialInitMergeFails) {
  static_assert(kRootRegister != no_reg);
  Isolate* i_isolate = this->i_isolate();
  const Address isolate_root = ExternalReference::isolate_root(i_isolate).raw();

  // Case 1: One incoming path to `merge_block` has partially initialized the
  // root register while the other has not started initialization.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    Label merge_block;
    __ B(eq, &merge_block);
    __ movz(kRootRegister, isolate_root & 0xFFFF, 0);

    __ Bind(&merge_block);
    __ ret();

    CheckValidationFails(i_isolate, masm,
                         "Root register initialization interrupted");
  }

  // Case 2: Two incoming paths to `merge_block` both partially initialize the
  // root register, but set different 16-bit chunks via `movz`, so the root
  // register initialization remains incomplete after the remaining `movk`
  // instructions.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    int first_shift = -1;
    int second_shift = -1;
    for (int shift = 0; shift < 64; shift += 16) {
      uint64_t chunk = (isolate_root >> shift) & 0xFFFF;
      if (chunk == 0) continue;
      if (first_shift == -1) {
        first_shift = shift;
      } else if (second_shift == -1) {
        second_shift = shift;
        break;
      }
    }
    CHECK_NE(first_shift, -1);
    CHECK_NE(second_shift, -1);

    Label else_block, merge_block;
    __ B(eq, &else_block);
    __ movz(kRootRegister, (isolate_root >> first_shift) & 0xFFFF, first_shift);
    __ B(&merge_block);

    __ Bind(&else_block);
    __ movz(kRootRegister, (isolate_root >> second_shift) & 0xFFFF,
            second_shift);

    __ Bind(&merge_block);
    for (int shift = 0; shift < 64; shift += 16) {
      uint64_t chunk = (isolate_root >> shift) & 0xFFFF;
      if (chunk == 0 || shift == first_shift) continue;
      __ Movk(kRootRegister, chunk, shift);
    }
    __ ret();

    CheckValidationFails(i_isolate, masm,
                         "Root register initialization interrupted");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateSystemRegisterWrites) {
  Isolate* i_isolate = this->i_isolate();

  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    // Writing to system register should fail validation.
    __ Msr(NZCV, x0);
    __ ret();

    CheckValidationFails(i_isolate, masm,
                         "Instruction writes to prohibited system registers");
  }

  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    // Raw ARM64 encoding for `msr daifset, #2` (opcode 0xd50342df)
    __ db(0xdf);
    __ db(0x42);
    __ db(0x03);
    __ db(0xd5);
    __ ret();

    CheckValidationFails(i_isolate, masm,
                         "Instruction writes to prohibited system registers");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateAsmLocationControlFlow) {
  Isolate* i_isolate = this->i_isolate();

  // Entry instruction is `ASM_LOCATION`, and a jump targets a label bound
  // right before another `ASM_LOCATION`. State should propagate through both.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    Label target;
    ASM_LOCATION("GeneratedCodeValidatorTest::entry");
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ B(&target);
    __ ret();

    __ Bind(&target);
    ASM_LOCATION("GeneratedCodeValidatorTest::target");
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();

    CheckValidationSucceeds(i_isolate, masm);
  }

  // Jumping to a label bound right before `ASM_LOCATION` without initializing
  // the root register should propagate the invalid state through `ASM_LOCATION`
  // and fail validation.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    Label skip_init;
    __ B(&skip_init);
    __ Mov(kRootRegister, Operand(ExternalReference::isolate_root(i_isolate)));
    __ ret();

    __ Bind(&skip_init);
    ASM_LOCATION("GeneratedCodeValidatorTest::skip_init");
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
    __ ret();

    CheckValidationFails(
        i_isolate, masm,
        "Cage base register initialization uses invalid root register");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateSwitchWithPendingConstantPool) {
  Isolate* i_isolate = this->i_isolate();

  // Force a pending constant pool check right across `MacroAssembler::Switch`'s
  // dispatch sequence (`Adr`/`Ldr`/`Br`). `Switch`'s `BlockPoolsScope` must
  // flush the constant pool before `Adr` rather than splitting the dispatch
  // sequence.
  for (int offset_in_instrs = 1; offset_in_instrs <= 5; ++offset_in_instrs) {
    auto buffer = AllocateAssemblerBuffer(128 * KB);
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());

    __ Ldr(x2, i_isolate->factory()->undefined_value());
    const int target_offset =
        static_cast<int>(ConstantPool::kApproxDistToPool64) -
        offset_in_instrs * kInstrSize;
    while (masm.pc_offset() < target_offset) {
      __ nop();
    }

    Label case_0, case_1;
    Label* cases[] = {&case_0, &case_1};
    __ Switch(x1, x0, 0, cases, 2);
    __ ret();

    __ Bind(&case_0);
    __ ret();

    __ Bind(&case_1);
    __ ret();

    CheckValidationSucceeds(i_isolate, masm);
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateJumpTableZeroRegAndAdrFarFails) {
  Isolate* i_isolate = this->i_isolate();

  // Pattern 1 with `table_reg == kZeroRegCode` (`xzr` in `adr`, `sp` in `ldr`).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    {
      Assembler::BlockPoolsScope block_pools(&masm, 3 * kInstrSize);
      __ adr(xzr, &table);
      __ ldr(x1, MemOperand(sp, x0, LSL, kSystemPointerSizeLog2));
      __ br(x1);
    }
    __ Bind(&case_0);
    __ ret();
    __ Bind(&case_1);
    __ ret();
    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Align(kSystemPointerSize);
      __ Bind(&table);
      __ dcptr(&case_0);
      __ dcptr(&case_1);
    }
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }

  // Pattern 2 with `offset_reg == kZeroRegCode` (`xzr`), which discards the
  // loaded offset and jumps straight into the jump table.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    {
      Assembler::BlockPoolsScope block_pools(&masm, 4 * kInstrSize);
      __ adr(x1, &table);
      __ ldrsw(xzr, MemOperand(x1, x0, LSL, 2));
      __ add(x2, x1, xzr);
      __ br(x2);
    }
    __ Bind(&case_0);
    __ ret();
    __ Bind(&case_1);
    __ ret();
    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table);
      __ WriteJumpTableEntry(&case_0, table.pos());
      __ WriteJumpTableEntry(&case_1, table.pos());
    }
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }

  // `TryMatchAdr` Case 3 with `scratch_reg == kZeroRegCode` (`xzr`).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    {
      Assembler::BlockPoolsScope block_pools(
          &masm, (PatchingAssembler::kAdrFarPatchableNInstrs + 3) * kInstrSize);
      __ adr(x1, &table);
      __ movz(xzr, 0, 16);
      __ add(x1, x1, xzr);
      __ ldrsw(x2, MemOperand(x1, x0, LSL, 2));
      __ add(x2, x1, x2);
      __ br(x2);
    }
    __ Bind(&case_0);
    __ ret();
    __ Bind(&case_1);
    __ ret();
    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table);
      __ WriteJumpTableEntry(&case_0, table.pos());
      __ WriteJumpTableEntry(&case_1, table.pos());
    }
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }

  // `TryMatchAdr` Case 3 with non-zero bits `[20:16]` in `adr`'s 21-bit
  // immediate. At runtime `adr` + `add` adds `0x10020 + 0x10000`, whereas
  // masking `adr`'s immediate to 16 bits would falsely match `table` at
  // `+0x10020`.
  {
    auto buffer = AllocateAssemblerBuffer(128 * KB);
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    {
      Assembler::BlockPoolsScope block_pools(
          &masm, (PatchingAssembler::kAdrFarPatchableNInstrs + 3) * kInstrSize);
      __ adr(x1, &table);
      __ movz(x3, 1, 16);
      __ add(x1, x1, x3);
      __ ldrsw(x2, MemOperand(x1, x0, LSL, 2));
      __ add(x2, x1, x2);
      __ br(x2);
    }
    __ Bind(&case_0);
    __ ret();
    __ Bind(&case_1);
    __ ret();
    while (masm.pc_offset() < 0x10020) {
      __ nop();
    }
    {
      Assembler::BlockPoolsScope block_pools(&masm);
      __ Bind(&table);
      __ WriteJumpTableEntry(&case_0, table.pos());
      __ WriteJumpTableEntry(&case_1, table.pos());
    }
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateFarPatchedAdrJumpTable) {
  auto buffer = AllocateAssemblerBuffer(2 * MB);
  MacroAssembler masm(i_isolate(), CodeObjectRequired{false},
                      buffer->CreateView());
  Label table, target;
  __ Adr(x1, &table, MacroAssembler::kAdrFar);
  __ Ldrsw(x2, MemOperand(x1, x0, LSL, 2));
  __ Add(x2, x1, x2);
  __ Br(x2);
  __ Bind(&target);
  __ ret();
  // Pad past 1 MiB (bit 15 of low16 set) to hit PatchAdrFar (Case 3).
  while (masm.pc_offset() < 1 * MB + 0x8000) {
    __ nop();
  }
  {
    Assembler::BlockPoolsScope block_pools(&masm);
    __ Bind(&table);
    __ WriteJumpTableEntry(&target, table.pos());
  }
  CheckValidationSucceeds(i_isolate(), masm);
}

#endif  // V8_TARGET_ARCH_ARM64

#if V8_TARGET_ARCH_X64

TEST_F(GeneratedCodeValidatorTest, ValidateSegmentRegisterFails) {
  Isolate* i_isolate = this->i_isolate();

  // Instruction with segment override prefix.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    // mov rax, [fs:rax]
    __ db(0x64);
    __ db(0x48);
    __ db(0x8B);
    __ db(0x00);
    __ ret(0);

    CheckValidationFails(i_isolate, masm,
                         "Instruction uses a segment register");
  }
  // Instruction with segment register operand.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    // mov fs, ax
    __ db(0x8E);
    __ db(0xE0);
    __ ret(0);

    CheckValidationFails(i_isolate, masm,
                         "Instruction uses a segment register at operand 0");
  }
}

TEST_F(GeneratedCodeValidatorTest, ValidateJumpTablePrefixOverridesFail) {
  Isolate* i_isolate = this->i_isolate();

  // `0x67` address-size override on `leaq` (truncates `rip` to 32-bit `eip`).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    __ db(0x67);
    __ leaq(rcx, Operand(&table));
    __ jmp(Operand(rcx, rax, times_8, 0));
    __ bind(&case_0);
    __ ret(0);
    __ bind(&case_1);
    __ ret(0);
    __ Align(kSystemPointerSize);
    __ bind(&table);
    __ dq(&case_0);
    __ dq(&case_1);
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }

  // `0x67` address-size override on Pattern 1 `jmp [mem]`.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    __ leaq(rcx, Operand(&table));
    __ db(0x67);
    __ jmp(Operand(rcx, rax, times_8, 0));
    __ bind(&case_0);
    __ ret(0);
    __ bind(&case_1);
    __ ret(0);
    __ Align(kSystemPointerSize);
    __ bind(&table);
    __ dq(&case_0);
    __ dq(&case_1);
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }

  // `0x66` operand-size override on Pattern 1 `jmp [mem]` (16-bit jump).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    __ leaq(rcx, Operand(&table));
    __ db(0x66);
    __ jmp(Operand(rcx, rax, times_8, 0));
    __ bind(&case_0);
    __ ret(0);
    __ bind(&case_1);
    __ ret(0);
    __ Align(kSystemPointerSize);
    __ bind(&table);
    __ dq(&case_0);
    __ dq(&case_1);
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }

  // `0x67` address-size override on Pattern 2 `movsxlq`.
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    __ leaq(rcx, Operand(&table));
    __ db(0x67);
    __ movsxlq(rax, Operand(rcx, rax, times_4, 0));
    __ addq(rax, rcx);
    __ jmp(rax);
    __ bind(&case_0);
    __ ret(0);
    __ bind(&case_1);
    __ ret(0);
    __ Align(4);
    __ bind(&table);
    __ WriteBuiltinJumpTableEntry(&case_0, table.pos());
    __ WriteBuiltinJumpTableEntry(&case_1, table.pos());
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }

  // `0x66` operand-size override on Pattern 2 `jmp reg` (16-bit jump on AMD64).
  {
    auto buffer = AllocateAssemblerBuffer();
    MacroAssembler masm(i_isolate, CodeObjectRequired{false},
                        buffer->CreateView());
    Label table, case_0, case_1;
    __ leaq(rcx, Operand(&table));
    __ movsxlq(rax, Operand(rcx, rax, times_4, 0));
    __ addq(rax, rcx);
    __ db(0x66);
    __ jmp(rax);
    __ bind(&case_0);
    __ ret(0);
    __ bind(&case_1);
    __ ret(0);
    __ Align(4);
    __ bind(&table);
    __ WriteBuiltinJumpTableEntry(&case_0, table.pos());
    __ WriteBuiltinJumpTableEntry(&case_1, table.pos());
    CheckValidationFails(
        i_isolate, masm,
        "Skipped jump table has no matching dispatch sequence");
  }
}

#endif  // V8_TARGET_ARCH_X64

#undef __

}  // namespace internal
}  // namespace v8

#endif  // V8_ENABLE_GENERATED_CODE_VALIDATOR
