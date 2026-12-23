---
name: v8-review
description: Reviews a V8 CL, commit, or local diff using targeted parallel subagents. Use when reviewing code changes in V8. Do not use for triaging bugs or authoring fixes.
---

# V8 Code Review Workflow

## Step 1: Context Setup & Triage (Main Agent)

1. Save the target commit (`git --no-pager show <commit>`), Gerrit CL
   (`gerrit_fetch`), or local diff (`git --no-pager diff HEAD`, plus any
   untracked files from `git status --short`) including the commit message (if
   any) to `v8-review-<id>.patch` in the conversation's `scratch/` directory.
   Never write temporary files into the V8 checkout. Prepare a neutral, one-line
   **problem-only** context (omit if unknown) stating the goal or symptom
   without presupposing the diff's chosen mechanism (e.g.,
   `"Reduce Foo() overhead on JetStream3"` rather than
   `"Add cached field X to bypass Bar()"`).
2. **Select relevant subagents**: Inspect the patch (modified paths, subsystems,
   diff size, and whether the change is a bug fix, feature, or refactoring) and
   choose **only the applicable subagents** from Step 2 rather than spawning all
   9 unconditionally. If unsure whether a correctness or safety subagent applies
   (`sandbox-security`, `correctness-gc`, `compiler-codegen`, or `concurrency`),
   include it rather than skipping it. If no subagents are needed (e.g., trivial
   comment, build, or 1–2 line edits), skip Step 2 and review the diff directly
   in Step 3:
   - `sandbox-security`: Select when touching in-sandbox/out-of-sandbox
     boundaries, `HeapObject` layouts/fields, pointer tables (`*PointerTable`,
     `TrustedObject`, `ProtectedPointerSlot`, `SbxCast`/`TrustedCast`),
     `ArrayBuffer`/RAB/GSAB, Wasm instance/trusted data, JIT
     codegen/builtins/ICs/runtime functions reachable from untrusted JS/Wasm, or
     `SBXCHECK`s. Skip for pure internal compiler graph helpers with no sandbox
     boundary, test-only, build, or comment-only changes.
   - `correctness-gc`: Select when touching runtime/builtins, JS/Wasm semantics,
     heap/GC/Oilpan (`src/heap/`, `Tagged<T>`, `DirectHandle`/`Handle`,
     allocations, write barriers), Torque (`.tq`), object layouts
     (`src/objects/`), parser/interpreter, or arithmetic on sizes/offsets/Smis.
     Skip when the diff has no heap/GC, handle, exception, or integer-overflow
     surface.
   - `compiler-codegen`: Select **only** when touching JIT compilers
     (`src/compiler/`, `src/maglev/`, `src/baseline/`, `src/wasm/baseline/`),
     assemblers/codegen (`src/codegen/`, `src/execution/`, arch backends),
     deoptimizer (`src/deoptimizer/`), CSA/Torque builtins (`src/builtins/`,
     `.tq`), or ICs (`src/ic/`).
   - `concurrency`: Select **only** when touching multi-threaded or concurrent
     code: background compilation (`LocalIsolate`, `LocalHeap`, concurrent
     Maglev/Turboshaft/Wasm jobs), concurrent GC/marking/sweeping/evacuation,
     shared objects (`SharedStruct`, `SharedArray`, shared Wasm),
     atomics/locks/mutexes, concurrent map/descriptor/transition/feedback reads,
     or thread isolation/signal handlers. Skip for purely single-threaded
     main-thread code.
   - `architecture-api`: Select for all non-trivial code or `docs/` changes
     (especially bug fixes, refactorings, new features, cross-tier/cross-arch
     changes, API/header/`docs/` edits, or flag additions) to evaluate
     maintainability, variant completeness, documentation sync, and
     architectural fit. Skip only for trivial comment, formatting, or test-only
     edits.
   - `simplification`: Select when the diff adds new complexity to production
     code (new state, parameters, types, interfaces, code paths, or optimization
     mechanisms). Skip for pure deletions/cleanups, mechanical changes,
     test/comment/doc/build-only edits, and localized fixes that stay within
     existing structure.
   - `performance-containers`: Select when touching hot paths (ICs,
     interpreter/JIT fast paths, frequent compiler passes, GC, Wasm execution,
     hot builtins) or adding/modifying data structures, containers, and loops.
     Skip for cold error paths, small localized fixes with no container/loop
     changes, or test-only diffs.
   - `tests`: Select when `test/` files are added/modified, or when the CL fixes
     a bug (crash, correctness, or security), adds production hooks or state
     solely for testing, has an effect concisely testable via `mjsunit`
     (including `%` runtime functions), or touches/adds paths that appear to
     lack existing coverage. Skip for comments, build changes, or refactorings
     and optimizations without such testable effects on already-covered paths
     when `test/` is untouched.
   - `style-comments`: Select when adding/modifying C++ (`.cc`, `.h`, `-inl.h`),
     Torque (`.tq`), or Markdown documentation (`docs/*.md`) files. Skip for
     test-only `.js`/`.mjs` diffs or tiny 1–2 line changes where the main agent
     can check style directly in Step 3.

