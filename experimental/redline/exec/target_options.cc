// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/exec/target_options.h"

#include <elf.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string_view>

#include "experimental/redline/base/flags.h"
#include "experimental/redline/base/log.h"

namespace redline {

namespace {

std::vector<std::string> SplitWhitespace(const std::string& text) {
  std::vector<std::string> result;
  std::istringstream stream(text);
  std::string piece;
  while (stream >> piece) {
    result.push_back(piece);
  }
  return result;
}

using EnvList = std::vector<std::pair<std::string, std::string>>;

constexpr std::string_view kAsanOptionsKey = "ASAN_OPTIONS";
constexpr std::string_view kTsanOptionsKey = "TSAN_OPTIONS";
constexpr std::string_view kMsanOptionsKey = "MSAN_OPTIONS";
constexpr std::string_view kUbsanOptionsKey = "UBSAN_OPTIONS";
// Aborts on sanitizer errors so `REPRL` records a crash, not a plain exit.
constexpr std::string_view kAbortOnErrorDefault = "abort_on_error=1";
constexpr std::string_view kTsanDefaults = "halt_on_error=1:abort_on_error=1";
// `UBSan`-local defaults (`ubsan_flags.inc`) so recover builds halt and print
// traces and check kinds without changing shared sanitizer `CommonFlags`.
constexpr std::string_view kUbsanLocalDefaults =
    "halt_on_error=1:print_stacktrace=1:report_error_type=1";
// Shared `CommonFlag` appended only for standalone `UBSan` or diagnostic `CFI`
// targets because `compiler-rt` parses `UBSAN_OPTIONS` after sibling variables.
constexpr std::string_view kUbsanStandaloneDefaults =
    "halt_on_error=1:print_stacktrace=1:report_error_type=1:abort_on_error=1";

struct SanitizerMask {
  bool asan = false;
  bool tsan = false;
  bool msan = false;
  bool ubsan = false;
  bool other = false;

