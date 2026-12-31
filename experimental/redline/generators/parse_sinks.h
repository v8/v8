// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_PARSE_SINKS_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_PARSE_SINKS_H_

#include <string>
#include <string_view>
#include <vector>

#include "experimental/redline/core/random.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/tree.h"

namespace redline {

// d8 reads the text after this prefix as the source of a module.
inline constexpr std::string_view kDataUrlPrefix = "data:text/javascript,";

// The entry points of the V8 parser that take a source string.
enum class ParseSink {
  kDirectEval,
  kIndirectEval,
  kFunction,
  kAsyncFunction,
  kGeneratorFunction,
  kAsyncGeneratorFunction,
  kModuleImport,
};

// A random sink. All sinks except `kModuleImport` have weight 1.
ParseSink PickParseSink(Random& r, double module_weight);
// True for the constructors that take parameter strings and a body.
bool IsFunctionSink(ParseSink sink);
bool IsAsyncSink(ParseSink sink);
bool IsGeneratorSink(ParseSink sink);

// The expression that parses `source`. `params` are the parameter strings of
// a function sink. The import handles its rejection. The caller must catch
// the exceptions of the other sinks.
fast::Expression* MakeParseCall(fast::Tree* t, ParseSink sink,
                                std::string_view source,
                                const std::vector<std::string>& params);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_PARSE_SINKS_H_
