---
name: garage
description: >-
  Runs a V8 JavaScript example, PoC, regression test, or benchmark with the
  appropriate d8 trace/graph flags and opens the interactive Garage TUI in
  Jetski's right-hand Auxiliary Pane (including dual-run before/after diffs).
  Use whenever the user says "show me in garage", "open in garage", "diff in
  garage", or asks to inspect V8 Maglev, Turbolev, Turboshaft, TurboFan,
  bytecode, deopts, or disassembly in Garage.
---

# Show in Garage (`v8-garage`)

When the user asks to view an example, PoC, test, or trace in **Garage**, follow this workflow to select the right `d8` flags, ensure `d8` and `garage` are built with printer support, and launch the **Garage** side-pane tab automatically via the `garage_open` MCP tool.

---

## Step 1: Identify Target Workload & Compiler Flags

Infer what the user wants to inspect from the active conversation (the bug, CL, pass, tier, or crash being discussed):

| Conversation Context | Recommended `d8` Flags |
| :--- | :--- |
| **Maglev IR / passes / general Maglev bug** | `--no-concurrent-recompilation --predictable --no-enable-lazy-source-positions --print-maglev-graphs --trace-deopt` |
| **Maglev deopt / frame state bug** | `--no-concurrent-recompilation --predictable --no-enable-lazy-source-positions --print-maglev-graphs --print-maglev-deopt-verbose --trace-deopt` |
| **Maglev regalloc / codegen** | `--no-concurrent-recompilation --predictable --no-enable-lazy-source-positions --print-maglev-graphs --print-maglev-code --code-comments` |
| **Turbolev (Maglev frontend -> Turboshaft)** | `--no-concurrent-recompilation --predictable --no-enable-lazy-source-positions --turbolev --print-turbolev-frontend --trace-turbo-graph` |
| **Turbolev frontend only** | `--no-concurrent-recompilation --predictable --no-enable-lazy-source-positions --turbolev --print-turbolev-frontend` |
| **Turboshaft / TurboFan pipeline** | `--no-concurrent-recompilation --predictable --no-enable-lazy-source-positions --trace-turbo-graph` |
| **Turboshaft / TurboFan + machine assembly** | `--no-concurrent-recompilation --predictable --no-enable-lazy-source-positions --trace-turbo-graph --print-opt-code --code-comments` |
| **Ignition bytecode & IC feedback vectors** | `--no-enable-lazy-source-positions --print-bytecode` |
| **Tiering / OSR / deopt timeline** | `--no-enable-lazy-source-positions --print-maglev-graphs --trace-opt --trace-deopt --trace-osr` |
| **Before vs. After fix (or Flag A vs. Flag B)** | Add `--no-trace-with-compilation-id` to both runs and pass the second command via `compare_d8_args` (or `compare_session_id`) so `garage` opens in **Dual-Run Diff (`D`)** mode. |

### Additional Flag Rules
- **Source-line alignment (`S` pane) requires `--no-enable-lazy-source-positions`**: By default V8 enables `--enable-lazy-source-positions`, skipping `SourcePositionTable` generation during initial bytecode compilation so `BytecodeArray` dumps omit `NNN S>` / `NNN E>` character-offset markers. Always include `--no-enable-lazy-source-positions` (unless a bug specifically depends on lazy source position collection) so pressing `S` in `garage` gets fine-grained bidirectional highlighting across Bytecode arrays and Maglev IR nodes (`Ctrl+W` focuses the source pane, `j`/`k` highlights aligned rows, `Enter` cycles them). Note: machine disassembly (`Instructions` from `--print-maglev-code` / `--print-opt-code`) shows inline comments with `--code-comments`, though `garage` currently maps `S` line highlighting to bytecode and IR graph rows rather than `LineInfo::Disasm` rows.
- **Preserve PoC-required flags**: Always keep flags required to trigger the PoC or test (`--allow-natives-syntax`, `--expose-gc`, `--maglev`, `--turbolev-future`, `--jit-fuzzing`, etc.), placing trace flags alongside them. Never pass `--no-concurrent-recompilation` or `--predictable` if the bug specifically requires concurrent recompilation threads to reproduce.
- **mjsunit tests**: If running a `test/mjsunit/...` file that relies on `mjsunit.js`, pass `test/mjsunit/mjsunit.js <test_file.js>` in `d8_args`.
- **Large traces / specific function**: If the script compiles dozens of functions and the user cares about a specific function `foo`, pass `function_filter: "^foo$"` (maps to `garage --function '^foo$'`). Leave `function_filter` unset for small PoCs so top-level / anonymous compilations stay visible.
- **When in doubt, ask!** If the conversation does not indicate which compiler tier or artifact the user wants to inspect, call `ask_question` with 3–4 concrete flag presets (putting `(Recommended)` first) instead of guessing.