  bool Any() const { return asan || tsan || msan || ubsan || other; }
};

constexpr uint64_t kMaxElfSectionBytes = 128ull * 1024 * 1024;
constexpr size_t kMaxProbeCacheEntries = 64;

bool PreadAll(int fd, void* dst, size_t count, uint64_t offset) {
  auto* out = static_cast<char*>(dst);
  size_t done = 0;
  while (done < count) {
    ssize_t n =
        pread(fd, out + done, count - done, static_cast<off_t>(offset + done));
    if (n == 0) {
      return false;
    }
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    done += static_cast<size_t>(n);
  }
  return true;
}

bool SectionInBounds(uint64_t offset, uint64_t size, uint64_t file_size) {
  return size <= kMaxElfSectionBytes && offset <= file_size &&
         size <= file_size - offset;
}

// Inspects the `ELF64` dynamic symbol table to detect linked sanitizer
// runtimes.
SanitizerMask ProbeElfSanitizers(int fd, uint64_t file_size) {
  SanitizerMask mask;
  Elf64_Ehdr ehdr{};
  if (file_size < sizeof(ehdr) || !PreadAll(fd, &ehdr, sizeof(ehdr), 0)) {
    return mask;
  }
  if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
      ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
      ehdr.e_ident[EI_DATA] != ELFDATA2LSB ||
      ehdr.e_shentsize != sizeof(Elf64_Shdr) || ehdr.e_shoff == 0 ||
      ehdr.e_shnum == 0 || ehdr.e_shnum >= SHN_LORESERVE) {
    return mask;
  }
  const uint64_t sh_bytes =
      static_cast<uint64_t>(ehdr.e_shnum) * sizeof(Elf64_Shdr);
  if (!SectionInBounds(ehdr.e_shoff, sh_bytes, file_size)) {
    return mask;
  }
  std::vector<Elf64_Shdr> shdrs(ehdr.e_shnum);
  if (!PreadAll(fd, shdrs.data(), sh_bytes, ehdr.e_shoff)) {
    return mask;
  }
  for (const Elf64_Shdr& sh : shdrs) {
    if (sh.sh_type != SHT_DYNSYM || sh.sh_entsize != sizeof(Elf64_Sym) ||
        sh.sh_link >= shdrs.size() || sh.sh_size % sizeof(Elf64_Sym) != 0) {
      continue;
    }
    const Elf64_Shdr& str = shdrs[sh.sh_link];
    if (str.sh_type != SHT_STRTAB ||
        !SectionInBounds(sh.sh_offset, sh.sh_size, file_size) ||
        !SectionInBounds(str.sh_offset, str.sh_size, file_size)) {
      return mask;
    }
    std::vector<Elf64_Sym> syms(sh.sh_size / sizeof(Elf64_Sym));
    std::string dynstr(str.sh_size, '\0');
    if ((!syms.empty() &&
         !PreadAll(fd, syms.data(), sh.sh_size, sh.sh_offset)) ||
        (!dynstr.empty() &&
         !PreadAll(fd, dynstr.data(), str.sh_size, str.sh_offset))) {
      return mask;
    }
    for (const Elf64_Sym& sym : syms) {
      if (sym.st_name >= dynstr.size()) {
        continue;
      }
      const size_t len =
          strnlen(dynstr.data() + sym.st_name, dynstr.size() - sym.st_name);
      const std::string_view name(dynstr.data() + sym.st_name, len);
      if (name == "__ubsan_default_options" ||
          name.starts_with("__ubsan_handle_")) {
        mask.ubsan = true;
      } else if (name == "__asan_init") {
        mask.asan = true;
      } else if (name == "__tsan_init") {
        mask.tsan = true;
      } else if (name == "__msan_init") {
        mask.msan = true;
      } else if (name == "__hwasan_init" || name == "__lsan_init") {
        mask.other = true;
      }
    }
    return mask;
  }
  return mask;
}

SanitizerMask DetectSanitizers(const std::string& path) {
  if (path.empty()) {
    return {};
  }
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return {};
  }
  struct stat st{};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
    close(fd);
    return {};
  }
  struct Entry {
    dev_t dev;
    ino_t ino;
    off_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    SanitizerMask mask;
  };
  struct Cache {
    std::mutex mu;
    std::vector<Entry> entries;
  };
  static auto* const cache = new Cache();
  {
    std::lock_guard<std::mutex> lock(cache->mu);
    for (const Entry& e : cache->entries) {
      if (e.dev == st.st_dev && e.ino == st.st_ino && e.size == st.st_size &&
          e.mtime_sec == static_cast<int64_t>(st.st_mtim.tv_sec) &&
          e.mtime_nsec == static_cast<int64_t>(st.st_mtim.tv_nsec)) {
        close(fd);
        return e.mask;
      }
    }
  }
  const SanitizerMask mask =
      ProbeElfSanitizers(fd, static_cast<uint64_t>(st.st_size));
  close(fd);
  std::lock_guard<std::mutex> lock(cache->mu);
  for (const Entry& e : cache->entries) {
    if (e.dev == st.st_dev && e.ino == st.st_ino && e.size == st.st_size &&
        e.mtime_sec == static_cast<int64_t>(st.st_mtim.tv_sec) &&
        e.mtime_nsec == static_cast<int64_t>(st.st_mtim.tv_nsec)) {
      return mask;
    }
  }
  if (cache->entries.size() >= kMaxProbeCacheEntries) {
    cache->entries.clear();
  }
  cache->entries.push_back(Entry{
      st.st_dev, st.st_ino, st.st_size, static_cast<int64_t>(st.st_mtim.tv_sec),
      static_cast<int64_t>(st.st_mtim.tv_nsec), mask});
  return mask;
}

bool IsOptionDelimiter(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ':' ||
         c == ',' || c == ';';
}

