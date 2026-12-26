// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/base/subprocess.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <limits>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/time_util.h"

extern "C" char** environ;

namespace redline {

namespace {

// Reads from `fd` into `out` until EOF, keeping at most `limit` bytes.
// Returns false on EOF or error (i.e. when the fd should be closed).
bool DrainFd(int fd, std::string* out, size_t limit) {
  char buffer[65536];
  while (true) {
    ssize_t n = read(fd, buffer, sizeof(buffer));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return errno == EAGAIN;  // keep open only if it would block
    }
    if (n == 0) {
      return false;
    }
    if (out->size() < limit) {
      out->append(buffer, static_cast<size_t>(std::min<size_t>(
                              static_cast<size_t>(n), limit - out->size())));
    }
  }
}

void SetNonBlocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

void WriteErrnoAndExit(int fd, int err) {
  const char* ptr = reinterpret_cast<const char*>(&err);
  size_t left = sizeof(err);
  while (left > 0) {
    ssize_t n = write(fd, ptr, left);
    if (n > 0) {
      ptr += n;
      left -= static_cast<size_t>(n);
    } else if (errno != EINTR) {
      break;
    }
  }
  _exit(127);
}

bool MoveAbove(int* fd, int min_fd) {
  if (*fd >= min_fd) {
    return true;
  }
  int moved = fcntl(*fd, F_DUPFD_CLOEXEC, min_fd);
  if (moved < 0) {
    return false;
  }
  *fd = moved;
  return true;
}

using AddChdirFn = int (*)(posix_spawn_file_actions_t*, const char*);

// Look up `posix_spawn_file_actions_addchdir_np` at runtime so `redline` keeps
// `vfork`-backed `posix_spawn` on glibc 2.29+ without requiring
// `posix_spawn_file_actions_addchdir_np@GLIBC_2.29` from the sysroot.
AddChdirFn LookupSpawnAddChdir() {
  static const AddChdirFn fn = []() {
    void* sym = dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addchdir_np");
    AddChdirFn result = nullptr;
    if (sym != nullptr) {
      memcpy(&result, &sym, sizeof(result));
    }
    return result;
  }();
  return fn;
}

constexpr size_t kMaxSpawnRedirects = 16;

int SpawnWithPosixSpawn(const char* executable, char* const argv[],
                        char* const envp[], const char* working_dir,
                        AddChdirFn add_chdir, const FdRedirect* redirects,
                        size_t num_redirects, int safe_base,
                        SignalReset signal_reset, pid_t* pid_out) {
  int temp_fds[kMaxSpawnRedirects];
  size_t num_temp = 0;
  auto close_temps = [&]() {
    for (size_t i = 0; i < num_temp; i++) {
      close(temp_fds[i]);
    }
  };

  posix_spawn_file_actions_t actions;
  int rc = posix_spawn_file_actions_init(&actions);
  if (rc != 0) {
    return rc;
  }
  if (working_dir != nullptr && working_dir[0] != '\0') {
    rc = add_chdir(&actions, working_dir);
    if (rc != 0) {
      posix_spawn_file_actions_destroy(&actions);
      return rc;
    }
  }
  for (size_t i = 0; i < num_redirects; i++) {
    int src = redirects[i].source_fd;
    const int dst = redirects[i].target_fd;
    if (src < 0) {
      const int mode = (dst == STDIN_FILENO) ? O_RDONLY : O_WRONLY;
      rc =
          posix_spawn_file_actions_addopen(&actions, dst, "/dev/null", mode, 0);
    } else {
      // Duplicate below `safe_base` so `adddup2` neither overwrites another
      // source descriptor nor skips clearing `FD_CLOEXEC` when `src == dst`.
      if (src < safe_base) {
        int moved = fcntl(src, F_DUPFD_CLOEXEC, safe_base);
        if (moved < 0) {
          rc = errno;
          posix_spawn_file_actions_destroy(&actions);
          close_temps();
          return rc;
        }
        temp_fds[num_temp++] = moved;
        src = moved;
      }
      rc = posix_spawn_file_actions_adddup2(&actions, src, dst);
    }
    if (rc != 0) {
      posix_spawn_file_actions_destroy(&actions);
      close_temps();
      return rc;
    }
  }

  posix_spawnattr_t attr;
  rc = posix_spawnattr_init(&attr);
  if (rc != 0) {
    posix_spawn_file_actions_destroy(&actions);
    close_temps();
    return rc;
  }
  sigset_t empty_set;
  sigemptyset(&empty_set);
  posix_spawnattr_setsigmask(&attr, &empty_set);
  sigset_t default_set;
  if (signal_reset == SignalReset::kAll) {
    sigfillset(&default_set);
  } else {
    sigemptyset(&default_set);
    sigaddset(&default_set, SIGPIPE);
  }
  posix_spawnattr_setsigdefault(&attr, &default_set);
  posix_spawnattr_setpgroup(&attr, 0);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                      POSIX_SPAWN_SETSIGDEF |
                                      POSIX_SPAWN_SETPGROUP);

