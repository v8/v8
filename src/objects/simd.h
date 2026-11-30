// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_OBJECTS_SIMD_H_
#define V8_OBJECTS_SIMD_H_

#include <cstdint>

#include "include/v8-internal.h"
#include "src/common/globals.h"
#include "src/objects/string.h"

namespace v8 {
namespace internal {

uintptr_t ArrayIndexOfIncludesSmiOrObject(Address array_start,
                                          uintptr_t array_len,
                                          uintptr_t from_index,
                                          Address search_element);
uintptr_t ArrayIndexOfIncludesDouble(Address array_start, uintptr_t array_len,
                                     uintptr_t from_index,
                                     Address search_element);
Tagged<Object> Uint8ArrayToHex(const char* bytes, size_t length,
                               SharedFlag is_shared,
                               DirectHandle<SeqOneByteString> string_output);
template <typename T>
bool ArrayBufferFromHex(const base::Vector<T>& input_vector,
                        SharedFlag is_shared, uint8_t* buffer,
                        size_t output_length);

#if defined(V8_HOST_ARCH_ARM64) || defined(V8_HOST_ARCH_X64)
#define V8_SIMD_ONE_BYTE_SEARCH 1
#endif

#ifdef V8_SIMD_ONE_BYTE_SEARCH
// Returned by SimdSearchOneByte when too many candidates were false positives.
constexpr int kSimdSearchBailout = -2;

// Returns the index of the first occurrence of |pattern| (length >= 2) in
// |subject| at or after |start_index|, or -1 if there is none. Candidates are
// found with memchr on the first pattern character or, where its occurrences
// are dense, with a SIMD filter on the first and last pattern character; they
// count as false positives if the rest differs. If |allow_bailout| is set,
// it may instead return kSimdSearchBailout once false positives exceed a
// linear work budget; |*resume_index| is then the first candidate not yet
// checked.
V8_EXPORT_PRIVATE int SimdSearchOneByte(base::Vector<const uint8_t> subject,
                                        base::Vector<const uint8_t> pattern,
                                        int start_index, bool allow_bailout,
                                        int* resume_index);
#endif  // V8_SIMD_ONE_BYTE_SEARCH

}  // namespace internal
}  // namespace v8

#endif  // V8_OBJECTS_SIMD_H_
