#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""MCP App server for V8 Garage (stdio JSON-RPC 2.0 + POSIX PTY manager)."""

from __future__ import annotations

import argparse
import atexit
import base64
from concurrent.futures import ThreadPoolExecutor
import errno
import fcntl
import json
import os
from pathlib import Path
import pty
import re
import select
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import termios
import threading
import time
from typing import Any

APP_URI = "ui://garage/app.html"
APP_MIME = "text/html;profile=mcp-app"
ALT_SCREEN_ENTER = b"\x1b[?1049h"
MAX_BUFFER_BYTES = 2 * 1024 * 1024

SERVER_DIR = Path(__file__).resolve().parent
UI_DIR = SERVER_DIR / "ui"

MAGLEV_PRINT_FLAGS = {
    "--print-maglev-graphs",
    "--print-maglev-graph",
    "--print-turbolev-frontend",
}
DISASM_FLAGS = {
    "--print-opt-code",
    "--print-maglev-code",
    "--print-code",
}


def _default_data_dir(raw: str | None) -> Path:
  if raw and not raw.startswith("${"):
    return Path(raw).expanduser().resolve()
  cache_root = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache"))
  return (cache_root / "v8-garage").resolve()


def _parse_gn_bool(args_gn_text: str, key: str) -> bool | None:
  pattern = re.compile(rf"^\s*{re.escape(key)}\s*=\s*(true|false)\b", re.M)
  matches = pattern.findall(args_gn_text)
  if not matches:
    return None
  return matches[-1] == "true"


def _diagnose_empty_trace(d8_path: Path | None, d8_args: list[str]) -> str:
  if not d8_path:
    return ""
  args_gn = d8_path.parent / "args.gn"
  if not args_gn.is_file():
    return ""
  try:
    text = args_gn.read_text(encoding="utf-8", errors="replace")
  except OSError:
    return ""

  is_debug = _parse_gn_bool(text, "is_debug")
  opt_debug = _parse_gn_bool(text, "v8_optimized_debug")
  ml_printer = _parse_gn_bool(text, "v8_enable_maglev_graph_printer")
  disasm = _parse_gn_bool(text, "v8_enable_disassembler")

  notes: list[str] = []
  used_ml = [f for f in d8_args if f.split("=", 1)[0] in MAGLEV_PRINT_FLAGS]
  if used_ml and ml_printer is False:
    notes.append(
        f"{', '.join(used_ml)} requires v8_enable_maglev_graph_printer = true "
        f"(explicitly false in {args_gn}).")
  elif used_ml and not is_debug and ml_printer is not True:
    notes.append(
        f"{', '.join(used_ml)} produced no output; {args_gn} has is_debug="
        f"{is_debug} and does not set v8_enable_maglev_graph_printer = true "
        "(use out/x64.optdebug or out/x64.debug, or enable the GN arg).")

  used_dis = [f for f in d8_args if f.split("=", 1)[0] in DISASM_FLAGS]
  if used_dis and disasm is False:
    notes.append(
        f"{', '.join(used_dis)} requires v8_enable_disassembler = true "
        f"(false in {args_gn}).")
  elif used_dis and not is_debug and not opt_debug and disasm is not True:
    notes.append(
        f"{', '.join(used_dis)} may require v8_enable_disassembler = true in "
        f"{args_gn}.")
  return " ".join(notes)


def _candidate_v8_roots(cwd: Path) -> list[Path]:
  roots = [cwd]
  try:
    res = subprocess.run(
        [
            "git", "-C",
            str(cwd), "rev-parse", "--path-format=absolute", "--git-common-dir"
        ],
        capture_output=True,
        text=True,
        timeout=3,
        check=False,
    )
    common = res.stdout.strip()
    if res.returncode == 0 and common:
      common_path = Path(common)
      if common_path.name == ".git":
        main_root = common_path.parent.resolve()
        if main_root not in roots:
          roots.append(main_root)
  except OSError:
    pass
  return roots


def _resolve_d8_path(d8_path: str | None, cwd: Path) -> Path | None:
  if d8_path:
    p = Path(d8_path).expanduser()
    if not p.is_absolute():
      p = cwd / p
    return p.resolve()
  rel_dirs = (
      "out/x64.optdebug/d8",
      "out/x64.debug/d8",
      "out/arm64.optdebug/d8",
      "out/arm64.debug/d8",
      "out/x64.release/d8",
      "out/arm64.release/d8",
  )
  for root in _candidate_v8_roots(cwd):
    for rel in rel_dirs:
      cand = root / rel
      if cand.is_file() and os.access(cand, os.X_OK):
        return cand.resolve()
  return None


def _resolve_garage_path(garage_path: str | None, d8_path: Path | None,
                         cwd: Path) -> Path | None:
  if garage_path:
    p = Path(garage_path).expanduser()
    if not p.is_absolute():
      p = cwd / p
    if p.is_file() and os.access(p, os.X_OK):
      return p.resolve()

  candidates: list[Path] = []
  roots = _candidate_v8_roots(cwd)
  # Prefer binaries built in the active workspace before falling back to d8's
  # sibling directory (which may be a parent checkout when cwd is a worktree).
  if roots:
    active_root = roots[0]
    candidates.extend([
        active_root / "out/x64.optdebug/garage",
        active_root / "out/x64.debug/garage",
        active_root / "out/x64.release/garage",
        active_root / "out/arm64.optdebug/garage",
        active_root / "out/arm64.debug/garage",
        active_root / "out/arm64.release/garage",
        active_root / "experimental/garage/target/release/garage",
    ])
  if d8_path:
    candidates.append(d8_path.parent / "garage")
  for root in roots[1:]:
    candidates.extend([
        root / "out/x64.optdebug/garage",
        root / "out/x64.debug/garage",
        root / "out/x64.release/garage",
        root / "out/arm64.optdebug/garage",
        root / "out/arm64.debug/garage",
        root / "out/arm64.release/garage",
        root / "experimental/garage/target/release/garage",
    ])
  which_garage = shutil.which("garage")
  if which_garage:
    candidates.append(Path(which_garage))
  candidates.append(Path.home() / ".local/bin/garage")

  for cand in candidates:
    if cand.is_file() and os.access(cand, os.X_OK):
      return cand.resolve()
  return None