  pid_t pid = 0;
  rc = posix_spawn(&pid, executable, &actions, &attr, argv, envp);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  close_temps();
  if (rc == 0) {
    *pid_out = pid;
  }
  return rc;
}

}  // namespace

namespace {

int SpawnProcessInDirImpl(const char* executable, char* const argv[],
                          char* const envp[], const char* working_dir,
                          const FdRedirect* redirects, size_t num_redirects,
                          SignalReset signal_reset, bool allow_posix_spawn,
                          pid_t* pid_out) {
  if (num_redirects > kMaxSpawnRedirects ||
      (num_redirects > 0 && redirects == nullptr) || pid_out == nullptr) {
    return EINVAL;
  }
  int max_target = 2;
  for (size_t i = 0; i < num_redirects; i++) {
    if (redirects[i].target_fd < 0 ||
        redirects[i].target_fd == std::numeric_limits<int>::max()) {
      return EINVAL;
    }
    if (redirects[i].target_fd > max_target) {
      max_target = redirects[i].target_fd;
    }
  }
  const int safe_base = max_target + 1;

  const bool has_dir = working_dir != nullptr && working_dir[0] != '\0';
  if (allow_posix_spawn) {
    AddChdirFn add_chdir = has_dir ? LookupSpawnAddChdir() : nullptr;
    if (!has_dir || add_chdir != nullptr) {
      return SpawnWithPosixSpawn(executable, argv, envp, working_dir, add_chdir,
                                 redirects, num_redirects, safe_base,
                                 signal_reset, pid_out);
    }
  }

  int err_pipe[2] = {-1, -1};
  if (pipe2(err_pipe, O_CLOEXEC) != 0) {
    return errno;
  }
  if (err_pipe[1] < safe_base) {
    int moved = fcntl(err_pipe[1], F_DUPFD_CLOEXEC, safe_base);
    if (moved < 0) {
      int err = errno;
      close(err_pipe[0]);
      close(err_pipe[1]);
      return err;
    }
    close(err_pipe[1]);
    err_pipe[1] = moved;
  }

  int sources[kMaxSpawnRedirects];
  bool need_devnull_ro = false;
  bool need_devnull_wo = false;
  for (size_t i = 0; i < num_redirects; i++) {
    sources[i] = redirects[i].source_fd;
    if (sources[i] < 0) {
      if (redirects[i].target_fd == STDIN_FILENO) {
        need_devnull_ro = true;
      } else {
        need_devnull_wo = true;
      }
    }
  }

  sigset_t empty_set;
  sigemptyset(&empty_set);
  sigset_t all_set;
  sigfillset(&all_set);
  struct sigaction dfl = {};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);

