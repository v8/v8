// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_CALL_GENERATORS_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_CALL_GENERATORS_H_

#include <functional>
#include <string_view>
#include <vector>

#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/shapes_generators.h"

namespace redline {

class CodeGen;

// The ways to call a function. The first group uses the internal method
// [[Call]], the second group [[Construct]].
enum class CallForm {
  kDirect,        // f(x)
  kOptional,      // f?.(x)
  kCall,          // f.call(o, x)
  kApply,         // f.apply(o, [x])
  kReflectApply,  // Reflect.apply(f, o, [x])

  kNew,               // new f(x)
  kReflectConstruct,  // Reflect.construct(f, [x])
  kReflectNewTarget,  // Reflect.construct(C, [x], f)
};

// A random form that uses [[Construct]] or [[Call]].
CallForm RandomCallForm(Random& r, bool construct);
// The call of `callee` in this form. The forms without a receiver drop
// `receiver`.
fast::Expression* CallInForm(CodeGen& cg, CallForm form,
                             fast::Expression* callee,
                             fast::Expression* receiver,
                             std::vector<fast::Expression*> args);

// The optimization of a function between rounds of calls.
struct RoundSettings {
  double optimize_chance = 0;
  double turbofan_chance = 0;
  int max_rounds = 1;
};

// Appends 1 to `max_rounds` rounds of calls of `function` to `out`.
// `emit_calls` appends the calls of one round. The first round gives feedback
// to the functions `prepared`. The optimization request comes before a later
// round, so it needs at least 2 rounds.
void EmitRounds(GenContext& ctx, CodeGen& cg, const RoundSettings& settings,
                std::string_view function,
                const std::vector<std::string_view>& prepared,
                const std::function<void()>& emit_calls,
                std::vector<fast::Statement*>* out);

// Generators for calls whose target is not known early:
// - ClosureCalls calls several closures of one function at one call site, with
//   the internal method that they have and with the one that they lack.
// - ResultCallee calls the function that another call returns.
std::vector<ShapesGenerator> CallGenerators();

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_CALL_GENERATORS_H_
