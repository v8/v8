// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_EXEC_TARGET_OPTIONS_H_
#define V8_EXPERIMENTAL_REDLINE_EXEC_TARGET_OPTIONS_H_

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "experimental/redline/exec/coverage.h"
#include "experimental/redline/exec/reprl.h"

namespace redline {

class Flags;

// Everything needed to start and talk to the target: the d8 binary, its
// flags and environment, and the execution timeout. All commands that run
// scripts share these flags:
//
//   --d8=PATH                 the instrumented d8 (or $REDLINE_D8)
//   --target-kind=KIND        auto (default), redline or fuzzilli
//   --d8-args="--a --b"       replaces the default d8 flags
//   --d8-extra-args="--c"     appended to the (default or given) d8 flags
//   --d8-env=K=V,K2=V2        extra environment variables for d8
//   --timeout-ms=N            per-execution timeout (default 1000)
//   --max-execs-before-respawn=N  respawn d8 after N executions (1000)
//   --capture-output          capture d8 stdout/stderr (default true)
struct TargetOptions {
  std::string executable;
  TargetKind kind = TargetKind::kAuto;
  std::vector<std::string> args;
  std::vector<std::pair<std::string, std::string>> extra_env;
  uint64_t timeout_us = static_cast<uint64_t>(1000) * 1000;
  int max_execs_before_respawn = 1000;
  bool capture_output = true;
  // Edges to watch with hit count buckets, and whether to watch the
  // optimized code region (coverage counters only, see exec/coverage.h).
  std::vector<uint32_t> watch_edges;
  bool watch_optimized = true;
  // If set, each new target process gets these flags before `args`
  // (ReprlChild::Options::random_args). A fuzzing session sets it when the
  // configuration has randomize_d8_flags.
  std::function<std::vector<std::string>()> random_args;
  // Gets the result of each start of a target process with random flags
  // (ReprlChild::Options::spawn_result).
  std::function<void(const std::vector<std::string>&, bool)> spawn_result;

  // The flags Fuzzilli's V8 profile passes to d8 (without the randomized
  // part), so that coverage numbers are comparable.
  static std::vector<std::string> DefaultArgs();

  // Parses the shared target flags. Returns false with a message if the
  // target is not usable.
  static bool FromFlags(const Flags& flags, TargetOptions* out,
                        std::string* error);

  // Builds `REPRL` options for a child whose coverage bitmap is `shm_name`.
  // Uses `PlainEnvironment()` and sets `SHM_ID` to `shm_name`.
  ReprlChild::Options ToReprlOptions(const std::string& shm_name) const;

  // Returns the environment for a plain `d8` run without `SHM_ID`. Starts
  // from `InheritedEnvironment()` and applies `extra_env` overrides. For
  // targets that link `UBSan`, prepends `UBSan`-local defaults to
  // `UBSAN_OPTIONS`, and adds `abort_on_error=1` only when no other sanitizer
  // runtime exists and no sibling `*_OPTIONS` sets `abort_on_error`.
  std::vector<std::pair<std::string, std::string>> PlainEnvironment() const;

  // Merges `extra` into `base` without duplicate keys. Sanitizer `*_OPTIONS`
  // entries concatenate with `:` so later options override earlier ones while
  // keeping inherited settings. Other keys replace the earlier value.
  static std::vector<std::pair<std::string, std::string>> MergeEnvironment(
      std::vector<std::pair<std::string, std::string>> base,
      const std::vector<std::pair<std::string, std::string>>& extra);

  // The variables a target inherits from this process (allowlist).
  static std::vector<std::pair<std::string, std::string>>
  InheritedEnvironment();

  std::string CommandLine() const;
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_EXEC_TARGET_OPTIONS_H_