  // Block signals across `fork` so no parent handler runs in the child before
  // `sigaction` resets dispositions.
  sigset_t saved_mask;
  const bool masked = pthread_sigmask(SIG_SETMASK, &all_set, &saved_mask) == 0;
  const pid_t pid = fork();
  if (pid != 0 && masked) {
    pthread_sigmask(SIG_SETMASK, &saved_mask, nullptr);
  }
  if (pid < 0) {
    int err = errno;
    close(err_pipe[0]);
    close(err_pipe[1]);
    return err;
  }
  if (pid == 0) {
    close(err_pipe[0]);
    if (setpgid(0, 0) != 0) {
      WriteErrnoAndExit(err_pipe[1], errno);
    }
    if (signal_reset == SignalReset::kAll) {
      for (int sig = 1; sig < NSIG; sig++) {
        sigaction(sig, &dfl, nullptr);
      }
    } else {
      for (int sig = 1; sig < NSIG; sig++) {
        if (sig == SIGPIPE) {
          sigaction(sig, &dfl, nullptr);
          continue;
        }
        struct sigaction cur = {};
        if (sigaction(sig, nullptr, &cur) == 0 &&
            ((cur.sa_flags & SA_SIGINFO) != 0 ||
             (cur.sa_handler != SIG_IGN && cur.sa_handler != SIG_DFL))) {
          sigaction(sig, &dfl, nullptr);
        }
      }
    }
    if (has_dir && chdir(working_dir) != 0) {
      WriteErrnoAndExit(err_pipe[1], errno);
    }
    int devnull_ro = -1;
    if (need_devnull_ro) {
      devnull_ro = open("/dev/null", O_RDONLY | O_CLOEXEC);
      if (devnull_ro < 0 || !MoveAbove(&devnull_ro, safe_base)) {
        WriteErrnoAndExit(err_pipe[1], errno);
      }
    }
    int devnull_wo = -1;
    if (need_devnull_wo) {
      devnull_wo = open("/dev/null", O_WRONLY | O_CLOEXEC);
      if (devnull_wo < 0 || !MoveAbove(&devnull_wo, safe_base)) {
        WriteErrnoAndExit(err_pipe[1], errno);
      }
    }
    for (size_t i = 0; i < num_redirects; i++) {
      if (sources[i] >= 0 && !MoveAbove(&sources[i], safe_base)) {
        WriteErrnoAndExit(err_pipe[1], errno);
      }
    }
    for (size_t i = 0; i < num_redirects; i++) {
      const int dst = redirects[i].target_fd;
      const int src = sources[i] >= 0
                          ? sources[i]
                          : (dst == STDIN_FILENO ? devnull_ro : devnull_wo);
      // `src >= safe_base > dst`, so `dup2` always clears `FD_CLOEXEC`.
      if (dup2(src, dst) < 0) {
        WriteErrnoAndExit(err_pipe[1], errno);
      }
    }
    sigprocmask(SIG_SETMASK, &empty_set, nullptr);
    execve(executable, argv, envp);
    WriteErrnoAndExit(err_pipe[1], errno);
  }

  close(err_pipe[1]);
  int child_err = 0;
  bool read_failed = false;
  char* ptr = reinterpret_cast<char*>(&child_err);
  size_t got = 0;
  while (got < sizeof(child_err)) {
    ssize_t n = read(err_pipe[0], ptr + got, sizeof(child_err) - got);
    if (n > 0) {
      got += static_cast<size_t>(n);
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      child_err = errno;
      read_failed = true;
      break;
    }
  }
  close(err_pipe[0]);
  if (read_failed) {
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
  }
  if (read_failed || got > 0) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    const bool have_err = read_failed || got == sizeof(child_err);
    return (have_err && child_err != 0) ? child_err : EIO;
  }
  *pid_out = pid;
  return 0;
}

}  // namespace

int SpawnProcessInDir(const char* executable, char* const argv[],
                      char* const envp[], const char* working_dir,
                      const FdRedirect* redirects, size_t num_redirects,
                      SignalReset signal_reset, pid_t* pid_out) {
  return SpawnProcessInDirImpl(executable, argv, envp, working_dir, redirects,
                               num_redirects, signal_reset,
                               /*allow_posix_spawn=*/true, pid_out);
}

int SpawnProcessInDirForkForTest(const char* executable, char* const argv[],
                                 char* const envp[], const char* working_dir,
                                 const FdRedirect* redirects,
                                 size_t num_redirects, SignalReset signal_reset,
                                 pid_t* pid_out) {
  return SpawnProcessInDirImpl(executable, argv, envp, working_dir, redirects,
                               num_redirects, signal_reset,
                               /*allow_posix_spawn=*/false, pid_out);
}

void DisableCoreDumps(pid_t pid) {
  struct rlimit limit = {0, 0};
  std::string reason;
  if (prlimit(pid, RLIMIT_CORE, nullptr, &limit) != 0) {
    reason = strerror(errno);
  } else if (limit.rlim_max < kNoCoreDumpLimit) {
    reason = "the hard limit is 0";
  } else {
    // Only the soft limit changes (see the header).
    limit.rlim_cur = kNoCoreDumpLimit;
    if (prlimit(pid, RLIMIT_CORE, &limit, nullptr) == 0) {
      return;
    }
    reason = strerror(errno);
  }
  // One warning for each Redline process, not one for each child.
  static std::atomic<bool> warned{false};
  if (!warned.exchange(true)) {
    REDLINE_WARN("subprocess",
                 "cannot set RLIMIT_CORE of a child process to 1 (%s). If "
                 "/proc/sys/kernel/core_pattern is a pipe, each crash of d8 "
                 "waits for the core dump handler, and a crash can count as a "
                 "timeout. Start Redline with a hard core limit of 1 or more, "
                 "not with `ulimit -c 0`",
                 reason.c_str());
  }
}

