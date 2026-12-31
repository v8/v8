// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_API_GENERATORS_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_API_GENERATORS_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"

namespace redline {

// Makes the program functions and classes around the insertion point of `code`
// invisible in `code`. The functions and classes that use them become invisible
// too, because they can call them. Use it for a context whose code the program
// runs again: code of a later job, or a function that the generated code calls.
// There, a call of an enclosing function starts the same code again, and the
// program times out.
//
// Known gaps, where such a call is still possible:
// - A method of an object or of an instance, for example `o.run()`. The method
//   can also contain the insertion point.
// - A variable that gets the function as a value and not as a function literal:
//   `let g = f`, `f.bind(o)`, or an array with f.
// - Code that is not in the program tree: a function that another generator
//   made for the same insertion point, or the string of an eval() call.
// - A function in a block of sloppy code with the name of an outer `var`. The
//   uses outside of the block belong to the `var`.
// - An import of the function in another module of a bundle.
void HideEnclosingFunctions(GenContext& code);

// Hides the enclosing functions from all code of a generator, thus also from
// the contexts that it nests in `ctx`. The destructor makes them visible again
// for the next generator. The generator must only add variables to `ctx`.
class HideEnclosingFunctionsScope {
 public:
  explicit HideEnclosingFunctionsScope(GenContext& ctx);
  ~HideEnclosingFunctionsScope();
  HideEnclosingFunctionsScope(const HideEnclosingFunctionsScope&) = delete;
  HideEnclosingFunctionsScope& operator=(const HideEnclosingFunctionsScope&) =
      delete;

 private:
  GenContext& ctx_;
  std::vector<Variable> all_;
  size_t left_;  // the number of variables that are still visible
};

// One generator of api_generators.cc. GeneratorSet::CreateDefault() registers
// these entries after the generators of generators.cc.
struct ApiGenerator {
  const char* name;
  const char* description;
  double weight;
  uint32_t requirements;
  bool (*fn)(GenContext& ctx, CodeGen& cg, std::vector<fast::Statement*>* out);
};

// Generators for builtin APIs that need more than one typed call: promise
// combinators and async iteration, and the host objects of d8.test.
std::vector<ApiGenerator> ApiGenerators();

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_API_GENERATORS_H_
