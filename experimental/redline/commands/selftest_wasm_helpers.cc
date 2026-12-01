// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_helpers.h"

#include "experimental/redline/core/program.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/tree.h"

namespace redline {

ScopedTunableRestore::~ScopedTunableRestore() {
  std::string err;
  TunableRegistry& reg = TunableRegistry::Instance();
  for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
    reg.Set(it->first, it->second, &err);
  }
}

bool ScopedTunableRestore::Set(std::string_view name, double value,
                               std::string* error) {
  TunableRegistry& reg = TunableRegistry::Instance();
  const Tunable* t = reg.Find(name);
  if (t == nullptr) {
    if (error != nullptr) {
      *error = std::string("unknown tunable: ") + std::string(name);
    }
    return false;
  }
  saved_.emplace_back(std::string(name), (*t)());
  return reg.Set(name, value, error);
}

std::vector<uint8_t> BuildWasmModuleHeader() {
  return {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
}

std::vector<uint8_t> BuildDamagedWasmModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  mod.push_back(0xff);
  mod.push_back(0xff);
  return mod;
}

void AppendCommaSeparatedBytes(std::span<const uint8_t> bytes,
                               std::string_view separator, std::string* out) {
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i > 0) {
      out->append(separator);
    }
    *out += std::to_string(bytes[i]);
  }
}

std::string FormatWasmBytesProgram(std::span<const uint8_t> bytes,
                                   std::string_view var_name,
                                   std::string_view separator) {
  std::string source = "const ";
  source.append(var_name);
  source += " = new Uint8Array([";
  AppendCommaSeparatedBytes(bytes, separator, &source);
  source += "]);\n";
  return source;
}

std::shared_ptr<Program> ParseSelftestProgram(std::string_view source,
                                              std::string* err) {
  Lineage lineage;
  lineage.origin = "selftest";
  return Program::Parse(source, lineage, err);
}

std::shared_ptr<Program> WrapWasmBytesProgram(std::span<const uint8_t> bytes) {
  std::string err;
  return ParseSelftestProgram(FormatWasmBytesProgram(bytes), &err);
}

const fast::WasmBytesLiteral* FindFirstWasmLiteral(fast::Tree* tree) {
  if (tree == nullptr) {
    return nullptr;
  }
  const std::vector<fast::WasmBytesLiteral*> lits =
      fast::CollectWasmBytesLiterals(tree->root());
  return lits.empty() ? nullptr : lits[0];
}

size_t CountWasmLiterals(fast::Tree* tree) {
  if (tree == nullptr) {
    return 0;
  }
  return fast::CollectWasmBytesLiterals(tree->root()).size();
}

std::vector<std::vector<uint8_t>> ExtractWasmModules(fast::Node* root) {
  std::vector<std::vector<uint8_t>> out;
  for (const fast::WasmBytesLiteral* lit :
       fast::CollectWasmBytesLiterals(root)) {
    out.push_back(lit->bytes);
  }
  return out;
}

std::vector<std::vector<uint8_t>> ExtractWasmModules(
    const std::string& source) {
  fast::ParseOptions opts;
  opts.allow_natives_syntax = true;
  fast::ParseError err;
  std::unique_ptr<fast::Tree> tree =
      fast::Parser::ParseScript(source, opts, &err);
  if (tree == nullptr) {
    return {};
  }
  return ExtractWasmModules(tree->root());
}

}  // namespace redline
