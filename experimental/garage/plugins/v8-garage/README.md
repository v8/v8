# V8 Garage (`v8-garage`)

Interactive V8 compiler trace & IR explorer in Jetski's right-hand **Auxiliary Pane**, powered by [`garage`](../../README.md).

Ask the agent **"show me in garage"** (for a bug PoC, mjsunit test, benchmark snippet, or before/after fix comparison). The agent automatically:

1. Infers the right `d8` flags from conversation context (`--print-maglev-graphs`, `--turbolev --print-turbolev-frontend`, `--trace-turbo-graph`, `--print-bytecode`, `--trace-deopt`, `--print-opt-code`, etc.) — or asks if ambiguous.
2. Verifies `d8` has the required GN printer flags (`v8_enable_maglev_graph_printer`, `v8_enable_disassembler`) and builds `d8` / `garage` in the active V8 workspace if needed.
3. Runs the workload and opens the **real `garage` TUI** automatically in a side-pane tab next to the chat, complete with:
   - Full `garage` navigation: def-use jumps (`i` / `u` / `Ctrl+O`), basic-block folding (`Space`, `z`), structural node-identity phase diff (`d`), dual-run before/after diff (`D`), lenses (`:checks`, `:phi`, `:spill`, `:megamorphic`, `:deopts`), deopt timeline (`Tab` + `Enter`), and JS source alignment (`S`).
   - Top control bar with **Session Switcher**, **Compare (`D`) selector**, **1-click Re-run** (after rebuilding `d8`), and **OSC 52 (`y`/`Y`) → Copy & Attach to Chat**.

## Installation

### Googlers in Jetski Hub (1-Click Marketplace)

Once mirrored into `//depot/google3/third_party/v8/HEAD/experimental/garage/plugins/v8-garage/`, open Jetski's **Plugins** page, search for **`v8-garage`**, and click **Install**.

### Local V8 Checkout / Antigravity / Pre-submit

From a V8 checkout:

```sh
sh experimental/garage/plugins/v8-garage/install.sh
```

Use `--copy` for a standalone copy into `~/.gemini/config/plugins/v8-garage`, or `--uninstall` to remove it.
