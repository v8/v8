// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_SHAPES_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_SHAPES_H_

#include "experimental/redline/commands/selftest_checker.h"

namespace redline {

// Offline checks of general program shapes:
// - the kinds of callables in protocol hooks
// - calls with the wrong internal method
// - copies of super()
// - callees that are the result of a call
// - one value that a function writes to several variables
// - numbers that change, in the state of builtin objects
void RunShapeChecks(Checker* checker);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_SHAPES_H_
