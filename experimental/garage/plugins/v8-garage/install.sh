#!/bin/sh
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#
# Install or uninstall the v8-garage Jetski / Antigravity plugin locally.
#
#   sh experimental/garage/plugins/v8-garage/install.sh            # symlink (resolves main repo if in worktree)
#   sh experimental/garage/plugins/v8-garage/install.sh --worktree # symlink directly to this worktree
#   sh experimental/garage/plugins/v8-garage/install.sh --copy     # copy self-contained bundle
#   sh experimental/garage/plugins/v8-garage/install.sh --uninstall

set -eu

PLUGIN_NAME="v8-garage"
DEST_ROOT="${JETSKI_PLUGINS_DIR:-$HOME/.gemini/config/plugins}"
DEST="$DEST_ROOT/$PLUGIN_NAME"

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
MODE="auto"

say() { printf '%s\n' "$*"; }
err() { printf 'error: %s\n' "$*" >&2; }

usage() {
  sed -n '6,11p' "$0" | sed 's/^# \{0,1\}//'
  exit 0
}

while [ $# -gt 0 ]; do
  case "$1" in
    --worktree) MODE="worktree"; shift ;;
    --copy) MODE="copy"; shift ;;
    --uninstall|--remove) MODE="uninstall"; shift ;;
    -h|--help) usage ;;
    *) err "unknown option: $1 (try --help)"; exit 2 ;;
  esac
done

if [ "$MODE" = "uninstall" ]; then
  if [ -L "$DEST" ] || [ -e "$DEST" ]; then
    rm -rf "$DEST"
    say "Removed $DEST"
  else
    say "$PLUGIN_NAME is not installed at $DEST"
  fi
  exit 0
fi

SRC="$SCRIPT_DIR"
if [ "$MODE" = "auto" ] && command -v git >/dev/null 2>&1; then
  # If invoked from a temporary git worktree, prefer linking to the main V8
  # checkout when the plugin already exists there so deleting the worktree
  # never leaves a dangling symlink.
  common_dir="$(git -C "$SCRIPT_DIR" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)"
  if [ -n "$common_dir" ] && [ "$(basename "$common_dir")" = ".git" ]; then
    main_repo="$(dirname "$common_dir")"
    candidate="$main_repo/experimental/garage/plugins/$PLUGIN_NAME"
    if [ "$candidate" != "$SCRIPT_DIR" ] && [ -f "$candidate/plugin.json" ]; then
      SRC="$candidate"
      say "Resolved main V8 checkout: $SRC"
    fi
  fi
fi

mkdir -p "$DEST_ROOT"
rm -rf "$DEST"

if [ "$MODE" = "copy" ]; then
  cp -R "$SRC" "$DEST"
  say "Copied $PLUGIN_NAME to $DEST"
else
  ln -s "$SRC" "$DEST"
  say "Linked $DEST -> $SRC"
fi

chmod +x "$SRC/server/garage_mcp.py" 2>/dev/null || true

# Ask a running Jetski Language Server to refresh MCP servers if reachable.
if [ -n "${ANTIGRAVITY_CSRF_TOKEN:-}" ]; then
  ls_addr="${ANTIGRAVITY_LS_ADDRESS:-localhost:5387}"
  curl -sf -X POST \
    -H "Content-Type: application/json" \
    -H "Connect-Protocol-Version: 1" \
    -H "x-codeium-csrf-token: ${ANTIGRAVITY_CSRF_TOKEN}" \
    -d '{}' \
    "http://${ls_addr}/exa.language_server_pb.LanguageServerService/RefreshMcpServers" \
    >/dev/null 2>&1 || true
fi

say "v8-garage is installed. Ask Jetski: \"show me this in garage\"."
