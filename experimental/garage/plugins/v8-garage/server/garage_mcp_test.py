#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Tests for the v8-garage MCP App server."""

from __future__ import annotations

import base64
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import time
import unittest

SERVER_DIR = Path(__file__).resolve().parent
SERVER_SCRIPT = SERVER_DIR / "garage_mcp.py"
V8_ROOT = SERVER_DIR.parents[4]

sys.path.insert(0, str(SERVER_DIR))
import garage_mcp  # pylint: disable=wrong-import-position


def _rpc(
    proc: subprocess.Popen[bytes],
    req_id: int,
    method: str,
    params: dict | None = None,
) -> dict:
  msg = {
      "jsonrpc": "2.0",
      "id": req_id,
      "method": method,
      "params": params or {},
  }
  assert proc.stdin is not None and proc.stdout is not None
  proc.stdin.write((json.dumps(msg) + "\n").encode("utf-8"))
  proc.stdin.flush()
  line = proc.stdout.readline()
  if not line:
    raise AssertionError(f"EOF waiting for response to {method}")
  resp = json.loads(line.decode("utf-8"))
  if resp.get("id") != req_id:
    raise AssertionError(f"Unexpected id in response: {resp}")
  if "error" in resp:
    raise AssertionError(f"RPC error on {method}: {resp}")
  return resp["result"]


def _write_fake_garage(path: Path) -> None:
  """Writes a small POSIX PTY fake of garage for hermetic testing."""
  script = """#!/usr/bin/env python3
import base64, os, select, sys, termios, tty

args = sys.argv[1:]
fd = sys.stdin.fileno()
old = termios.tcgetattr(fd)
tty.setraw(fd)
try:
  sys.stdout.write("\\x1b[?1049h\\x1b[?25l\\x1b[?1000h\\x1b[?1006h")
  sys.stdout.write("\\x1b[?2026h\\x1b[1;1H\\x1b[0;36mGARAGE FAKE " + " ".join(args) + "\\x1b[0m\\x1b[?2026l")
  sys.stdout.flush()
  while True:
    r, _, _ = select.select([fd], [], [], 0.2)
    if not r:
      continue
    ch = os.read(fd, 64)
    if not ch or b"q" in ch:
      break
    if b"y" in ch:
      payload = base64.b64encode(b"copied-line").decode("ascii")
      sys.stdout.write(f"\\x1b]52;c;{payload}\\x07")
    else:
      sys.stdout.write("\\x1b[2;1Hkey:" + ch.decode("latin1"))
    sys.stdout.flush()
finally:
  termios.tcsetattr(fd, termios.TCSADRAIN, old)
  sys.stdout.write("\\x1b[?1049l\\x1b[?25h")
  sys.stdout.flush()
"""
  path.write_text(script, encoding="utf-8")
  path.chmod(path.stat().st_mode | stat.S_IXUSR)


def _write_fake_d8(path: Path) -> None:
  script = """#!/usr/bin/env python3
import sys
print("Compiling 0x1 <JSFunction foo (sfi = 0x10)> with Maglev")
print("Args:", " ".join(sys.argv[1:]))
"""
  path.write_text(script, encoding="utf-8")
  path.chmod(path.stat().st_mode | stat.S_IXUSR)