// Returns true when `value` contains an unquoted `key=` sanitizer flag.
bool HasOptionKey(std::string_view value, std::string_view key) {
  size_t i = 0;
  while (i < value.size()) {
    while (i < value.size() && IsOptionDelimiter(value[i])) {
      i++;
    }
    const size_t start = i;
    while (i < value.size() && !IsOptionDelimiter(value[i])) {
      if (value[i] == '\'' || value[i] == '"') {
        const char quote = value[i++];
        while (i < value.size() && value[i] != quote) {
          i++;
        }
        if (i < value.size()) {
          i++;
        }
      } else {
        i++;
      }
    }
    const std::string_view token = value.substr(start, i - start);
    if (token.size() > key.size() && token.starts_with(key) &&
        token[key.size()] == '=') {
      return true;
    }
  }
  return false;
}

bool HasSiblingAbortOnError(const EnvList& env) {
  static constexpr std::string_view kSiblings[] = {
      "ASAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS",
      "MSAN_OPTIONS", "CFI_OPTIONS",
  };
  for (const auto& [k, v] : env) {
    for (std::string_view sibling : kSiblings) {
      if (k == sibling && HasOptionKey(v, "abort_on_error")) {
        return true;
      }
    }
  }
  return false;
}

void PrependSanitizerDefaults(EnvList* env, std::string_view key,
                              std::string_view defaults) {
  for (auto& [k, v] : *env) {
    if (k == key) {
      v = v.empty() ? std::string(defaults) : std::string(defaults) + ":" + v;
      return;
    }
  }
  env->emplace_back(std::string(key), std::string(defaults));
}

// Prepends default options for linked sanitizers so caller entries win.
void ApplyDefaultSanitizerOptions(const std::string& executable, EnvList* env) {
  const SanitizerMask mask = DetectSanitizers(executable);
  if (!mask.Any()) {
    return;
  }
  const bool caller_sibling_abort = HasSiblingAbortOnError(*env);
  if (mask.asan) {
    PrependSanitizerDefaults(env, kAsanOptionsKey, kAbortOnErrorDefault);
  }
  if (mask.tsan) {
    PrependSanitizerDefaults(env, kTsanOptionsKey, kTsanDefaults);
  }
  if (mask.msan) {
    PrependSanitizerDefaults(env, kMsanOptionsKey, kAbortOnErrorDefault);
  }
  if (mask.ubsan) {
    const bool standalone_ubsan =
        !mask.asan && !mask.tsan && !mask.msan && !mask.other;
    const std::string_view defaults =
        (standalone_ubsan && !caller_sibling_abort) ? kUbsanStandaloneDefaults
                                                    : kUbsanLocalDefaults;
    PrependSanitizerDefaults(env, kUbsanOptionsKey, defaults);
  }
}

bool IsSanitizerOptionsVar(std::string_view key) {
  return key == "ASAN_OPTIONS" || key == "MSAN_OPTIONS" ||
         key == "UBSAN_OPTIONS" || key == "CFI_OPTIONS" ||
         key == "TSAN_OPTIONS" || key == "LSAN_OPTIONS";
}

}  // namespace

// static
std::vector<std::string> TargetOptions::DefaultArgs() {
  // Keep in sync with v8ProcessArgs() in Fuzzilli's V8CommonProfile.swift.
  return {
      "--expose-gc",
      "--expose-externalize-string",
      "--omit-quit",
      "--allow-natives-syntax",
      "--fuzzing",
      "--harmony",
      "--experimental-fuzzing",
      "--js-staging",
      "--wasm-staging",
      "--wasm-fast-api",
      "--expose-fast-api",
      "--wasm-test-streaming",
  };
}

