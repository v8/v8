// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/objects/simd.h"

#ifdef V8_SIMD_ONE_BYTE_SEARCH

#include <algorithm>
#include <cstring>

// Highway compiles this file once per target; see foreach_target.h.
#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "src/objects/simd-search.cc"
#include "hwy/foreach_target.h"
#include "hwy/highway.h"
#include "src/base/bits.h"
#include "src/base/logging.h"

HWY_BEFORE_NAMESPACE();
namespace v8::internal::HWY_NAMESPACE {
namespace {

namespace hw = hwy::HWY_NAMESPACE;

// Each false positive costs up to |pattern_length| character comparisons. The
// search bails out once their total exceeds the distance scanned plus an
// allowance of kSimdSearchBaseAllowance + 2 * |pattern_length|, so the verify
// work stays linear in the subject length while a few early false positives
// do not trigger a switch to the slower fallback.
constexpr int kSimdSearchBaseAllowance = 64;

// Checks the candidates flagged by the first+last character filter, in
// ascending order.
class OneByteCandidateVerifier {
 public:
  OneByteCandidateVerifier(base::Vector<const uint8_t> subject,
                           base::Vector<const uint8_t> pattern, int start_index,
                           bool allow_bailout, int* resume_index)
      : subject_(subject.data()),
        pattern_(pattern.data()),
        pattern_length_(pattern.length()),
        start_index_(start_index),
        allow_bailout_(allow_bailout),
        badness_(-kSimdSearchBaseAllowance - 2 * pattern.length()),
        resume_index_(resume_index) {}

  const uint8_t* subject() const { return subject_; }
  int last_offset() const { return pattern_length_ - 1; }
  uint8_t first_char() const { return pattern_[0]; }
  uint8_t last_char() const { return pattern_[pattern_length_ - 1]; }

  // Checks the candidate at |pos|, which must have passed the filter. Returns
  // |pos| on a match, -1 otherwise, or kSimdSearchBailout.
  V8_INLINE int Verify(int pos) {
    if (MiddleMatches(pos)) return pos;
    if (allow_bailout_) {
      badness_ += pattern_length_;
      if (badness_ > pos - start_index_) {
        *resume_index_ = pos + 1;
        return kSimdSearchBailout;
      }
    }
    return -1;
  }

  // Bit k of |mask| stands for the candidate at |base| + k. Returns the match
  // index, -1 if none of the candidates match, or kSimdSearchBailout.
  V8_INLINE int VerifyMask(int base, uint64_t mask) {
    while (mask != 0) {
      int result = Verify(base + base::bits::CountTrailingZeros64(mask));
      if (result != -1) return result;
      mask &= mask - 1;
    }
    return -1;
  }

 private:
  V8_INLINE bool MiddleMatches(int pos) const {
    if (pattern_length_ == 2) return true;
    // Most false positives differ in the second character already; avoid the
    // memcmp call for those.
    const uint8_t* s = subject_ + pos;
    if (s[1] != pattern_[1]) return false;
    return pattern_length_ <= 3 ||
           memcmp(s + 2, pattern_ + 2, pattern_length_ - 3) == 0;
  }