class GarageMcpTest(unittest.TestCase):

  def _spawn_server(self, data_dir: str) -> subprocess.Popen[bytes]:
    return subprocess.Popen(
        [sys.executable,
         str(SERVER_SCRIPT), f"--data-dir={data_dir}"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

  def _stop_server(self, proc: subprocess.Popen[bytes]) -> None:
    try:
      proc.terminate()
      proc.wait(timeout=3)
    finally:
      for stream in (proc.stdin, proc.stdout, proc.stderr):
        if stream is not None:
          stream.close()

  def test_diagnose_empty_trace_args_gn(self) -> None:
    with tempfile.TemporaryDirectory() as tmpdir:
      out_dir = Path(tmpdir)
      d8 = out_dir / "d8"
      d8.write_text("", encoding="utf-8")
      (out_dir / "args.gn").write_text(
          "is_debug = false\nv8_enable_maglev_graph_printer = false\n",
          encoding="utf-8",
      )
      msg = garage_mcp._diagnose_empty_trace(d8, ["--print-maglev-graphs"])
      self.assertIn("v8_enable_maglev_graph_printer", msg)

  def test_protocol_pty_osc52_restart_and_conversation_isolation(self) -> None:
    with tempfile.TemporaryDirectory(prefix="v8-garage-test-") as tmpdir:
      tmp = Path(tmpdir)
      fake_garage = tmp / "fake_garage"
      fake_d8 = tmp / "fake_d8"
      _write_fake_garage(fake_garage)
      _write_fake_d8(fake_d8)

      data_dir = str(tmp / "data")
      proc = self._spawn_server(data_dir)
      try:
        init = _rpc(proc, 1, "initialize", {"protocolVersion": "2025-06-18"})
        self.assertIn("tools", init["capabilities"])
        self.assertIn("resources", init["capabilities"])

        tools = {t["name"]: t for t in _rpc(proc, 2, "tools/list")["tools"]}
        self.assertIn("garage_open", tools)
        open_meta = tools["garage_open"]["_meta"]
        self.assertEqual(open_meta["ui"]["resourceUri"], "ui://garage/app.html")
        self.assertEqual(
            open_meta["com.google.antigravity/ui"]["entrypoints"],
            [{
                "type": "aux_pane",
                "title": "Garage"
            }],
        )
        self.assertEqual(tools["garage_poll"]["_meta"]["ui"]["visibility"],
                         ["app"])

        res_read = _rpc(proc, 3, "resources/read",
                        {"uri": "ui://garage/app.html"})
        content = res_read["contents"][0]
        self.assertEqual(content["mimeType"], "text/html;profile=mcp-app")
        html = content["text"]
        self.assertIn("GarageTerminal", html)
        self.assertIn("ui/initialize", html)
        self.assertNotIn("http://", html)
        self.assertNotIn("https://", html)

        empty_open = _rpc(proc, 4, "tools/call", {
            "name": "garage_open",
            "arguments": {}
        })
        self.assertIsNone(empty_open["structuredContent"]["session"])

        opened = _rpc(
            proc,
            5,
            "tools/call",
            {
                "name": "garage_open",
                "arguments": {
                    "cwd": str(tmp),
                    "garage_path": str(fake_garage),
                    "d8_path": str(fake_d8),
                    "d8_args": ["--print-maglev-graphs", "poc.js"],
                    "title": "poc.js (Maglev)",
                },
                "_meta": {
                    "antigravity.google/conversation_id": "conv-A"
                },
            },
        )
        self.assertFalse(opened.get("isError", False))
        session = opened["structuredContent"]["session"]
        sid = session["session_id"]
        self.assertGreater(session["trace_bytes"], 0)

        frame = b""
        seq = 0
        deadline = time.time() + 3.0
        while b"GARAGE FAKE" not in frame and time.time() < deadline:
          polled = _rpc(
              proc,
              6,
              "tools/call",
              {
                  "name": "garage_poll",
                  "arguments": {
                      "session_id": sid,
                      "since_seq": seq,
                      "timeout_ms": 1000,
                  },
              },
          )["structuredContent"]
          frame += base64.b64decode(polled["data_b64"])
          seq = polled["seq"]
        self.assertIn(b"\x1b[?1049h", frame)
        self.assertIn(b"GARAGE FAKE", frame)

        # Input + OSC 52 copy
        inp = _rpc(
            proc,
            7,
            "tools/call",
            {
                "name": "garage_input",
                "arguments": {
                    "session_id": sid,
                    "data_utf8": "y",
                    "cols": 100,
                    "rows": 30,
                    "since_seq": seq,
                },
            },
        )["structuredContent"]
        out = base64.b64decode(inp["data_b64"]) if inp["data_b64"] else b""
        seq = inp["seq"]
        if b"\x1b]52;" not in out:
          polled2 = _rpc(
              proc,
              8,
              "tools/call",
              {
                  "name": "garage_poll",
                  "arguments": {
                      "session_id": sid,
                      "since_seq": seq,
                      "timeout_ms": 1000,
                  },
              },
          )["structuredContent"]
          out += base64.b64decode(polled2["data_b64"])
        self.assertIn(b"\x1b]52;c;", out)

        # Dual-run comparison via compare_session_id
        opened2 = _rpc(
            proc,
            9,
            "tools/call",
            {
                "name": "garage_open",
                "arguments": {
                    "cwd": str(tmp),
                    "garage_path": str(fake_garage),
                    "d8_path": str(fake_d8),
                    "d8_args": ["--print-maglev-graphs", "poc2.js"],
                    "compare_session_id": sid,
                    "title": "poc2.js (After)",
                },
                "_meta": {
                    "antigravity.google/conversation_id": "conv-A"
                },
            },
        )
        s2 = opened2["structuredContent"]["session"]
        self.assertTrue(s2["dual_run"])
        self.assertEqual(len(s2["trace_files"]), 2)

        # Wait for fake_garage to enter raw mode and draw before sending 'q'
        # (tty.setraw uses TCSAFLUSH, which discards earlier unread bytes).
        frame2 = b""
        cur_seq = 0
        deadline = time.time() + 3.0
        while b"GARAGE FAKE" not in frame2 and time.time() < deadline:
          p = _rpc(
              proc,
              10,
              "tools/call",
              {
                  "name": "garage_poll",
                  "arguments": {
                      "session_id": s2["session_id"],
                      "since_seq": cur_seq,
                      "timeout_ms": 1000,
                  },
              },
          )["structuredContent"]
          frame2 += base64.b64decode(p["data_b64"])
          cur_seq = p["seq"]
        self.assertIn(b"GARAGE FAKE", frame2)

        # Quit ('q') and instant reopen
        _rpc(
            proc,
            11,
            "tools/call",
            {
                "name": "garage_input",
                "arguments": {
                    "session_id": s2["session_id"],
                    "data_utf8": "q"
                },
            },
        )
        deadline = time.time() + 3.0
        exited = False
        while time.time() < deadline:
          p = _rpc(
              proc,
              12,
              "tools/call",
              {
                  "name": "garage_poll",
                  "arguments": {
                      "session_id": s2["session_id"],
                      "since_seq": cur_seq,
                      "timeout_ms": 500,
                  },
              },
          )["structuredContent"]
          cur_seq = p["seq"]
          if p["exited"]:
            exited = True
            break
        self.assertTrue(exited)

        rerun = _rpc(
            proc,
            13,
            "tools/call",
            {
                "name": "garage_rerun",
                "arguments": {
                    "session_id": s2["session_id"],
                    "rerun_d8": False
                },
            },
        )["structuredContent"]
        self.assertFalse(rerun["session"]["exited"])
      finally:
        self._stop_server(proc)

      # Simulate server restart + stale high since_seq + conversation isolation.
      proc2 = self._spawn_server(data_dir)
      try:
        _rpc(proc2, 1, "initialize", {"protocolVersion": "2025-06-18"})

        resurrected = b""
        seq = 99999
        saw_reset = False
        deadline = time.time() + 3.0
        while b"GARAGE FAKE" not in resurrected and time.time() < deadline:
          p = _rpc(
              proc2,
              2,
              "tools/call",
              {
                  "name": "garage_poll",
                  "arguments": {
                      "session_id": "s1",
                      "since_seq": seq,
                      "timeout_ms": 1000,
                  },
              },
          )["structuredContent"]
          self.assertFalse(p.get("missing", False))
          self.assertFalse(p.get("exited", False))
          if p.get("reset"):
            saw_reset = True
          resurrected += base64.b64decode(p["data_b64"])
          seq = p["seq"]
        self.assertTrue(saw_reset)
        self.assertIn(b"GARAGE FAKE", resurrected)

        missing = _rpc(
            proc2,
            3,
            "tools/call",
            {
                "name": "garage_poll",
                "arguments": {
                    "session_id": "s999",
                    "since_seq": 0,
                    "timeout_ms": 500,
                },
            },
        )["structuredContent"]
        self.assertTrue(missing.get("missing"))

        restored_a = _rpc(
            proc2,
            4,
            "tools/call",
            {
                "name": "garage_open",
                "arguments": {},
                "_meta": {
                    "antigravity.google/conversation_id": "conv-A"
                },
            },
        )["structuredContent"]
        self.assertIsNotNone(restored_a["session"])
        self.assertEqual(restored_a["session"]["conversation_id"], "conv-A")

        empty_b = _rpc(
            proc2,
            5,
            "tools/call",
            {
                "name": "garage_open",
                "arguments": {},
                "_meta": {
                    "antigravity.google/conversation_id": "conv-B"
                },
            },
        )["structuredContent"]
        self.assertIsNone(empty_b["session"])
        self.assertEqual(empty_b["sessions"], [])

        state_b = _rpc(
            proc2,
            6,
            "tools/call",
            {
                "name": "garage_state",
                "arguments": {},
                "_meta": {
                    "antigravity.google/conversation_id": "conv-B"
                },
            },
        )["structuredContent"]
        self.assertIsNone(state_b["session"])
      finally:
        self._stop_server(proc2)

  def test_live_d8_and_garage_if_built(self) -> None:
    d8_path = garage_mcp._resolve_d8_path(os.environ.get("D8_BIN"), V8_ROOT)
    garage_path = garage_mcp._resolve_garage_path(
        os.environ.get("GARAGE_BIN"), d8_path, V8_ROOT)
    workload = V8_ROOT / "experimental/garage/fixtures/workloads/simple.js"
    if not (d8_path and garage_path and workload.is_file()):
      self.skipTest("d8 or garage binary not built locally")

    with tempfile.TemporaryDirectory(prefix="v8-garage-live-") as tmpdir:
      proc = self._spawn_server(tmpdir)
      try:
        _rpc(proc, 1, "initialize", {"protocolVersion": "2025-06-18"})
        opened = _rpc(
            proc,
            2,
            "tools/call",
            {
                "name": "garage_open",
                "arguments": {
                    "cwd":
                        str(V8_ROOT),
                    "d8_path":
                        str(d8_path),
                    "garage_path":
                        str(garage_path),
                    "d8_args": [
                        "--no-concurrent-recompilation",
                        "--predictable",
                        "--print-maglev-graphs",
                        str(workload),
                    ],
                },
                "_meta": {
                    "antigravity.google/conversation_id": "live-test"
                },
            },
        )
        sid = opened["structuredContent"]["session"]["session_id"]
        frame = b""
        seq = 0
        deadline = time.time() + 4.0
        while len(frame) < 200 and time.time() < deadline:
          p = _rpc(
              proc,
              3,
              "tools/call",
              {
                  "name": "garage_poll",
                  "arguments": {
                      "session_id": sid,
                      "since_seq": seq,
                      "timeout_ms": 1000,
                  },
              },
          )["structuredContent"]
          frame += base64.b64decode(p["data_b64"])
          seq = p["seq"]
        self.assertGreaterEqual(len(frame), 200)
      finally:
        self._stop_server(proc)


if __name__ == "__main__":
  unittest.main()
