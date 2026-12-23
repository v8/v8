// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/codegen/register-configuration.h"

#include <vector>

#include "testing/gtest-support.h"

namespace v8 {
namespace internal {

const MachineRepresentation kFloat32 = MachineRepresentation::kFloat32;
const MachineRepresentation kFloat64 = MachineRepresentation::kFloat64;
const MachineRepresentation kSimd128 = MachineRepresentation::kSimd128;

template <AliasingKind kAliasing>
std::vector<int> GetAliasesVec(MachineRepresentation rep, int index,
                               MachineRepresentation other_rep) {
  auto r = RegisterConfiguration::GetAliases<kAliasing>(rep, index, other_rep);
  return std::vector<int>(r.begin(), r.end());
}

class RegisterConfigurationUnitTest : public ::testing::Test {
 public:
  RegisterConfigurationUnitTest() = default;
  ~RegisterConfigurationUnitTest() override = default;
};

TEST_F(RegisterConfigurationUnitTest, BasicProperties) {
  const int kNumGeneralRegs = 3;
  const int kNumDoubleRegs = 4;
  const int kNumAllocatableGeneralRegs = 2;
  const int kNumAllocatableDoubleRegs = 2;
  int general_codes[kNumAllocatableGeneralRegs] = {1, 2};
  int double_codes[kNumAllocatableDoubleRegs] = {2, 3};

  RegisterConfiguration test(AliasingKind::kOverlap, kNumGeneralRegs,
                             kNumDoubleRegs, 0, 0, kNumAllocatableGeneralRegs,
                             kNumAllocatableDoubleRegs, 0, 0, general_codes,
                             double_codes);

  EXPECT_EQ(test.num_general_registers(), kNumGeneralRegs);
  EXPECT_EQ(test.num_double_registers(), kNumDoubleRegs);
  EXPECT_EQ(test.num_allocatable_general_registers(),
            kNumAllocatableGeneralRegs);
  EXPECT_EQ(test.num_allocatable_double_registers(), kNumAllocatableDoubleRegs);
  EXPECT_EQ(test.num_allocatable_float_registers(), kNumAllocatableDoubleRegs);
  EXPECT_EQ(test.num_allocatable_simd128_registers(),
            kNumAllocatableDoubleRegs);
#if V8_TARGET_ARCH_X64
  EXPECT_EQ(test.num_allocatable_simd256_registers(),
            kNumAllocatableDoubleRegs);
#endif

  EXPECT_EQ(test.allocatable_general_codes_mask(),
            (1 << general_codes[0]) | (1 << general_codes[1]));
  EXPECT_EQ(test.GetAllocatableGeneralCode(0), general_codes[0]);
  EXPECT_EQ(test.GetAllocatableGeneralCode(1), general_codes[1]);
  EXPECT_EQ(test.allocatable_double_codes_mask(),
            (1 << double_codes[0]) | (1 << double_codes[1]));
  EXPECT_EQ(test.GetAllocatableFloatCode(0), double_codes[0]);
  EXPECT_EQ(test.GetAllocatableDoubleCode(0), double_codes[0]);
  EXPECT_EQ(test.GetAllocatableSimd128Code(0), double_codes[0]);
  EXPECT_EQ(test.GetAllocatableFloatCode(1), double_codes[1]);
  EXPECT_EQ(test.GetAllocatableDoubleCode(1), double_codes[1]);
  EXPECT_EQ(test.GetAllocatableSimd128Code(1), double_codes[1]);
}

TEST_F(RegisterConfigurationUnitTest, CombineAliasing) {
  const int kNumGeneralRegs = 3;
  const int kNumDoubleRegs = 4;
  const int kNumAllocatableGeneralRegs = 2;
  const int kNumAllocatableDoubleRegs = 3;
  int general_codes[] = {1, 2};
  int double_codes[] = {2, 3, 16};  // reg 16 should not alias registers 32, 33.

  RegisterConfiguration test(AliasingKind::kCombine, kNumGeneralRegs,
                             kNumDoubleRegs, 0, 0, kNumAllocatableGeneralRegs,
                             kNumAllocatableDoubleRegs, 0, 0, general_codes,
                             double_codes);

  // There are 3 allocatable double regs, but only 2 can alias float regs.
  EXPECT_EQ(test.num_allocatable_float_registers(), 4);

  // Test that float registers combine in pairs to form double registers.
  EXPECT_EQ(test.GetAllocatableFloatCode(0), double_codes[0] * 2);
  EXPECT_EQ(test.GetAllocatableFloatCode(1), double_codes[0] * 2 + 1);
  EXPECT_EQ(test.GetAllocatableFloatCode(2), double_codes[1] * 2);
  EXPECT_EQ(test.GetAllocatableFloatCode(3), double_codes[1] * 2 + 1);

  // There are 3 allocatable double regs, but only 2 pair to form 1 SIMD reg.
  EXPECT_EQ(test.num_allocatable_simd128_registers(), 1);

  // Test that even-odd pairs of double regs combine to form a SIMD reg.
  EXPECT_EQ(test.GetAllocatableSimd128Code(0), double_codes[0] / 2);

  auto AreAliases = RegisterConfiguration::AreAliases<AliasingKind::kCombine>;
  auto GetAliases = GetAliasesVec<AliasingKind::kCombine>;

  // Registers alias themselves.
  EXPECT_TRUE(AreAliases(kFloat32, 0, kFloat32, 0));
  EXPECT_TRUE(AreAliases(kFloat64, 0, kFloat64, 0));
  EXPECT_TRUE(AreAliases(kSimd128, 0, kSimd128, 0));
  // Registers don't alias other registers of the same size.
  EXPECT_FALSE(AreAliases(kFloat32, 1, kFloat32, 0));
  EXPECT_FALSE(AreAliases(kFloat64, 1, kFloat64, 0));
  EXPECT_FALSE(AreAliases(kSimd128, 1, kSimd128, 0));
  // Float registers combine in pairs to alias a double with index / 2, and
  // in 4's to alias a simd128 with index / 4.
  EXPECT_TRUE(AreAliases(kFloat32, 0, kFloat64, 0));
  EXPECT_TRUE(AreAliases(kFloat32, 1, kFloat64, 0));
  EXPECT_TRUE(AreAliases(kFloat32, 0, kSimd128, 0));
  EXPECT_TRUE(AreAliases(kFloat32, 1, kSimd128, 0));
  EXPECT_TRUE(AreAliases(kFloat32, 2, kSimd128, 0));
  EXPECT_TRUE(AreAliases(kFloat32, 3, kSimd128, 0));
  EXPECT_TRUE(AreAliases(kFloat64, 0, kFloat32, 0));
  EXPECT_TRUE(AreAliases(kFloat64, 0, kFloat32, 1));
  EXPECT_TRUE(AreAliases(kSimd128, 0, kFloat32, 0));
  EXPECT_TRUE(AreAliases(kSimd128, 0, kFloat32, 1));
  EXPECT_TRUE(AreAliases(kSimd128, 0, kFloat32, 2));
  EXPECT_TRUE(AreAliases(kSimd128, 0, kFloat32, 3));

  EXPECT_FALSE(AreAliases(kFloat32, 0, kFloat64, 1));
  EXPECT_FALSE(AreAliases(kFloat32, 1, kFloat64, 1));
  EXPECT_FALSE(AreAliases(kFloat32, 0, kSimd128, 1));
  EXPECT_FALSE(AreAliases(kFloat32, 1, kSimd128, 1));
  EXPECT_FALSE(AreAliases(kFloat64, 0, kSimd128, 1));
  EXPECT_FALSE(AreAliases(kFloat64, 1, kSimd128, 1));
  EXPECT_FALSE(AreAliases(kFloat64, 1, kFloat32, 1));
  EXPECT_FALSE(AreAliases(kFloat64, 1, kFloat32, 4));
  EXPECT_FALSE(AreAliases(kSimd128, 0, kFloat32, 4));
  EXPECT_FALSE(AreAliases(kFloat64, RegisterConfiguration::kMaxFPRegisters / 2,
                          kFloat32, 0));
  EXPECT_FALSE(AreAliases(kSimd128, RegisterConfiguration::kMaxFPRegisters / 4,
                          kFloat32, 0));

  EXPECT_TRUE(AreAliases(kFloat64, 0, kFloat32, 1));
  EXPECT_TRUE(AreAliases(kFloat64, 1, kFloat32, 2));
  EXPECT_TRUE(AreAliases(kFloat64, 1, kFloat32, 3));
  EXPECT_TRUE(AreAliases(kFloat64, 2, kFloat32, 4));
  EXPECT_TRUE(AreAliases(kFloat64, 2, kFloat32, 5));

  EXPECT_TRUE(AreAliases(kSimd128, 0, kFloat64, 1));
  EXPECT_TRUE(AreAliases(kSimd128, 1, kFloat64, 2));
  EXPECT_TRUE(AreAliases(kSimd128, 1, kFloat64, 3));
  EXPECT_TRUE(AreAliases(kSimd128, 2, kFloat64, 4));
  EXPECT_TRUE(AreAliases(kSimd128, 2, kFloat64, 5));

  EXPECT_EQ(GetAliases(kFloat32, 0, kFloat32), (std::vector<int>{0}));
  EXPECT_EQ(GetAliases(kFloat64, 1, kFloat64), (std::vector<int>{1}));
  EXPECT_EQ(GetAliases(kFloat32, 0, kFloat64), (std::vector<int>{0}));
  EXPECT_EQ(GetAliases(kFloat32, 1, kFloat64), (std::vector<int>{0}));
  EXPECT_EQ(GetAliases(kFloat32, 2, kFloat64), (std::vector<int>{1}));
  EXPECT_EQ(GetAliases(kFloat32, 3, kFloat64), (std::vector<int>{1}));
  EXPECT_EQ(GetAliases(kFloat64, 0, kFloat32), (std::vector<int>{0, 1}));
  EXPECT_EQ(GetAliases(kFloat64, 1, kFloat32), (std::vector<int>{2, 3}));

  // Non-allocatable codes still alias.
  EXPECT_EQ(GetAliases(kFloat64, 2, kFloat32), (std::vector<int>{4, 5}));
  EXPECT_EQ(GetAliases(kSimd128, 0, kFloat32), (std::vector<int>{0, 1, 2, 3}));
  EXPECT_EQ(GetAliases(kSimd128, 1, kFloat64), (std::vector<int>{2, 3}));
  // Highest valid indices below the empty cutoffs.
  EXPECT_EQ(GetAliases(kFloat64, RegisterConfiguration::kMaxFPRegisters / 2 - 1,
                       kFloat32),
            (std::vector<int>{RegisterConfiguration::kMaxFPRegisters - 2,
                              RegisterConfiguration::kMaxFPRegisters - 1}));
  EXPECT_EQ(GetAliases(kSimd128, RegisterConfiguration::kMaxFPRegisters / 4 - 1,
                       kFloat32),
            (std::vector<int>{RegisterConfiguration::kMaxFPRegisters - 4,
                              RegisterConfiguration::kMaxFPRegisters - 3,
                              RegisterConfiguration::kMaxFPRegisters - 2,
                              RegisterConfiguration::kMaxFPRegisters - 1}));
  // High numbered double and simd regs don't alias nonexistent float registers.
  EXPECT_TRUE(
      GetAliases(kFloat64, RegisterConfiguration::kMaxFPRegisters / 2, kFloat32)
          .empty());
  EXPECT_TRUE(GetAliases(kFloat64,
                         RegisterConfiguration::kMaxFPRegisters / 2 + 1,
                         kFloat32)
                  .empty());
  EXPECT_TRUE(
      GetAliases(kFloat64, RegisterConfiguration::kMaxFPRegisters - 1, kFloat32)
          .empty());
  EXPECT_TRUE(
      GetAliases(kSimd128, RegisterConfiguration::kMaxFPRegisters / 4, kFloat32)
          .empty());

  // GP representations only alias themselves.
  EXPECT_EQ(GetAliases(MachineRepresentation::kWord32, 3,
                       MachineRepresentation::kTagged),
            (std::vector<int>{3}));
  EXPECT_FALSE(AreAliases(MachineRepresentation::kWord32, 1,
                          MachineRepresentation::kTagged, 2));

  // kOverlap and kIndependent alias only by matching register index.
  EXPECT_EQ(GetAliasesVec<AliasingKind::kOverlap>(kFloat64, 1, kFloat32),
            (std::vector<int>{1}));
  EXPECT_TRUE(RegisterConfiguration::AreAliases<AliasingKind::kOverlap>(
      kFloat32, 3, kSimd128, 3));
  EXPECT_EQ(GetAliasesVec<AliasingKind::kIndependent>(kFloat64, 2, kFloat32),
            (std::vector<int>{2}));
  EXPECT_FALSE(RegisterConfiguration::AreAliases<AliasingKind::kIndependent>(
      kSimd128, 0, kSimd128, 1));
}

}  // namespace internal
}  // namespace v8