def _set_winsize(fd: int, rows: int, cols: int) -> None:
  rows = max(4, min(500, int(rows)))
  cols = max(20, min(1000, int(cols)))
  packed = struct.pack("HHHH", rows, cols, 0, 0)
  fcntl.ioctl(fd, termios.TIOCSWINSZ, packed)


class GarageSession:
  """Owns one Garage PTY instance and its underlying trace file(s)."""

  def __init__(
      self,
      *,
      session_id: str,
      conversation_id: str,
      title: str,
      cwd: Path,
      garage_path: Path,
      d8_path: Path | None,
      d8_args: list[str],
      compare_d8_path: Path | None,
      compare_d8_args: list[str] | None,
      compare_trace_file: Path | None,
      explicit_trace_files: list[Path],
      function_filter: str | None,
      live: bool,
      timeout_sec: float,
      traces_dir: Path,
  ) -> None:
    self.session_id = session_id
    self.conversation_id = conversation_id
    self.title = title
    self.cwd = cwd
    self.garage_path = garage_path
    self.d8_path = d8_path
    self.d8_args = list(d8_args)
    self.compare_d8_path = compare_d8_path
    self.compare_d8_args = (
        list(compare_d8_args) if compare_d8_args is not None else None)
    self.compare_trace_file = compare_trace_file
    self.explicit_trace_files = list(explicit_trace_files)
    self.function_filter = function_filter
    self.live = live
    self.timeout_sec = timeout_sec
    self.traces_dir = traces_dir
    self.created_at = time.time()

    self.primary_trace_path: Path | None = None
    self.active_trace_files: list[Path] = []
    self.d8_exit_code: int | None = None
    self.d8_duration_ms: int = 0
    self.trace_bytes: int = 0
    self.warning: str = ""

    self._cond = threading.Condition()
    self._chunks: list[tuple[int, bytes]] = []
    self._base_seq: int = 0
    self._next_seq: int = 0
    self._buffered_bytes: int = 0

    self._master_fd: int | None = None
    self._proc: subprocess.Popen[bytes] | None = None
    self._cols: int = 120
    self._rows: int = 38
    self._exited: bool = False
    self._dormant: bool = False
    self._exit_code: int | None = None

  def _run_d8_to_file(self, exe: Path, args: list[str],
                      out_path: Path) -> tuple[int, int]:
    t0 = time.monotonic()
    with out_path.open("wb") as out_f:
      try:
        proc = subprocess.run(
            [str(exe), *args],
            cwd=str(self.cwd),
            stdin=subprocess.DEVNULL,
            stdout=out_f,
            stderr=subprocess.STDOUT,
            timeout=self.timeout_sec,
            check=False,
        )
        rc = proc.returncode
      except subprocess.TimeoutExpired:
        out_f.write(
            f"\n[v8-garage: d8 timed out after {self.timeout_sec:.1f}s]\n"
            .encode("utf-8"))
        rc = 124
    elapsed_ms = int((time.monotonic() - t0) * 1000)
    return rc, elapsed_ms

  def prepare_traces(self) -> None:
    if self.live:
      self.active_trace_files = []
      self.trace_bytes = 0
      return

    if self.explicit_trace_files:
      self.active_trace_files = [p.resolve() for p in self.explicit_trace_files]
      self.primary_trace_path = self.active_trace_files[-1]
      self.trace_bytes = sum(
          p.stat().st_size for p in self.active_trace_files if p.is_file())
      return

    if not self.d8_path:
      raise RuntimeError("d8_path is required unless trace_files are provided")

    self.traces_dir.mkdir(parents=True, exist_ok=True)
    primary_log = self.traces_dir / f"{self.session_id}.log"
    rc, elapsed_ms = self._run_d8_to_file(self.d8_path, self.d8_args,
                                          primary_log)
    self.d8_exit_code = rc
    self.d8_duration_ms = elapsed_ms
    self.primary_trace_path = primary_log

    files: list[Path] = []
    if self.compare_trace_file and self.compare_trace_file.is_file():
      # Put earlier/baseline trace first so the active run is on the right pane.
      files.append(self.compare_trace_file.resolve())
    elif self.compare_d8_args is not None:
      cmp_exe = self.compare_d8_path or self.d8_path
      cmp_log = self.traces_dir / f"{self.session_id}-compare.log"
      self._run_d8_to_file(cmp_exe, self.compare_d8_args, cmp_log)
      files.append(cmp_log.resolve())

    files.append(primary_log.resolve())
    self.active_trace_files = files
    self.trace_bytes = sum(p.stat().st_size for p in files if p.is_file())

    if primary_log.stat().st_size == 0:
      diag = _diagnose_empty_trace(self.d8_path, self.d8_args)
      self.warning = (
          diag or
          "d8 produced 0 bytes of output. Check trace flags and GN args.")
      primary_log.write_text(
          f"# v8-garage: d8 exited with code {rc} and produced 0 bytes.\n"
          f"# Command: {self.command_display()}\n" +
          (f"# Note: {diag}\n" if diag else ""),
          encoding="utf-8",
      )
      self.trace_bytes = primary_log.stat().st_size

  def start_pty(self, cols: int | None = None, rows: int | None = None) -> None:
    self.stop_pty()
    if cols:
      self._cols = max(20, min(1000, int(cols)))
    if rows:
      self._rows = max(4, min(500, int(rows)))

    cmd = [str(self.garage_path)]
    if self.function_filter:
      cmd.extend(["--function", self.function_filter])
    if self.live:
      if not self.d8_path:
        raise RuntimeError("d8_path is required in live wrapper mode")
      cmd.extend(["--", str(self.d8_path), *self.d8_args])
    else:
      cmd.extend(str(p) for p in self.active_trace_files)

    master_fd, slave_fd = pty.openpty()
    _set_winsize(master_fd, self._rows, self._cols)

    env = os.environ.copy()
    env["TERM"] = "xterm-256color"
    env["COLORTERM"] = "truecolor"
    # The embedded browser terminal is a remote terminal emulator: force OSC 52
    # clipboard output (rather than xclip/pbcopy or tmux DCS passthrough) so
    # `y` / `Y` reaches both the browser clipboard and "Attach Copied".
    env["SSH_TTY"] = "/dev/tty"
    env.pop("TMUX", None)

    def _child_setup() -> None:
      os.setsid()
      try:
        fcntl.ioctl(0, termios.TIOCSCTTY, 0)
      except OSError:
        pass

    try:
      proc = subprocess.Popen(
          cmd,
          cwd=str(self.cwd),
          stdin=slave_fd,
          stdout=slave_fd,
          stderr=slave_fd,
          env=env,
          preexec_fn=_child_setup,
          close_fds=True,
      )
    except Exception:
      os.close(master_fd)
      os.close(slave_fd)
      raise

    os.close(slave_fd)
    os.set_blocking(master_fd, False)

    with self._cond:
      self._master_fd = master_fd
      self._proc = proc
      self._exited = False
      self._dormant = False
      self._exit_code = None
      self._chunks.clear()
      self._base_seq = self._next_seq
      self._buffered_bytes = 0
      self._cond.notify_all()

    reader = threading.Thread(
        target=self._reader_loop,
        args=(master_fd, proc),
        name=f"garage-pty-{self.session_id}",
        daemon=True,
    )
    reader.start()

  def _reader_loop(self, master_fd: int, proc: subprocess.Popen[bytes]) -> None:
    poller = select.poll()
    poller.register(master_fd, select.POLLIN | select.POLLHUP | select.POLLERR)
    try:
      while True:
        events = poller.poll(250)
        if not events:
          if proc.poll() is not None:
            break
          continue
        try:
          data = os.read(master_fd, 65536)
        except BlockingIOError:
          continue
        except OSError as exc:
          if exc.errno in (errno.EIO, errno.EBADF):
            break
          raise
        if not data:
          break
        self._append_output(data)
    finally:
      rc = proc.wait()
      with self._cond:
        if self._master_fd == master_fd:
          try:
            os.close(master_fd)
          except OSError:
            pass
          self._master_fd = None
          self._exited = True
          self._exit_code = rc
          self._cond.notify_all()

  def _append_output(self, data: bytes) -> None:
    with self._cond:
      # Whenever garage enters the alternate screen, previous frames are obsolete
      # for fresh attachments; keep from this boundary forward.
      alt_idx = data.rfind(ALT_SCREEN_ENTER)
      if alt_idx >= 0:
        self._chunks.clear()
        self._buffered_bytes = 0
        self._base_seq = self._next_seq
        if alt_idx > 0:
          data = data[alt_idx:]

      seq_end = self._next_seq + len(data)
      self._chunks.append((seq_end, data))
      self._next_seq = seq_end
      self._buffered_bytes += len(data)

      while self._buffered_bytes > MAX_BUFFER_BYTES and len(self._chunks) > 1:
        _, dropped = self._chunks.pop(0)
        self._buffered_bytes -= len(dropped)
        self._base_seq += len(dropped)

      self._cond.notify_all()

  def read_since(
      self,
      since_seq: int,
      timeout_sec: float = 12.0,
      cancel_event: threading.Event | None = None,
  ) -> dict[str, Any]:
    deadline = time.monotonic() + max(0.0, min(25.0, timeout_sec))
    with self._cond:
      while True:
        # If the client's sequence cursor is behind our retained window OR
        # ahead of our current stream (e.g. after an MCP server restart or
        # PTY respawn), reset the client terminal and replay from `_base_seq`.
        reset = since_seq < self._base_seq or since_seq > self._next_seq
        eff_seq = self._base_seq if reset else since_seq
        if eff_seq < self._next_seq:
          parts: list[bytes] = []
          for chunk_end, raw in self._chunks:
            chunk_start = chunk_end - len(raw)
            if chunk_end <= eff_seq:
              continue
            offset = max(0, eff_seq - chunk_start)
            parts.append(raw[offset:])
          payload = b"".join(parts)
          return {
              "session_id": self.session_id,
              "reset": reset,
              "seq": self._next_seq,
              "data_b64": base64.b64encode(payload).decode("ascii"),
              "exited": self._exited,
              "exit_code": self._exit_code,
          }
        if self._exited or (cancel_event and cancel_event.is_set()):
          return {
              "session_id": self.session_id,
              "reset": reset,
              "seq": self._next_seq,
              "data_b64": "",
              "exited": self._exited,
              "exit_code": self._exit_code,
          }
        remaining = deadline - time.monotonic()
        if remaining <= 0:
          return {
              "session_id": self.session_id,
              "reset": reset,
              "seq": self._next_seq,
              "data_b64": "",
              "exited": self._exited,
              "exit_code": self._exit_code,
          }
        self._cond.wait(timeout=min(remaining, 0.25))

  def write_and_resize(
      self,
      *,
      data: bytes = b"",
      cols: int | None = None,
      rows: int | None = None,
      force_redraw: bool = False,
      since_seq: int | None = None,
  ) -> dict[str, Any]:
    with self._cond:
      fd = self._master_fd
      exited = self._exited
      before_seq = self._next_seq

    if exited or fd is None:
      return {
          "session_id": self.session_id,
          "exited": True,
          "exit_code": self._exit_code,
          "seq": before_seq,
          "data_b64": "",
      }

    resized = False
    if cols is not None and rows is not None:
      c = max(20, min(1000, int(cols)))
      r = max(4, min(500, int(rows)))
      if c != self._cols or r != self._rows:
        self._cols = c
        self._rows = r
        try:
          _set_winsize(fd, r, c)
          resized = True
        except OSError:
          pass
      elif force_redraw:
        try:
          _set_winsize(fd, r, c + 1)
          time.sleep(0.06)
          _set_winsize(fd, r, c)
          resized = True
        except OSError:
          pass
    elif force_redraw:
      try:
        _set_winsize(fd, self._rows, self._cols + 1)
        time.sleep(0.06)
        _set_winsize(fd, self._rows, self._cols)
        resized = True
      except OSError:
        pass

    if data:
      view = memoryview(data)
      written = 0
      while written < len(view):
        try:
          n = os.write(fd, view[written:])
          if n <= 0:
            break
          written += n
        except BlockingIOError:
          select.select([], [fd], [], 0.05)
        except OSError:
          break

    if since_seq is not None and (data or resized):
      return self.read_since(since_seq, timeout_sec=0.016)

    return {
        "session_id": self.session_id,
        "exited": self._exited,
        "exit_code": self._exit_code,
        "seq": self._next_seq,
        "data_b64": "",
    }

  def stop_pty(self) -> None:
    with self._cond:
      proc = self._proc
      fd = self._master_fd
      self._proc = None
      self._master_fd = None

    if proc is not None and proc.poll() is None:
      try:
        os.killpg(proc.pid, signal.SIGTERM)
      except OSError:
        try:
          proc.terminate()
        except OSError:
          pass
      try:
        proc.wait(timeout=0.5)
      except subprocess.TimeoutExpired:
        try:
          os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
          proc.kill()
    if fd is not None:
      try:
        os.close(fd)
      except OSError:
        pass

  def command_display(self) -> str:
    if self.d8_path:
      parts = [str(self.d8_path), *self.d8_args]
      return shlex.join(parts)
    if self.active_trace_files:
      return "garage " + shlex.join(str(p) for p in self.active_trace_files)
    return str(self.garage_path)

  def short_command_display(self) -> str:
    if self.d8_path:
      short_d8 = self.d8_path.name
      if self.d8_path.parent.name:
        short_d8 = f"{self.d8_path.parent.name}/{short_d8}"
      short_args = []
      for a in self.d8_args:
        if "/" in a and not a.startswith("-"):
          short_args.append(Path(a).name)
        else:
          short_args.append(a)
      return " ".join([short_d8, *short_args])
    if self.active_trace_files:
      return "garage " + " ".join(p.name for p in self.active_trace_files)
    return self.title

  def to_persisted(self) -> dict[str, Any]:
    return {
        "session_id": self.session_id,
        "conversation_id": self.conversation_id,
        "title": self.title,
        "cwd": str(self.cwd),
        "garage_path": str(self.garage_path),
        "d8_path": str(self.d8_path) if self.d8_path else None,
        "d8_args": self.d8_args,
        "compare_d8_path":
            (str(self.compare_d8_path) if self.compare_d8_path else None),
        "compare_d8_args": self.compare_d8_args,
        "trace_files": [str(p) for p in self.active_trace_files],
        "primary_trace":
            (str(self.primary_trace_path) if self.primary_trace_path else None),
        "function_filter": self.function_filter,
        "live": self.live,
        "timeout_sec": self.timeout_sec,
        "d8_exit_code": self.d8_exit_code,
        "d8_duration_ms": self.d8_duration_ms,
        "trace_bytes": self.trace_bytes,
        "warning": self.warning,
        "created_at": self.created_at,
    }

  @classmethod
  def from_persisted(cls, rec: dict[str, Any],
                     traces_dir: Path) -> "GarageSession | None":
    try:
      sid = str(rec["session_id"])
      cwd = Path(rec.get("cwd") or os.getcwd())
      if not cwd.is_dir():
        cwd = Path.cwd()
      d8_path = Path(rec["d8_path"]) if rec.get("d8_path") else None
      garage_path = _resolve_garage_path(rec.get("garage_path"), d8_path, cwd)
      if not garage_path:
        return None
      trace_files = [
          Path(p) for p in (rec.get("trace_files") or []) if Path(p).is_file()
      ]
      live = bool(rec.get("live", False))
      if not live and not trace_files and not (d8_path and d8_path.is_file()):
        return None
      sess = cls(
          session_id=sid,
          conversation_id=str(rec.get("conversation_id") or f"cwd:{cwd}"),
          title=str(rec.get("title") or sid),
          cwd=cwd,
          garage_path=garage_path,
          d8_path=d8_path,
          d8_args=[str(x) for x in (rec.get("d8_args") or [])],
          compare_d8_path=(Path(rec["compare_d8_path"])
                           if rec.get("compare_d8_path") else None),
          compare_d8_args=([str(x) for x in rec["compare_d8_args"]]
                           if rec.get("compare_d8_args") is not None else None),
          compare_trace_file=None,
          explicit_trace_files=trace_files if not d8_path else [],
          function_filter=rec.get("function_filter"),
          live=live,
          timeout_sec=float(rec.get("timeout_sec") or 60.0),
          traces_dir=traces_dir,
      )
      sess.active_trace_files = trace_files
      sess.primary_trace_path = (
          Path(rec["primary_trace"]) if rec.get("primary_trace") and
          Path(rec["primary_trace"]).is_file() else
          (trace_files[-1] if trace_files else None))
      sess.d8_exit_code = rec.get("d8_exit_code")
      sess.d8_duration_ms = int(rec.get("d8_duration_ms") or 0)
      sess.trace_bytes = int(rec.get("trace_bytes") or 0)
      sess.warning = str(rec.get("warning") or "")
      sess.created_at = float(rec.get("created_at") or time.time())
      # Start dormant (not user-exited); resurrected transparently on any poll/input.
      sess._dormant = True
      sess._exited = False
      return sess
    except Exception:  # pylint: disable=broad-except
      return None

  def ensure_running(self,
                     cols: int | None = None,
                     rows: int | None = None) -> bool:
    """Starts the PTY if dormant or exited and backed by saved trace file(s)."""
    with self._cond:
      running = self._proc is not None and not self._exited and not self._dormant
    if running:
      return True
    if not self.live and self.active_trace_files and all(
        p.is_file() for p in self.active_trace_files):
      self.start_pty(cols=cols, rows=rows)
      return True
    return False

  def summary(self) -> dict[str, Any]:
    return {
        "session_id": self.session_id,
        "conversation_id": self.conversation_id,
        "title": self.title,
        "cwd": str(self.cwd),
        "command": self.command_display(),
        "short_command": self.short_command_display(),
        "garage_path": str(self.garage_path),
        "trace_files": [str(p) for p in self.active_trace_files],
        "primary_trace":
            (str(self.primary_trace_path) if self.primary_trace_path else None),
        "trace_bytes": self.trace_bytes,
        "d8_exit_code": self.d8_exit_code,
        "d8_duration_ms": self.d8_duration_ms,
        "live": self.live,
        "dual_run": len(self.active_trace_files) >= 2,
        "function_filter": self.function_filter,
        "warning": self.warning,
        "exited": self._exited,
        "exit_code": self._exit_code,
        "created_at": self.created_at,
    }