---

## Step 2: Resolve `d8` and Verify GN Printer Flags

Silent empty traces happen when `d8` was compiled without graph printers or disassembler support:

1. **Pick the build directory** in the active V8 workspace (prefer `out/x64.optdebug` or `out/x64.debug` on Linux, `out/arm64.optdebug` or `out/arm64.debug` on macOS). If the active workspace is a lightweight `git worktree` without its own `out/` directory (and you haven't modified C++ files locally), resolve the parent V8 checkout via `dirname "$(git rev-parse --path-format=absolute --git-common-dir)"` (e.g. `~/v8/v8/out/x64.optdebug`).
2. **Check `<out_dir>/args.gn` before running**:
   - `--print-maglev-graphs`, `--print-maglev-graph`, and `--print-turbolev-frontend` require `V8_ENABLE_MAGLEV_GRAPH_PRINTER` (enabled by default in `is_debug = true` and `v8_optimized_debug = true`; in pure release builds, check `v8_enable_maglev_graph_printer = true`).
   - `--print-opt-code`, `--print-maglev-code`, and `--print-code` require `v8_enable_disassembler = true` (enabled in debug/optdebug builds or when explicitly set).
   - If the chosen `out/` directory lacks the needed printer flag, switch to `out/x64.optdebug` / `out/x64.debug` (or enable the GN arg and build `d8`).
3. **Ensure `d8` is up to date**: If local C++ files were edited or `d8` is not yet built in `<out_dir>`, run `autoninja -C <out_dir> d8`.

---

## Step 3: Resolve or Build `garage`

Resolve `garage_path` in this order:

1. **Workspace changes in `experimental/garage/`**: If `git status --porcelain experimental/garage` is non-empty (or `<out_dir>/garage` already exists), build/use `<out_dir>/garage`:
   ```bash
   autoninja -C <out_dir> garage
   ```
   *(Fallback if `enable_rust` is off in `<out_dir>`: `third_party/rust-toolchain/bin/cargo build --release --manifest-path experimental/garage/Cargo.toml` -> `experimental/garage/target/release/garage`.)*
2. **Installed `garage` binary**: Check `command -v garage` or `~/.local/bin/garage`.
3. **Fresh build in workspace**: Run `autoninja -C <out_dir> garage` and pass `<out_dir>/garage`.

---

## Step 4: Open the Garage AuxPane Tab (`garage_open`)

Call the `garage_open` MCP tool on `v8-garage_v8_garage` (or `v8_garage` if installed standalone outside a plugin — check `<mcp_servers>`):

```json
{
  "conversation_id": "<Conversation ID from google_user_information>",
  "cwd": "/abs/path/to/v8/workspace",
  "garage_path": "/abs/path/to/garage",
  "d8_path": "/abs/path/to/out/x64.optdebug/d8",
  "d8_args": [
    "--no-concurrent-recompilation",
    "--predictable",
    "--allow-natives-syntax",
    "--print-maglev-graphs",
    "--trace-deopt",
    "/abs/path/to/poc.js"
  ],
  "title": "poc.js (Maglev)"
}
```

- **Per-conversation isolation**: Always pass `conversation_id` (from `<google_user_information>`) so each Jetski conversation keeps its own isolated list of Garage trace sessions and `Diff with…` entries.

- **Auto-open**: Calling `garage_open` automatically opens (or updates) the **Garage** tab in Jetski's right-hand Auxiliary Pane — do **not** emit `sidecar://` links.
- **Dual-run comparison (`D`)**:
  - To compare two flag sets on the same binary (e.g. `--turbolev` vs `--no-turbolev`), pass `compare_d8_args` (and optional `compare_d8_path` if comparing baseline vs patched `d8`).
  - Or call `garage_list_sessions` and pass `compare_session_id` to diff a newly built fix against a trace captured earlier in the conversation!
- **Brief response**: Confirm what flags/script were loaded and mention 2–3 relevant `garage` keys for the current task (e.g., `d` for phase diff, `D` for dual-run diff, `i`/`u` for def-use chains, `:checks` / `:deopts`, `Tab` for deopt timeline, `S` for JS source alignment, `y`/`Y` to copy & attach to chat).