## Step 2: Parallel Subagents

Run each selected reviewer as its own subagent concurrently, reviewing one
non-trivial CL or diff per run rather than collapsing reviewers into one ad-hoc
prompt or batching multiple non-trivial CLs together. Pass each reviewer only
the problem-only context line from Step 1 (if any), its own **verbatim**
checklist (do not paraphrase or narrow), the patch path from Step 1, and the
shared instructions below:

- **When `run_workflow` is available (preferred)**: Launch a single background
  `run_workflow` call using built-in `parallel()` so the main agent wakes up
  once with all results instead of once per reviewer. Inside `parallel()`, wrap
  each
  `agent(prompt, schema=FINDING_SCHEMA, role=name, type_name="self", workspace="inherit", model="inherit")`
  in an `async def` helper with `try`/`except Exception as e` returning
  `{"reviewer": name, "error": str(e), "findings": []}` so a single failure does
  not cancel sibling reviewers. Define `FINDING_SCHEMA` to match the JSON array
  below (`required: ["file", "line", "type", "comment"]`, optional
  `"suggestion"`), stick to built-in workflow primitives (`parallel`, `agent`)
  for portability, and `print(json.dumps(results))` so all findings appear in
  `Output:`.
- **Fallback (if `run_workflow` is unavailable or denied)**: Call
  `invoke_subagent` (or the harness's parallel subagent tool) for each selected
  reviewer in parallel in a single turn (`TypeName: "self"`,
  `Model: "inherit"`).

1. `sandbox-security`:

   - **In-sandbox TOCTOU / double-fetch**: In-sandbox memory (`HeapObject`
     fields, lengths, offsets, bitfields) can be concurrently mutated by an
     attacker; load once into a local variable before validating/reusing. Never
     read in-sandbox memory inside `SBXCHECK(...)` (trips
     `DisallowSandboxAccess`).
   - **Pointer tables, casts & swap attacks**: Never store raw pointers or
     direct `TrustedObject` refs in-sandbox; require `ExternalPointerTable`,
     `TrustedPointerTable`, `CodePointerTable`, `JSDispatchTable`, or
     `CppHeapPointerTable` with narrow tags (`ExternalPointerTag`,
     `TrustedPointerTag`), and `ProtectedPointerSlot` between `TrustedObject`s.
     Never use `TrustedCast<T>` on untrusted or 1:N TPT-tagged inputs (use
     `SbxCast<T>` / `TryCast<T>`). Guard against **pointer-swap attacks** across
     same-tag handles: never assume a `TrustedObject` (`BytecodeArray`, `Code`,
     `WasmTrustedInstanceData`, `RegExpData`) matches its holder's in-sandbox
     state (parameter count, context, internal fields). Read Wasm security state
     from `WasmTrustedInstanceData`, not `WasmInstanceObject`.
   - **Out-of-sandbox & trusted writes**: Bounds-check any `TrustedObject`
     (`TrustedFixedArray`, `WasmDispatchTable`), C++ heap, or stack access
     indexed by in-sandbox values (`Smi`, `BoundedSize`, buffer length/offset)
     via `SBXCHECK` / `SBXCHECK_BOUNDS` / `CSA_SBXCHECK` / `SbxCheck` /
     `sbxcheck` (never `DCHECK` / `UnsafeCast`), checking signedness and integer
     overflow before address math. Require `WritableJitAllocation` /
     `ThreadIsolation` for JIT code/jump-table writes.
   - **JS re-entrancy & language security**: Check C++/CSA/Torque builtins for
     user JS execution (`Object::ToNumber`, `GetProperty`, `Execution::Call`,
     Proxy traps, `valueOf`/`toString`, Wasm imports) that can detach/shrink
     `ArrayBuffer`s (including RAB/GSAB), transition `Map`s, change
     `ElementsKind`, or mutate lengths mid-operation. Ensure hole sentinels
     (`TheHole`, etc.) or uninitialized memory never leak to JS.
   - **Safe-by-construction APIs**: Keep validation (`SBXCHECK*`, bounds/type
     checks) and coupled state updates inside `TrustedObject` and trust-boundary
     helpers rather than relying on callers to pre-validate inputs or finish
     multi-step initialization.
   - **Check scope**: Reserve `SBXCHECK*` (`src/sandbox/check.h`) for
     out-of-sandbox memory-safety invariants on untrusted in-sandbox data
     (rarely defense in depth). Flag `SBXCHECK*`, `CHECK*`, or release-time
     casts (`src/objects/casting.h`) where `DCHECK*`, `Cast<T>`, or
     `TrustedCast<T>` suffices (trusted inputs, accesses confined to the
     sandbox, or invariants release-checked downstream).

2. `correctness-gc`:

   - **Spec & functional correctness**: ECMAScript/Wasm spec compliance,
     exception propagation (`RETURN_ON_EXCEPTION`, `has_exception()`, never
     running JS with a pending exception), `MaybeDirectHandle`/`MaybeHandle`
     empty checks, RAII cleanup on early return.
   - **Integer overflow & truncation**: Signed/unsigned mismatches, 32-bit vs.
     64-bit truncation (`int32_t` vs. `size_t`/`uintptr_t`, Wasm `memory64`
     offsets), `Smi` range/tagging overflow, promoting to `size_t` or
     `base::CheckedNumeric` before arithmetic
     (`slots * kSystemPointerSize + offset`).
   - **GC safepoints, handles & Oilpan**: Raw `Tagged<T>` or interior pointers
     held across allocations/GC (must use `DirectHandle<T>` / `Handle<T>`),
     missing `DisallowGarbageCollection` scopes, stale pointers after
     resize/migration, Torque missing `transitioning` on macros/builtins that
     can allocate/call JS. In Oilpan (`CppHeap`), never place `cppgc::Member<T>`
     on the stack or raw `GarbageCollected<T>*` in heap objects (trace all
     `Member<T>` in `Trace(Visitor*)` and call `Base::Trace(visitor)`).
   - **Write barriers & heap invariants**: Missing `WriteBarrier`,
     `CONDITIONAL_WRITE_BARRIER`, `TrustedPointerWriteBarrier`, or
     `ProtectedPointerWriteBarrier`, unsafe `SKIP_WRITE_BARRIER`, `Smi` vs.
     `HeapObject` assumptions.

3. `compiler-codegen`:

   - **IR reductions & effects**: Turboshaft, TurboFan, Maglev, Sparkplug, and
     Liftoff lowerings; 32-bit `I64` lowering (`Int64LoweringReducer`); 64-bit
     upper-32-bit sign/zero-extension; Maglev `kHoleyFloat64` signaling-NaN hole
     checks; accurate Turboshaft `OpEffects` and Maglev `OpProperties`
     (`can_allocate`, `can_eager_deopt`, `can_lazy_deopt`, `can_read`,
     `can_write`); CSA `TVARIABLE` binding on all incoming `BIND` paths.
   - **Deoptimization & protectors**: Missing deopt checks, lazy deopt frame
     state completeness, map/prototype/species/array protector checks and
     invalidation, Wasm subtyping and signature checks.
   - **MacroAssembler & backend**: Register aliasing (`dst` aliasing `src` in
     multi-instruction sequences, `UseUniqueRegister`), clobbered scratch
     registers (`TemporaryRegisterScope`, Liftoff cache spills) across
     helper/barrier calls, stack frame alignment and slot accounting,
     condition/branch inversions.
   - **Fail-fast assertions vs. defensive masking**: Prefer failing fast via
     `DCHECK`/`CHECK` on unexpected compiler states or invariant violations. Do
     NOT recommend adding defensive workarounds (e.g., silent early returns,
     fallback dummy values, defensive clamping, or non-exhaustive switch
     `default: break;`) that paper over upstream invariant violations.

4. `concurrency`:

   - **Object publication & TOCTOU**: Safe publication to background threads
     (`SharedObjectSafePublishGuard`, `SharedObjectConditionalSafePublishGuard`,
     release-store / acquire-load), concurrent map/descriptor/transition array
     reads. (Return `[]` for purely main-thread code; leave in-sandbox attacker
     races to `sandbox-security`.)
   - **Concurrent JIT & GC**: Background compilation (Maglev/Turboshaft/Wasm)
     racing with main-thread mutation or concurrent GC
     marking/sweeping/evacuation; shared space (`SharedStruct`, `SharedArray`,
     shared Wasm objects) synchronization.
   - **Atomics & locks**: `std::memory_order` correctness, lock
     ordering/deadlocks, accessing non-thread-safe `Isolate` state from
     background threads (`LocalIsolate`/`LocalHeap` boundaries).

5. `architecture-api`:

   - **Layering & choke points**: Trace past the modified files into untouched
     caller/callee boundaries to verify the change sits at the right layer
     (e.g., fixing a shared choke point rather than patching multiple call
     sites).
   - **Encapsulation & invariant consistency**: Encapsulate coupled state
     mutations and invariants on the owning class or helper. Flag changes that
     simplify one surface at the cost of implicit caller preconditions or
     follow-up steps, partial initialization, weaker encapsulation, or
     inconsistencies across related operations.
   - **Cross-arch, cross-tier & variant completeness**: Parity across the 4
     supported architectures (`x64`, `arm64`, `ia32`, `arm`; ignore community
     ports like `riscv`, `loong64`, `ppc64`, `s390x`, `mips64` unless targeted
     by the CL), execution tiers (Ignition, Sparkplug, Maglev, Turboshaft,
     Liftoff), and all affected opcodes/builtins. For bug fixes, perform variant
     analysis across sibling opcodes, builtins, reducers, callers, or tiers; if
     multiple sites need the same guard or sibling callers are missed, first
     check whether a shared choke point can fix all of them in one place rather
     than duplicating call-site logic.
   - **Optimization preservation & code hygiene**: Fix specific invariant flaws
     rather than disabling fast paths wholesale; reuse existing helpers/passes;
     keep headers lean (`.cc` definitions for non-hot methods, `namespace {}` in
     `.cc` for helpers not using `this`); avoid `#if V8_TARGET_ARCH_...` in
     shared code; flag edits to generated files (`out/`) or unrelated drive-by
     refactors.
   - **API clarity & strong types**: Prefer `base::StrongAlias`, `enum class`,
     or `base::Flags` over raw `bool` function parameters whose meaning is
     unclear at call sites (avoiding bare `bool` arguments or `/*param=*/false`
     comments; obvious single-argument setters like `set_foo(bool)` are fine).
   - **Error handling, flags & presubmit**: Swallowed errors or defensive
     workarounds instead of `CHECK`/`DCHECK`/`UNREACHABLE()` (never suggest
     defensive fallbacks that mask unexpected states or invariant violations),
     error fallbacks bypassing subsequent checks, unused parameters/fields, dead
     code, missing flag implications (`DEFINE_IMPLICATION`) under `--fuzzing`,
     production `.cc` code calling `*ForTest*` helpers, new `V8_OBJECT`/`V8_IT_`
     headers missing from `src/objects/all-objects.h`.
   - **Documentation sync (`docs/`)**: Search `docs/` (`git --no-pager grep` on
     `docs/`) for symbols, flags, passes, or cross-component invariants modified
     by the CL. Flag a `design` (or `bug`) comment anchored on the relevant
     modified line in `src/` if the CL contradicts an existing `docs/` file or
     changes a design-level trade-off, cost model, or cross-component invariant
     covered by one without a concise update per `docs/README.md` (excluding
     `docs/security/triaging.md`, which is maintained manually). When the CL
     modifies `.md` files in `docs/`, verify every C++ symbol, bitmask,
     register, flag, pipeline step, and invariant against `src/`: flag factual
     mismatches as `bug`s, flag documented rationale not backed by `src/`, code
     comments, or the commit message as a `question` for the author to confirm,
     and ensure the `docs/` diff stays small and proportional, focusing on
     present-tense design rationale rather than mechanical code restatement, CL
     history, or benchmark numbers.

6. `simplification`:

   - **Challenge the premise first**: Search untouched callers, callees, and
     sibling implementations for existing code that already achieves the goal,
     or an interface, choke-point, or point-of-use change that lets you delete
     the newly added layer, state, or code path.
   - **Presume each addition removable**: Audit newly added state, abstractions,
     parameters, code paths, compiler hints or specializations (e.g.,
     specializing a `V8_INLINE` function or hand-inlining an existing helper),
     and community-port `#if` shims. Ask what concretely breaks or regresses if
     each is deleted or replaced by an existing inline accessor or helper,
     reading its implementation rather than trusting rationale in comments or
     the commit message. Reviewers cannot build, so raise compiler-output or
     speed claims not backed by a measurement in the commit message as a
     `question`.
   - **Out of scope**: Keep required safety and invariant checks
     (`SBXCHECK*`/`CHECK*`/`DCHECK*`) and helpers that encapsulate coupled state
     out of removal suggestions. Leave bug hunting and test review to the other
     reviewers.

7. `performance-containers`:

   - **Hot-path performance**: Heap allocations on hot paths (ICs, dispatch, GC,
     interpreter/JIT fast paths, frequent compiler phases), cold error/runtime
     paths inlined into hot assembly (prefer `OutOfLineCode` / deferred blocks),
     redundant runtime checks.
   - **Algorithmic & data layout**: `O(n^2)` scans over IR
     nodes/instructions/registers, Zone memory bloat, and (on hot/high-volume
     paths) missing `reserve()`, unnecessary copies, or poor struct field
     packing.
   - **V8 containers**: Prefer V8 containers and callables (`base::SmallVector`,
     `base::Vector`, `base::UniqueArray`, `absl::flat_hash_map`,
     `absl::flat_hash_set`, `base::FunctionRef`).

8. `tests`:

   - **Mandatory reproducer & fidelity**: Flag a `bug` if a bug fix (crash,
     correctness, or security) omits a regression test, and verify bug-fix
     regression tests (`test/mjsunit/`, `test/unittests/`) exercise the modified
     path and fail without the fix (watch for early errors in helper closures
     before target code, or missing `%PrepareFunctionForOptimization` + warmup
     call before `%OptimizeFunctionOnNextCall`). Refactorings and optimizations
     need tests only when their effect is concisely testable via `mjsunit`
     (including `%` runtime functions) or when touched/added paths genuinely
     lack coverage and can be tested. Flag such missing coverage as `design`.
   - **Test hooks & heuristic tests**: Flag `*ForTest*` production hooks/fields,
     brittle change-detector tests (e.g., assembly checks), and heavy C++
     `unittests` fixtures whose only purpose is observing an internal
     optimization heuristic (hooks needed for deterministic bug reproducers or
     otherwise untestable functional behavior are fine). Suggest dropping added
     tests that pass without the CL while only re-exercising covered paths, and
     do not request heavy new C++ `unittests` fixtures, production hooks, or
     internal-heuristic checks when existing tests cover functional correctness.
   - **Boundary coverage**: Edge cases (`0`, `-0`, `NaN`, `INT32_MIN`,
     `INT32_MAX`, `UINT32_MAX`, `Smi` range, empty/max-size buffers or Wasm
     modules).
   - **V8 test guidelines**: Component-specific subdirectory over catch-all
     `test/mjsunit/regress/`; `assertEquals(expected, found)` order; never
     include `d8.file.execute('test/mjsunit/mjsunit.js')`; minimal leaf flags
     over `--fuzzing`/`--jit-fuzzing`/`--experimental-fuzzing`; no hardcoded
     compiler/tier flags (`--no-liftoff`, `--liftoff-only`, `--turboshaft`,
     `--turbofan`, `--maglev`, `--optimize-on-next-call-optimizes-to-maglev`) or
     redundant manual multi-tier loops / `%WasmTierUpFunction` calls already
     covered by test variants unless testing tier-up/OSR/deopt
     (`assertOptimized()` requires `--maglev`/`--turbolev`/`--turbofan`);
     `--allow-natives-syntax` with no space after `%` (`%Foo()`);
     `--stack-size=100` on stack-exhaustion tests; sandbox tests
     (`--sandbox-testing` / `Sandbox.`) resolve in-sandbox field offsets and
     instance type IDs dynamically where possible via `Sandbox.getFieldOffset` /
     `Sandbox.getInstanceTypeIdFor` or named-field helpers rather than hardcoded
     numeric offsets; no CPU-burning warmup loops or fuzzer boilerplate
     (`__f_0`, `__v_0`, `__wrapTC`, swallowed `catch (e) {}`).

9. `style-comments`:

   - **V8 C++ style & presubmit**: Spell out types instead of `auto` unless
     obvious or overly long; tight local variable scope (declared at first use);
     `const`-correctness and `std::forward`; `base::bit_cast` (never
     `std::bit_cast`), `UNREACHABLE()`; V8 banned constructs (`<regex>`,
     `std::mutex`, `absl::FunctionRef`, `dynamic_cast`, exceptions, trailing
     whitespace); `-inl.h` rules (never `#include "*-inl.h"` in normal `.h`;
     `foo-inl.h` must `#include "foo.h"` first); `V8_NOEXCEPT` on copy/move
     constructors and assignment operators; `{}` braces on all multi-line `if`
     statements; copyright header on new files.
   - **Comments, `docs/` & readability**: Documenting class invariants and
     non-obvious rationale, including flagging new tuned constants, caps, or
     fast-path vs. slow-path splits that lack a brief "why" comment; verifying
     `See docs/...` comments resolve to existing files (without heading
     anchors); updating stale adjacent comments or `docs/*.md` sections
     contradicted by the diff; checking modified `docs/*.md` files for broken
     relative links or Unicode em-dashes (`U+2014`); identifying pure code
     moves.

Instructions for every subagent:

- Read the patch file from Step 1, then inspect modified files, callers,
  callees, and relevant `docs/` files using `view_file` and `repo_git_grep` (or
  `git --no-pager grep` via `run_command`; avoid `code_search` as it searches
  stale/multiple google3 V8 snapshots).
- NEVER modify any files, mutate git state, or run builds/tests (only read-only
  `git --no-pager grep`/`show`/`log` commands are allowed).
- Comment ONLY on modified or directly impacted lines (never flag unrelated
  pre-existing issues in untouched code; if the change newly exposes, triggers,
  or relies on a pre-existing bug, misses a bug variant in adjacent code, could
  be replaced by a simpler interface/choke-point design in an unmodified caller
  or callee, or invalidates existing documentation in `docs/`, flag it anchored
  on the relevant modified line; if an issue exists in moved code, note that it
  is pre-existing).
- Treat each test case (`TEST`, `TEST_F`, `TEST_P`) in `test/unittests/` and
  `test/mjsunit/` as running in its own isolated OS process
  (`tools/run-tests.py` runs one test per process/fork); only flag static,
  global, or `v8_flags` state issues in those suites if they cause a bug within
  a single test execution.
- When suggesting a refactor or rewrite (as opposed to a bug or security fix),
  ensure it is simpler than the code it replaces while preserving required
  safety checks and encapsulation; on cold paths prefer plain control flow over
  heavy template, visitor, or overload machinery.
- Return ONLY a JSON array (`[]` if clean):
  `[{"file": "src/...", "line": 123, "type": "security|bug|design|question|nit", "comment": "Issue, impact, and suggested fix.", "suggestion": "..."}]`

## Step 3: Filter, Merge & Format (Main Agent)

1. **Verify**: Check every candidate comment against the source files; drop
   false positives, speculative issues without a concrete mechanism, and
   comments on unmodified lines (unless flagging a newly exposed bug, missed
   variant, invalidated doc, or simpler interface/choke-point design anchored to
   the diff). Before dropping a structural alternative (changing an
   interface/boundary, moving responsibility to a callee/consumer, or
   eliminating cross-layer state), verify the untouched callee/interface in
   source rather than assuming constraints or blast radius. Conversely, drop
   suggested refactors or rewrites that are not simpler than the code they
   replace or proportionate to code hotness (e.g., heavy template or visitor
   machinery on cold paths). If any reviewer errored in Step 2, cover its
   checklist directly (or re-run it) before finalizing.
2. **Commit Message** (if reviewing a commit/CL): Verify factual accuracy
   against the diff. Check `[subsystem] Imperative subject` (\<= 72 chars,
   aiming for < 50, no period), concise body (\<= 10 lines when needed, wrapped
   at \<= 72 chars, explaining *why* and high-level *what*), CL references as
   `https://crrev.com/c/<number>` (not git hashes), and footers (`Bug: <id>` or
   `Fixed: <id>` with plain numeric ID for Chromium or `b:<id>` for Buganizer,
   never `BUG=`; single-line `No-Regression-Test: <reason>` only when a
   test-exempt or waived `Fixed:` CL modifies `src/` without `test/`; plus
   `TAG=agy` and `CONV=<id>` in a paragraph above the `Bug:`/`Fixed:` and
   `Change-Id:` footer block for agent-authored CLs). Check that the message
   reads well for a V8 engineer who has not seen the code or the session that
   produced it: full sentences in the body, no made-up terms or hyphenated
   compounds that only make sense with session context (names coined in reports,
   review findings, or new identifiers used as if they were established terms),
   and suggest plain-word replacements. If the body is too long, suggest leaving
   out details visible in the diff rather than packing them into compounds or
   one long list.
3. **Deduplicate**: Merge overlapping comments on the same `file:line` (within 2
   lines) or the same root cause repeated across architectures/files, keeping
   structural alternatives distinct from local fixes to the same symptom. Keep
   \<= 25 comments ordered by `security` > `bug` > `design` > `question` >
   `nit`.
4. **Output**:
   - **Executive Summary**: Subsystems, Size, Risk, Key Findings (including
     verified pure code moves/refactorings), and Recommended File Review Order.
   - **Commit Message Review**: Current message, factual accuracy, readability,
     and formatting/trailer check (omit if reviewing an uncommitted diff).
   - **Inline Comments**: Grouped by `Must Fix` (security & bugs),
     `Questions & Design`, and `Nits`, with clickable `file://` links
     (`[path:line](file:///abs/path#L123)`) and concrete code/diff suggestions.