// static
bool TargetOptions::FromFlags(const Flags& flags, TargetOptions* out,
                              std::string* error) {
  out->executable = flags.GetString("d8");
  if (out->executable.empty()) {
    const char* from_env = getenv("REDLINE_D8");
    if (from_env != nullptr) {
      out->executable = from_env;
    }
  }
  if (out->executable.empty()) {
    *error = "No target given: pass --d8=PATH or set $REDLINE_D8";
    return false;
  }
  if (access(out->executable.c_str(), X_OK) != 0) {
    *error = StringPrintf("--d8=%s is not an executable file: %s",
                          out->executable.c_str(), strerror(errno));
    return false;
  }
  if (flags.Has("target-kind") &&
      !ParseTargetKind(flags.GetString("target-kind"), &out->kind)) {
    *error =
        "--target-kind must be \"auto\", \"redline\" or \"fuzzilli\", "
        "not \"" +
        flags.GetString("target-kind") + "\"";
    return false;
  }

  if (flags.Has("d8-args")) {
    out->args = SplitWhitespace(flags.GetString("d8-args"));
  } else {
    out->args = DefaultArgs();
  }
  for (const std::string& arg :
       SplitWhitespace(flags.GetString("d8-extra-args"))) {
    out->args.push_back(arg);
  }

  for (const std::string& entry : flags.GetList("d8-env")) {
    size_t eq = entry.find('=');
    if (eq == 0 || eq == std::string::npos) {
      *error = StringPrintf("--d8-env entry '%s' is not of the form KEY=VALUE",
                            entry.c_str());
      return false;
    }
    out->extra_env.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
  }

  int64_t timeout_ms = flags.GetInt("timeout-ms", 1000);
  if (timeout_ms <= 0) {
    *error = "--timeout-ms must be positive";
    return false;
  }
  out->timeout_us = static_cast<uint64_t>(timeout_ms) * 1000;
  out->max_execs_before_respawn =
      static_cast<int>(flags.GetInt("max-execs-before-respawn", 1000));
  out->capture_output = flags.GetBool("capture-output", true);
  return true;
}

ReprlChild::Options TargetOptions::ToReprlOptions(
    const std::string& shm_name) const {
  ReprlChild::Options options;
  options.executable = executable;
  options.args = args;
  options.capture_stdout = capture_output;
  options.capture_stderr = capture_output;
  options.max_execs_before_respawn = max_execs_before_respawn;
  options.random_args = random_args;
  options.spawn_result = spawn_result;
  options.env = MergeEnvironment(PlainEnvironment(), {{"SHM_ID", shm_name}});
  return options;
}

// static
std::vector<std::pair<std::string, std::string>>
TargetOptions::InheritedEnvironment() {
  static const char* const kInheritedVariables[] = {
      "PATH",         "HOME",         "TMPDIR",          "LANG",
      "ASAN_OPTIONS", "MSAN_OPTIONS", "UBSAN_OPTIONS",   "CFI_OPTIONS",
      "TSAN_OPTIONS", "LSAN_OPTIONS", "LD_LIBRARY_PATH",
  };
  std::vector<std::pair<std::string, std::string>> env;
  for (const char* name : kInheritedVariables) {
    const char* value = getenv(name);
    if (value != nullptr) {
      env.emplace_back(name, value);
    }
  }
  return env;
}

std::vector<std::pair<std::string, std::string>>
TargetOptions::PlainEnvironment() const {
  EnvList env = MergeEnvironment(InheritedEnvironment(), extra_env);
  ApplyDefaultSanitizerOptions(executable, &env);
  return env;
}

// static
std::vector<std::pair<std::string, std::string>>
TargetOptions::MergeEnvironment(
    std::vector<std::pair<std::string, std::string>> base,
    const std::vector<std::pair<std::string, std::string>>& extra) {
  for (const auto& [key, value] : extra) {
    bool merged = false;
    for (auto& [existing_key, existing_value] : base) {
      if (existing_key != key) {
        continue;
      }
      if (IsSanitizerOptionsVar(key)) {
        if (!existing_value.empty() && !value.empty()) {
          existing_value += ':';
          existing_value += value;
        } else if (!value.empty()) {
          existing_value = value;
        }
      } else {
        existing_value = value;
      }
      merged = true;
      break;
    }
    if (!merged) {
      base.emplace_back(key, value);
    }
  }
  return base;
}

std::string TargetOptions::CommandLine() const {
  std::string result = executable;
  for (const std::string& arg : args) {
    result += ' ';
    result += arg;
  }
  return result;
}

}  // namespace redline