SubprocessResult RunSubprocess(const std::vector<std::string>& argv,
                               int64_t timeout_ms,
                               const std::vector<std::string>& extra_env,
                               size_t max_output_bytes) {
  SubprocessResult result;
  if (argv.empty()) {
    result.error = "empty argv";
    return result;
  }

  int out_pipe[2], err_pipe[2];
  if (pipe2(out_pipe, O_CLOEXEC) != 0) {
    result.error = StringPrintf("pipe failed: %s", strerror(errno));
    return result;
  }
  if (pipe2(err_pipe, O_CLOEXEC) != 0) {
    int saved_errno = errno;
    close(out_pipe[0]);
    close(out_pipe[1]);
    result.error = StringPrintf("pipe failed: %s", strerror(saved_errno));
    return result;
  }

  std::vector<char*> c_argv;
  c_argv.reserve(argv.size() + 1);
  for (const std::string& arg : argv) {
    c_argv.push_back(const_cast<char*>(arg.c_str()));
  }
  c_argv.push_back(nullptr);

  std::vector<char*> c_env;
  for (char** e = environ; e != nullptr && *e != nullptr; e++) {
    c_env.push_back(*e);
  }
  for (const std::string& kv : extra_env) {
    c_env.push_back(const_cast<char*>(kv.c_str()));
  }
  c_env.push_back(nullptr);

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                   O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);

  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  sigset_t empty_set;
  sigemptyset(&empty_set);
  posix_spawnattr_setsigmask(&attr, &empty_set);
  sigset_t default_set;
  sigfillset(&default_set);
  posix_spawnattr_setsigdefault(&attr, &default_set);
  // A new process group so that a timeout kill takes helper processes too.
  posix_spawnattr_setpgroup(&attr, 0);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                      POSIX_SPAWN_SETSIGDEF |
                                      POSIX_SPAWN_SETPGROUP);

  pid_t pid = -1;
  Stopwatch stopwatch;
  int rc = posix_spawn(&pid, c_argv[0], &actions, &attr, c_argv.data(),
                       c_env.data());
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  close(out_pipe[1]);
  close(err_pipe[1]);

  if (rc != 0) {
    close(out_pipe[0]);
    close(err_pipe[0]);
    result.error = StringPrintf("posix_spawn(%s) failed: %s", argv[0].c_str(),
                                strerror(rc));
    return result;
  }
  // No core dumps from children (they may crash on purpose). Setting this on
  // the child pid avoids racing with other threads or suppressing core dumps
  // for redline itself.
  DisableCoreDumps(pid);
  result.started = true;
  SetNonBlocking(out_pipe[0]);
  SetNonBlocking(err_pipe[0]);

  int fds[2] = {out_pipe[0], err_pipe[0]};
  std::string* sinks[2] = {&result.stdout_data, &result.stderr_data};
  int open_count = 2;
  bool killed = false;
  while (open_count > 0) {
    struct pollfd pfds[2];
    int n = 0;
    for (int i = 0; i < 2; i++) {
      if (fds[i] >= 0) {
        pfds[n++] = {fds[i], POLLIN, 0};
      }
    }
    int64_t elapsed_ms = static_cast<int64_t>(stopwatch.ElapsedUs() / 1000);
    int wait_ms =
        killed
            ? 1000
            : static_cast<int>(std::max<int64_t>(0, timeout_ms - elapsed_ms));
    int ready = poll(pfds, static_cast<nfds_t>(n), wait_ms);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (ready == 0) {
      if (killed) {
        break;  // give up waiting for output after a kill
      }
      // Timeout: kill the whole process group.
      kill(-pid, SIGKILL);
      kill(pid, SIGKILL);
      result.timed_out = true;
      killed = true;
      continue;
    }
    for (int i = 0, j = 0; i < 2; i++) {
      if (fds[i] < 0) {
        continue;
      }
      const struct pollfd& p = pfds[j++];
      if (p.revents == 0) {
        continue;
      }
      if (!DrainFd(fds[i], sinks[i], max_output_bytes)) {
        close(fds[i]);
        fds[i] = -1;
        open_count--;
      }
    }
  }
  for (int i = 0; i < 2; i++) {
    if (fds[i] >= 0) {
      close(fds[i]);
    }
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      break;
    }
  }
  result.elapsed_us = stopwatch.ElapsedUs();
  if (WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    result.signal = WTERMSIG(status);
  }
  return result;
}

}  // namespace redline
