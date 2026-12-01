// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_HELPERS_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_HELPERS_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace redline {

class Program;

namespace fast {
struct Node;
class Tree;
struct WasmBytesLiteral;
}  // namespace fast

// Restores tunable values saved via `Set` when the scope ends.
class ScopedTunableRestore {
 public:
  ScopedTunableRestore() = default;
  ~ScopedTunableRestore();

  bool Set(std::string_view name, double value, std::string* error = nullptr);

 private:
  std::vector<std::pair<std::string, double>> saved_;
};

std::vector<uint8_t> BuildWasmModuleHeader();
std::vector<uint8_t> BuildDamagedWasmModule();

void AppendCommaSeparatedBytes(std::span<const uint8_t> bytes,
                               std::string_view separator, std::string* out);
std::string FormatWasmBytesProgram(std::span<const uint8_t> bytes,
                                   std::string_view var_name = "bytes",
                                   std::string_view separator = ", ");

std::shared_ptr<Program> ParseSelftestProgram(std::string_view source,
                                              std::string* err = nullptr);
std::shared_ptr<Program> WrapWasmBytesProgram(std::span<const uint8_t> bytes);

const fast::WasmBytesLiteral* FindFirstWasmLiteral(fast::Tree* tree);
size_t CountWasmLiterals(fast::Tree* tree);
std::vector<std::vector<uint8_t>> ExtractWasmModules(fast::Node* root);
std::vector<std::vector<uint8_t>> ExtractWasmModules(const std::string& source);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_HELPERS_H_
