// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/parse_sinks.h"

#include <utility>

#include "experimental/redline/core/ast_builder.h"

namespace redline {

using fast::Expression;
using fast::Tree;

namespace {

Expression* MakeFunctionCtor(Tree* t, bool is_async, bool is_generator) {
  return mk::Member(t, mk::Function(t, "", {}, {}, is_async, is_generator),
                    "constructor");
}

}  // namespace

ParseSink PickParseSink(Random& r, double module_weight) {
  const std::vector<double> weights = {1.0, 1.0, 1.0,          1.0,
                                       1.0, 1.0, module_weight};
  return static_cast<ParseSink>(r.Weighted(weights));
}

bool IsAsyncSink(ParseSink sink) {
  return sink == ParseSink::kAsyncFunction ||
         sink == ParseSink::kAsyncGeneratorFunction;
}

bool IsGeneratorSink(ParseSink sink) {
  return sink == ParseSink::kGeneratorFunction ||
         sink == ParseSink::kAsyncGeneratorFunction;
}

bool IsFunctionSink(ParseSink sink) {
  return sink == ParseSink::kFunction || IsAsyncSink(sink) ||
         IsGeneratorSink(sink);
}

Expression* MakeParseCall(Tree* t, ParseSink sink, std::string_view source,
                          const std::vector<std::string>& params) {
  std::vector<Expression*> args;
  if (IsFunctionSink(sink)) {
    for (const std::string& param : params) {
      args.push_back(mk::Str(t, param));
    }
  }
  if (sink == ParseSink::kModuleImport) {
    std::string url(kDataUrlPrefix);
    url.append(source);
    Expression* imp = mk::DynImport(t, mk::Str(t, url));
    return mk::CallMethod(t, imp, "catch", {mk::Arrow(t, {}, {})});
  }
  args.push_back(mk::Str(t, source));
  switch (sink) {
    case ParseSink::kDirectEval:
      return mk::Call(t, mk::Id(t, "eval"), std::move(args));
    case ParseSink::kIndirectEval:
      return mk::Call(t, mk::Seq(t, {mk::Num(t, 0), mk::Id(t, "eval")}),
                      std::move(args));
    case ParseSink::kFunction:
      return mk::New(t, mk::Id(t, "Function"), std::move(args));
    default:
      return mk::Call(
          t, MakeFunctionCtor(t, IsAsyncSink(sink), IsGeneratorSink(sink)),
          std::move(args));
  }
}

}  // namespace redline
