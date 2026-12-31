// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_NUMBER_GENERATORS_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_NUMBER_GENERATORS_H_

#include <vector>

#include "experimental/redline/generators/shapes_generators.h"

namespace redline {

// Generators for numbers that change their value and their form:
// - NumberFlow writes such numbers into the state of builtin objects, for
//   example `lastIndex` of a regexp. Builtins then read this state in the same
//   optimized function.
std::vector<ShapesGenerator> NumberGenerators();

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_NUMBER_GENERATORS_H_