  const uint8_t* subject_;
  const uint8_t* pattern_;
  int pattern_length_;
  int start_index_;
  bool allow_bailout_;
  int badness_;
  int* resume_index_;
};

// The kernel filters a block of up to 32 candidates at a time: 32 with AVX2
// and up, 16 with SSE and NEON.
using SimdSearchTag = hw::CappedTag<uint8_t, 32>;

// Lane k is set if candidate |p| + k matches the first and last pattern
// character, which are held in all lanes of |first| and |last|.
V8_INLINE hw::MFromD<SimdSearchTag> SimdSearchCandidates(
    const uint8_t* p, int last_offset, hw::VFromD<SimdSearchTag> first,
    hw::VFromD<SimdSearchTag> last) {
  const SimdSearchTag tag;
  return hw::And(hw::Eq(hw::LoadU(tag, p), first),
                 hw::Eq(hw::LoadU(tag, p + last_offset), last));
}

// Returns a mask with bit k set if lane k of |mask| is set.
V8_INLINE uint64_t SimdSearchMaskBits(hw::MFromD<SimdSearchTag> mask) {
  return hw::BitsFromMask(SimdSearchTag(), mask);
}

// Checks the candidates in [start_index, end), all of which must be valid
// match positions in the subject. |state| carries the work budget from one
// call to the next.
//
// The kernel ends with a block that overlaps the previous one and ends at
// |end|, so it requires at least one block's worth of candidates.
V8_NOINLINE int SimdSearchOneByteKernel(int start_index, int end,
                                        OneByteCandidateVerifier* state) {
  const SimdSearchTag tag;
  const int block = static_cast<int>(hw::Lanes(tag));
  // Work on a copy, so that the verifier's fields can live in registers.
  OneByteCandidateVerifier verifier = *state;
  DCHECK_GE(end - start_index, block);
  const uint8_t* s = verifier.subject();
  const int last_offset = verifier.last_offset();
  const auto first = hw::Set(tag, verifier.first_char());
  const auto last = hw::Set(tag, verifier.last_char());
  auto verify_block = [&](int pos, uint64_t keep_mask = ~uint64_t{0}) HWY_ATTR {
    const auto eq = SimdSearchCandidates(s + pos, last_offset, first, last);
    if (V8_UNLIKELY(!hw::AllFalse(tag, eq))) {
      return verifier.VerifyMask(pos, SimdSearchMaskBits(eq) & keep_mask);
    }
    return -1;
  };

  int i = start_index;
  for (; i <= end - 2 * block; i += 2 * block) {
    const auto eq0 = SimdSearchCandidates(s + i, last_offset, first, last);
    const auto eq1 =
        SimdSearchCandidates(s + i + block, last_offset, first, last);
    if (V8_UNLIKELY(!hw::AllFalse(tag, hw::Or(eq0, eq1)))) {
      if (int r = verifier.VerifyMask(i, SimdSearchMaskBits(eq0)); r != -1) {
        return r;
      }
      if (int r = verifier.VerifyMask(i + block, SimdSearchMaskBits(eq1));
          r != -1) {
        return r;
      }
    }
  }
  if (i <= end - block) {
    if (int r = verify_block(i); r != -1) {
      return r;
    }
    i += block;
  }
  if (i < end) {
    // The final block ends at |end| and overlaps candidates before |i|,
    // which have already been checked.
    const int pos = end - block;
    if (int r = verify_block(pos, ~uint64_t{0} << (i - pos)); r != -1) {
      return r;
    }
  }
  *state = verifier;
  return -1;
}

// SimdSearchOneByte looks for the first pattern character with memchr while
// its occurrences are sparse, and runs the kernel while they are dense. The
// kernel scans more slowly than memchr, but handles an occurrence faster than
// a memchr call does.
//
// An occurrence at most this many characters after the previous one counts as
// dense.
constexpr int kSimdSearchDenseDistance = 256;
// A kernel run covers at least this many candidates. For fewer, switching to
// the kernel costs more than it saves.
constexpr int kSimdSearchMinCandidates = 64;
// A kernel run covers at most this many candidates. After it, memchr checks
// whether occurrences are still dense. The limit starts at the minimum and
// quadruples each time they are, so the kernel scans at most a small multiple
// of the dense text seen so far.
constexpr int kSimdSearchMinWindow = 1024;
constexpr int kSimdSearchMaxWindow = 1 << 20;
static_assert(kSimdSearchMinCandidates >= hw::MaxLanes(SimdSearchTag()));

}  // namespace

int SimdSearchOneByteImpl(base::Vector<const uint8_t> subject,
                          base::Vector<const uint8_t> pattern, int start_index,
                          bool allow_bailout, int* resume_index) {
  CHECK_GE(start_index, 0);
  CHECK_GE(pattern.length(), 2);
  const uint8_t* s = subject.data();
  const int end = subject.length() - pattern.length() + 1;
  const int last_offset = pattern.length() - 1;
  const uint8_t first = pattern[0];
  const uint8_t last = pattern[last_offset];
  OneByteCandidateVerifier verifier(subject, pattern, start_index,
                                    allow_bailout, resume_index);
  int window = kSimdSearchMinWindow;
  int i = start_index;
  while (i < end) {
    const void* hit = memchr(s + i, first, end - i);
    if (hit == nullptr) return -1;
    const int pos = static_cast<int>(static_cast<const uint8_t*>(hit) - s);
    if (s[pos + last_offset] == last) {
      int result = verifier.Verify(pos);
      if (result != -1) return result;
    }
    const bool dense = pos - i < kSimdSearchDenseDistance;
    i = pos + 1;
    if (!dense) {
      window = kSimdSearchMinWindow;
      continue;
    }
    const int candidates = std::min(window, end - i);
    if (candidates < kSimdSearchMinCandidates) continue;
    int result = SimdSearchOneByteKernel(i, i + candidates, &verifier);
    if (result != -1) return result;
    i += candidates;
    window = std::min(window * 4, kSimdSearchMaxWindow);
  }
  return -1;
}

}  // namespace v8::internal::HWY_NAMESPACE
HWY_AFTER_NAMESPACE();

#if HWY_ONCE
namespace v8::internal {

HWY_EXPORT(SimdSearchOneByteImpl);

int SimdSearchOneByte(base::Vector<const uint8_t> subject,
                      base::Vector<const uint8_t> pattern, int start_index,
                      bool allow_bailout, int* resume_index) {
  return HWY_DYNAMIC_DISPATCH(SimdSearchOneByteImpl)(
      subject, pattern, start_index, allow_bailout, resume_index);
}

}  // namespace v8::internal
#endif  // HWY_ONCE

#endif  // V8_SIMD_ONE_BYTE_SEARCH