class GarageMcpServer:
  """MCP JSON-RPC 2.0 server managing Garage sessions."""

  def __init__(self, data_dir: Path) -> None:
    self.data_dir = data_dir
    self.traces_dir = data_dir / "traces"
    self.index_path = data_dir / "sessions.json"
    self._lock = threading.Lock()
    self._stdout_lock = threading.Lock()
    self._sessions: dict[str, GarageSession] = {}
    self._session_order: list[str] = []
    self._active_by_conv: dict[str, str] = {}
    self._last_active_id: str | None = None
    self._counter = 0
    self._cancelled: dict[Any, threading.Event] = {}
    self._load_persisted_sessions()
    atexit.register(self.shutdown)

  def _load_persisted_sessions(self) -> None:
    if not self.index_path.is_file():
      return
    try:
      data = json.loads(self.index_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
      return
    max_num = int(data.get("counter") or 0)
    for rec in data.get("sessions") or []:
      sess = GarageSession.from_persisted(rec, self.traces_dir)
      if not sess:
        continue
      self._sessions[sess.session_id] = sess
      self._session_order.append(sess.session_id)
      self._active_by_conv[sess.conversation_id] = sess.session_id
      self._last_active_id = sess.session_id
      m = re.fullmatch(r"s(\d+)", sess.session_id)
      if m:
        max_num = max(max_num, int(m.group(1)))
    if data.get("last_active_id") in self._sessions:
      self._last_active_id = data["last_active_id"]
    self._counter = max_num

  def _save_persisted_sessions(self) -> None:
    with self._lock:
      recent_ids = self._session_order[-50:]
      payload = {
          "counter":
              self._counter,
          "last_active_id":
              self._last_active_id,
          "sessions": [
              self._sessions[sid].to_persisted()
              for sid in recent_ids
              if sid in self._sessions
          ],
      }
    try:
      self.data_dir.mkdir(parents=True, exist_ok=True)
      tmp = self.index_path.with_suffix(".json.tmp")
      tmp.write_text(json.dumps(payload, indent=2), encoding="utf-8")
      tmp.replace(self.index_path)
    except OSError:
      pass

  def shutdown(self) -> None:
    with self._lock:
      sessions = list(self._sessions.values())
    for s in sessions:
      s.stop_pty()

  def _session_list_summaries(self,
                              conversation_id: str | None = None
                             ) -> list[dict[str, Any]]:
    with self._lock:
      out: list[dict[str, Any]] = []
      for sid in reversed(self._session_order):
        s = self._sessions.get(sid)
        if not s:
          continue
        if conversation_id and s.conversation_id != conversation_id:
          continue
        out.append(s.summary())
      return out

  def _get_session(
      self,
      session_id: str | None,
      conversation_id: str | None = None,
      *,
      allow_global_fallback: bool = False,
  ) -> GarageSession | None:
    with self._lock:
      if session_id:
        return self._sessions.get(session_id)
      if conversation_id:
        sid = self._active_by_conv.get(conversation_id)
        return self._sessions.get(sid) if sid else None
      if allow_global_fallback and self._last_active_id:
        return self._sessions.get(self._last_active_id)
      return None

  def _build_app_html(self) -> str:
    return (UI_DIR / "app.html").read_text(encoding="utf-8")

  def _tool_definitions(self) -> list[dict[str, Any]]:
    return [
        {
            "name": "garage_open",
            "title": "Open in Garage",
            "description": (
                "Runs d8 with V8 compiler trace/graph flags (or loads existing "
                "trace files) and opens the interactive Garage TUI in Jetski's "
                "right-hand Auxiliary Pane."),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "conversation_id": {
                        "type":
                            "string",
                        "description":
                            ("Conversation ID owning this Garage tab (isolates "
                             "sessions per conversation)."),
                    },
                    "cwd": {
                        "type": "string",
                        "description": "Working directory (usually V8 root).",
                    },
                    "garage_path": {
                        "type":
                            "string",
                        "description": (
                            "Absolute path to the garage binary. Auto-resolved "
                            "from out/<dir>/garage or PATH if omitted."),
                    },
                    "d8_path": {
                        "type":
                            "string",
                        "description":
                            "Path to d8 binary (e.g. out/x64.optdebug/d8).",
                    },
                    "d8_args": {
                        "type":
                            "array",
                        "items": {
                            "type": "string"
                        },
                        "description":
                            "Flags and JS script arguments passed to d8.",
                    },
                    "compare_d8_path": {
                        "type":
                            "string",
                        "description": (
                            "Optional baseline d8 binary for dual-run diff (D)."
                        ),
                    },
                    "compare_d8_args": {
                        "type":
                            "array",
                        "items": {
                            "type": "string"
                        },
                        "description": (
                            "Optional baseline d8 flags/args for dual-run diff (D)."
                        ),
                    },
                    "compare_session_id": {
                        "type":
                            "string",
                        "description": (
                            "Optional earlier session_id to diff against (loads "
                            "earlier.log and current.log in dual-run mode)."),
                    },
                    "trace_files": {
                        "type":
                            "array",
                        "items": {
                            "type": "string"
                        },
                        "description":
                            ("Open pre-existing trace .log file(s) directly "
                             "instead of invoking d8."),
                    },
                    "function_filter": {
                        "type":
                            "string",
                        "description": (
                            "Optional regex passed to garage --function <REGEX>."
                        ),
                    },
                    "live": {
                        "type":
                            "boolean",
                        "description": (
                            "If true, stream live via `garage -- d8 ...` instead "
                            "of capturing a reusable .log file first."),
                    },
                    "timeout_sec": {
                        "type":
                            "number",
                        "description":
                            "Timeout in seconds for d8 trace capture (default 60).",
                    },
                    "title": {
                        "type":
                            "string",
                        "description":
                            "Short label shown in the Garage session switcher.",
                    },
                },
            },
            "_meta": {
                "ui": {
                    "resourceUri": APP_URI,
                    "visibility": ["model", "app"],
                },
                "com.google.antigravity/ui": {
                    "entrypoints": [{
                        "type": "aux_pane",
                        "title": "Garage"
                    },]
                },
            },
        },
        {
            "name": "garage_list_sessions",
            "title": "List Garage Sessions",
            "description": (
                "Lists Garage trace sessions captured for this conversation so "
                "you can reference an earlier baseline via compare_session_id."
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "conversation_id": {
                        "type": "string",
                        "description": "Conversation ID to filter sessions by.",
                    }
                },
            },
        },
        {
            "name":
                "garage_state",
            "description":
                "App-only: fetch or resurrect a Garage session after tab reload/reconnect.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "session_id": {
                        "type": "string"
                    },
                    "conversation_id": {
                        "type": "string"
                    },
                    "cols": {
                        "type": "integer"
                    },
                    "rows": {
                        "type": "integer"
                    },
                },
            },
            "_meta": {
                "ui": {
                    "visibility": ["app"]
                }
            },
        },
        {
            "name":
                "garage_poll",
            "description":
                "App-only: long-poll PTY output bytes from a Garage session.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "session_id": {
                        "type": "string"
                    },
                    "since_seq": {
                        "type": "integer"
                    },
                    "timeout_ms": {
                        "type": "integer"
                    },
                },
            },
            "_meta": {
                "ui": {
                    "visibility": ["app"]
                }
            },
        },
        {
            "name":
                "garage_input",
            "description":
                "App-only: send keystrokes/mouse bytes and terminal size to Garage.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "session_id": {
                        "type": "string"
                    },
                    "data_b64": {
                        "type": "string"
                    },
                    "data_utf8": {
                        "type": "string"
                    },
                    "cols": {
                        "type": "integer"
                    },
                    "rows": {
                        "type": "integer"
                    },
                    "force_redraw": {
                        "type": "boolean"
                    },
                    "since_seq": {
                        "type": "integer"
                    },
                },
            },
            "_meta": {
                "ui": {
                    "visibility": ["app"]
                }
            },
        },
        {
            "name":
                "garage_rerun",
            "description":
                "App-only: re-run d8 (optional) and restart Garage for a session.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "session_id": {
                        "type": "string"
                    },
                    "rerun_d8": {
                        "type": "boolean"
                    },
                    "cols": {
                        "type": "integer"
                    },
                    "rows": {
                        "type": "integer"
                    },
                },
            },
            "_meta": {
                "ui": {
                    "visibility": ["app"]
                }
            },
        },
        {
            "name":
                "garage_select_session",
            "description":
                "App-only: switch active session or launch a dual-run diff between two sessions.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "session_id": {
                        "type": "string"
                    },
                    "compare_with_session_id": {
                        "type": "string"
                    },
                    "cols": {
                        "type": "integer"
                    },
                    "rows": {
                        "type": "integer"
                    },
                },
            },
            "_meta": {
                "ui": {
                    "visibility": ["app"]
                }
            },
        },
    ]

  def _handle_garage_open(self,
                          args: dict[str, Any],
                          meta_conv_id: str | None = None) -> dict[str, Any]:
    has_workload = bool(
        args.get("d8_args") or args.get("d8_path") or args.get("trace_files"))
    raw_conv_id = str(args.get("conversation_id") or meta_conv_id or "").strip()
    if not has_workload:
      # Launched manually from the AuxPane '+' menu or restored across reload with `{}`.
      # When tied to a specific conversation (forwarded by Jetski in
      # `_meta["antigravity.google/conversation_id"]`), strictly isolate to that
      # conversation so unrelated chats never inherit another chat's trace.
      cur = self._get_session(
          None,
          raw_conv_id or None,
          allow_global_fallback=not bool(raw_conv_id),
      )
      if cur is not None:
        cur.ensure_running()
        sessions = self._session_list_summaries(raw_conv_id or
                                                cur.conversation_id)
        return self._tool_result(
            f"Showing active Garage session {cur.session_id}: {cur.title}",
            {
                "session": cur.summary(),
                "sessions": sessions
            },
        )
      sessions = (
          self._session_list_summaries(raw_conv_id) if raw_conv_id else [])
      return self._tool_result(
          "Garage pane opened (no trace loaded yet). Ask the agent: "
          "'show me in garage'.",
          {
              "session": None,
              "sessions": sessions
          },
      )

    cwd = Path(args.get("cwd") or os.getcwd()).expanduser().resolve()
    if not cwd.is_dir():
      cwd = Path.cwd()
    conv_id = raw_conv_id or f"cwd:{cwd}"

    d8_args = [str(x) for x in (args.get("d8_args") or [])]
    trace_files = [
        Path(x).expanduser() if Path(x).expanduser().is_absolute() else
        (cwd / x).resolve() for x in (args.get("trace_files") or [])
    ]
    d8_path = (None if trace_files and not args.get("d8_path") else
               _resolve_d8_path(args.get("d8_path"), cwd))
    if not trace_files and (not d8_path or not d8_path.is_file()):
      raise RuntimeError(
          f"Could not find d8 executable (got d8_path={args.get('d8_path')!r}, "
          f"cwd={str(cwd)!r}). Build d8 first, e.g. `autoninja -C out/x64.optdebug d8`."
      )

    garage_path = _resolve_garage_path(args.get("garage_path"), d8_path, cwd)
    if not garage_path:
      raise RuntimeError(
          "Could not find `garage` binary in out/<dir>/garage or PATH. "
          "Build it first via `autoninja -C out/x64.optdebug garage`.")

    compare_d8_args = args.get("compare_d8_args")
    if compare_d8_args is not None:
      compare_d8_args = [str(x) for x in compare_d8_args]
    compare_d8_path = (
        _resolve_d8_path(args.get("compare_d8_path"), cwd)
        if args.get("compare_d8_path") else None)

    compare_trace_file: Path | None = None
    compare_sid = args.get("compare_session_id")
    if compare_sid:
      prev = self._get_session(str(compare_sid))
      if not prev or not prev.primary_trace_path:
        raise RuntimeError(
            f"compare_session_id {compare_sid!r} not found or has no saved trace."
        )
      compare_trace_file = prev.primary_trace_path

    with self._lock:
      self._counter += 1
      session_id = f"s{self._counter}"

    title = str(args.get("title") or "").strip()
    if not title:
      js_candidates = [
          Path(a).name for a in d8_args if not a.startswith("-") and
          ("/" in a or a.endswith(".js") or a.endswith(".mjs"))
      ]
      label = js_candidates[-1] if js_candidates else (
          trace_files[-1].name if trace_files else "trace")
      title = label

    session = GarageSession(
        session_id=session_id,
        conversation_id=conv_id,
        title=title,
        cwd=cwd,
        garage_path=garage_path,
        d8_path=d8_path,
        d8_args=d8_args,
        compare_d8_path=compare_d8_path,
        compare_d8_args=compare_d8_args,
        compare_trace_file=compare_trace_file,
        explicit_trace_files=trace_files,
        function_filter=args.get("function_filter"),
        live=bool(args.get("live", False)),
        timeout_sec=float(args.get("timeout_sec") or 60.0),
        traces_dir=self.traces_dir,
    )
    session.prepare_traces()
    session.start_pty()

    with self._lock:
      self._sessions[session_id] = session
      self._session_order.append(session_id)
      self._active_by_conv[conv_id] = session_id
      self._last_active_id = session_id
    self._save_persisted_sessions()

    info = session.summary()
    lines = [
        f"Opened Garage session `{session_id}` ({session.title}) in the side pane.",
        f"- Command: `{info['command']}`",
        f"- Garage binary: `{info['garage_path']}`",
    ]
    if not session.live:
      size_kb = info["trace_bytes"] / 1024.0
      lines.append(
          f"- Trace captured: {size_kb:.1f} KiB in {info['d8_duration_ms']} ms "
          f"(d8 exit code: {info['d8_exit_code']})")
      if info["dual_run"]:
        lines.append(
            "- Dual-run comparison loaded: press `D` in Garage to diff functions across both runs."
        )
    if info["warning"]:
      lines.append(f"- Warning: {info['warning']}")

    return self._tool_result(
        "\n".join(lines),
        {
            "session": info,
            "sessions": self._session_list_summaries(conv_id),
        },
    )

  def _handle_tool_call(
      self,
      name: str,
      args: dict[str, Any],
      cancel_event: threading.Event | None,
      meta_conv_id: str | None = None,
  ) -> dict[str, Any]:
    if name == "garage_open":
      return self._handle_garage_open(args, meta_conv_id=meta_conv_id)

    if name == "garage_list_sessions":
      conv_id = str(args.get("conversation_id") or meta_conv_id or
                    "").strip() or None
      sessions = self._session_list_summaries(conv_id)
      active_sid = self._active_by_conv.get(conv_id) if conv_id else None
      return self._tool_result(
          json.dumps(sessions, indent=2),
          {
              "sessions": sessions,
              "active_session_id": active_sid
          },
      )

    if name == "garage_state":
      req_sid = args.get("session_id")
      req_conv = str(args.get("conversation_id") or meta_conv_id or
                     "").strip() or None
      session = self._get_session(
          req_sid,
          req_conv,
          allow_global_fallback=not bool(req_conv),
      )
      if session and req_conv and session.conversation_id != req_conv:
        session = None
      if not session and req_sid:
        # Requested session_id no longer exists (or belonged to another chat);
        # fall back only within the same conversation (or globally if none).
        session = self._get_session(
            None,
            req_conv,
            allow_global_fallback=not bool(req_conv),
        )
      if session:
        session.ensure_running(cols=args.get("cols"), rows=args.get("rows"))
        return self._tool_result(
            f"Active {session.session_id}",
            {
                "session":
                    session.summary(),
                "sessions":
                    self._session_list_summaries(req_conv or
                                                 session.conversation_id),
            },
        )
      return self._tool_result(
          "no active session",
          {
              "session":
                  None,
              "sessions":
                  (self._session_list_summaries(req_conv) if req_conv else []),
          },
      )

    if name == "garage_poll":
      req_sid = args.get("session_id")
      session = self._get_session(req_sid)
      if not session:
        return self._tool_result(
            "session missing",
            {
                "session_id": req_sid,
                "missing": True,
                "sessions": self._session_list_summaries(),
            },
        )
      since_seq = int(args.get("since_seq") or 0)
      if session._dormant:
        session.ensure_running()
      timeout_ms = int(args.get("timeout_ms") or 12000)
      res = session.read_since(
          since_seq,
          timeout_sec=max(0.0, min(20.0, timeout_ms / 1000.0)),
          cancel_event=cancel_event,
      )
      return self._tool_result("ok", res)

    if name == "garage_input":
      session = self._get_session(args.get("session_id"))
      if not session:
        raise RuntimeError("No active Garage session")
      if session._dormant:
        session.ensure_running(cols=args.get("cols"), rows=args.get("rows"))
      raw = b""
      if args.get("data_b64"):
        raw = base64.b64decode(args["data_b64"])
      elif args.get("data_utf8"):
        raw = str(args["data_utf8"]).encode("utf-8")
      res = session.write_and_resize(
          data=raw,
          cols=args.get("cols"),
          rows=args.get("rows"),
          force_redraw=bool(args.get("force_redraw", False)),
          since_seq=args.get("since_seq"),
      )
      return self._tool_result("ok", res)

    if name == "garage_rerun":
      session = self._get_session(args.get("session_id"))
      if not session:
        raise RuntimeError("No active Garage session")
      if bool(args.get("rerun_d8", True)) and not session.live:
        session.prepare_traces()
      session.start_pty(cols=args.get("cols"), rows=args.get("rows"))
      return self._tool_result(
          f"Re-ran {session.title}",
          {
              "session": session.summary(),
              "sessions": self._session_list_summaries(session.conversation_id),
          },
      )

    if name == "garage_select_session":
      target_id = args.get("session_id")
      compare_id = args.get("compare_with_session_id")
      session = self._get_session(target_id)
      if not session:
        raise RuntimeError(f"Unknown session: {target_id!r}")
      conv_id = session.conversation_id

      if compare_id:
        other = self._get_session(compare_id)
        if not other or not other.primary_trace_path or not session.primary_trace_path:
          raise RuntimeError(
              "Both sessions must have saved trace files to compare.")
        with self._lock:
          self._counter += 1
          diff_id = f"s{self._counter}"
        diff_session = GarageSession(
            session_id=diff_id,
            conversation_id=conv_id,
            title=f"{other.title} vs {session.title}",
            cwd=session.cwd,
            garage_path=session.garage_path,
            d8_path=None,
            d8_args=[],
            compare_d8_path=None,
            compare_d8_args=None,
            compare_trace_file=None,
            explicit_trace_files=[
                other.primary_trace_path,
                session.primary_trace_path,
            ],
            function_filter=session.function_filter,
            live=False,
            timeout_sec=session.timeout_sec,
            traces_dir=self.traces_dir,
        )
        diff_session.prepare_traces()
        diff_session.start_pty(cols=args.get("cols"), rows=args.get("rows"))
        with self._lock:
          self._sessions[diff_id] = diff_session
          self._session_order.append(diff_id)
          self._active_by_conv[conv_id] = diff_id
          self._last_active_id = diff_id
        self._save_persisted_sessions()
        session = diff_session
      else:
        with self._lock:
          self._active_by_conv[conv_id] = session.session_id
          self._last_active_id = session.session_id
        session.ensure_running(cols=args.get("cols"), rows=args.get("rows"))
        self._save_persisted_sessions()

      return self._tool_result(
          f"Selected {session.session_id}",
          {
              "session": session.summary(),
              "sessions": self._session_list_summaries(conv_id),
          },
      )

    raise KeyError(f"Unknown tool: {name}")

  @staticmethod
  def _tool_result(text: str, structured: dict[str, Any]) -> dict[str, Any]:
    return {
        "content": [{
            "type": "text",
            "text": text
        }],
        "structuredContent": structured,
    }

  def _send(self, msg: dict[str, Any], use_content_length: bool) -> None:
    encoded = json.dumps(msg, separators=(",", ":")).encode("utf-8")
    with self._stdout_lock:
      if use_content_length:
        header = f"Content-Length: {len(encoded)}\r\n\r\n".encode("ascii")
        sys.stdout.buffer.write(header + encoded)
      else:
        sys.stdout.buffer.write(encoded + b"\n")
      sys.stdout.buffer.flush()

  def handle_message(self, msg: dict[str, Any],
                     use_content_length: bool) -> None:
    method = msg.get("method")
    req_id = msg.get("id")
    params = msg.get("params") or {}

    if method == "notifications/cancelled":
      cancelled_id = params.get("requestId")
      with self._lock:
        ev = self._cancelled.get(cancelled_id)
      if ev:
        ev.set()
      return

    # Notifications have no `id` and expect no response.
    if req_id is None:
      return

    cancel_ev = threading.Event()
    with self._lock:
      self._cancelled[req_id] = cancel_ev

    try:
      if method == "initialize":
        result: Any = {
            "protocolVersion": params.get("protocolVersion") or "2025-06-18",
            "capabilities": {
                "tools": {
                    "listChanged": False
                },
                "resources": {
                    "listChanged": False,
                    "subscribe": False
                },
            },
            "serverInfo": {
                "name": "v8_garage",
                "version": "0.1.0"
            },
        }
      elif method == "ping":
        result = {}
      elif method == "tools/list":
        result = {"tools": self._tool_definitions()}
      elif method == "resources/list":
        result = {
            "resources": [{
                "uri": APP_URI,
                "name": "V8 Garage",
                "description": "Interactive V8 Garage TUI side-pane app",
                "mimeType": APP_MIME,
            }]
        }
      elif method == "resources/templates/list":
        result = {"resourceTemplates": []}
      elif method == "resources/read":
        uri = params.get("uri")
        if uri != APP_URI:
          self._send(
              {
                  "jsonrpc": "2.0",
                  "id": req_id,
                  "error": {
                      "code": -32002,
                      "message": f"Resource not found: {uri}",
                  },
              },
              use_content_length,
          )
          return
        html = self._build_app_html()
        result = {
            "contents": [{
                "uri": APP_URI,
                "mimeType": APP_MIME,
                "text": html,
                "_meta": {
                    "ui": {
                        "prefersBorder": False
                    }
                },
            }]
        }
      elif method == "tools/call":
        tool_name = str(params.get("name") or "")
        tool_args = params.get("arguments") or {}
        req_meta = params.get("_meta") or {}
        meta_conv_id = str(
            req_meta.get("antigravity.google/conversation_id") or
            "").strip() or None
        try:
          result = self._handle_tool_call(
              tool_name, tool_args, cancel_ev, meta_conv_id=meta_conv_id)
        except KeyError as exc:
          self._send(
              {
                  "jsonrpc": "2.0",
                  "id": req_id,
                  "error": {
                      "code": -32602,
                      "message": str(exc)
                  },
              },
              use_content_length,
          )
          return
        except Exception as exc:  # pylint: disable=broad-except
          result = {
              "isError": True,
              "content": [{
                  "type": "text",
                  "text": f"Error: {exc}"
              }],
          }
      else:
        self._send(
            {
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {
                    "code": -32601,
                    "message": f"Method not found: {method}",
                },
            },
            use_content_length,
        )
        return

      self._send(
          {
              "jsonrpc": "2.0",
              "id": req_id,
              "result": result
          },
          use_content_length,
      )
    finally:
      with self._lock:
        self._cancelled.pop(req_id, None)

  def serve_stdio(self) -> None:
    pool = ThreadPoolExecutor(max_workers=16, thread_name_prefix="garage-rpc")
    stdin = sys.stdin.buffer
    try:
      while True:
        line = stdin.readline()
        if not line:
          break
        stripped = line.strip()
        if not stripped:
          continue
        if stripped.lower().startswith(b"content-length:"):
          length = int(stripped.split(b":", 1)[1].strip())
          while True:
            hdr = stdin.readline()
            if not hdr or hdr in (b"\r\n", b"\n"):
              break
          body = stdin.read(length)
          if not body:
            break
          msg = json.loads(body.decode("utf-8"))
          pool.submit(self.handle_message, msg, True)
        else:
          msg = json.loads(stripped.decode("utf-8"))
          pool.submit(self.handle_message, msg, False)
    finally:
      pool.shutdown(wait=False, cancel_futures=True)
      self.shutdown()


def main() -> None:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument("--data-dir", default=None, help="Plugin data directory")
  args = parser.parse_args()
  server = GarageMcpServer(_default_data_dir(args.data_dir))
  server.serve_stdio()


if __name__ == "__main__":
  main()
