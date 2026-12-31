// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_SHAPES_GENERATORS_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_SHAPES_GENERATORS_H_

#include <cstdint>
#include <vector>

#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"

namespace redline {

// One generator of shapes_generators.cc or template_generators.cc.
// GeneratorSet::CreateDefault() registers these entries after the generators
// of generators.cc.
struct ShapesGenerator {
  const char* name;
  const char* description;
  double weight;
  uint32_t requirements;
  bool (*fn)(GenContext& ctx, CodeGen& cg, std::vector<fast::Statement*>* out);
};

// Generators for program shapes that the other generators do not make. Most
// of these shapes come from Fuzzilli. They make imitations of values, literal
// factories, number chains, control flow shapes, well-known symbol hooks and
// iterator chains. These generators are not from Fuzzilli:
// - ObjectFlow makes object flows in an optimized function. Some programs
//   also compare the objects and give them more than one name.
// - CalleeInlining calls a callee with captured local variables and little
//   feedback from a function that the program optimizes.
// - SharedCallee makes one callee that several callers share, with values of
//   different kinds.
// - LoopCarriedValues makes values that live across nested loops of an
//   optimized function.
// - KeyedIc runs keyed accesses with mixed receivers, keys, and hooks.
// - `ValuePredicates` applies built-in predicates, conversions, and type
//   guards to varied value families and consumes the results.
// - SharedPropertyFeedback warms a property access on distinct maps with one
//   layout. It pairs it with a contrasting receiver via a helper or
//   reassignment.
// - LoopDeoptValues puts a short counted loop with logical and numeric
//   operations in an optimized function, and sinks results before side effects.
// - IndirectCallDispatch makes reflective calls through `Function.prototype`,
//   with optional own-method shadowing in an optimized wrapper.
// - HigherOrderWrapper calls small producer functions through a wrapper,
//   then sends values of different kinds to one consumer.
// - AsyncControlFlow makes a named `async` function or `async` generator
//   with loops, branches or guarded blocks and suspension points.
std::vector<ShapesGenerator> ShapesGenerators();

// Fuzzilli's program templates (V8CommonProfile.swift, ProgramTemplates.swift)
// as generators with a low weight.
std::vector<ShapesGenerator> TemplateGenerators();

// An expression that evaluates to an iterable of any kind. It can be a
// visible array, string, Map, Set or typed array, or a string literal. It
// can also be a new Map or Set, an iterator of an array, or a generator
// object. Spreads and `yield*` use it.
fast::Expression* AnyIterable(CodeGen& cg);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_SHAPES_GENERATORS_H_
