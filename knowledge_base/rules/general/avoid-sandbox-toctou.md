---
name: v8/avoid-sandbox-toctou
description: When in-sandbox data flows into trusted/out-of-sandbox memory or execution, load fields, lengths, maps, handles, or pointers once (or re-validate with SBXCHECK), and never read sandbox memory inside SBXCHECK.
rubric: security
severity: blocking
citations:
  - path: docs/sandbox/architecture.md
    heading: 1. TOCTOU (Time-of-Check to Time-of-Use) Double-Fetch
    quote: >-
      Load the in-sandbox value into a local C++ variable once (using
      Relaxed_Load if concurrent mutation is possible), run SBXCHECK on the
      local variable, and pass that local variable to all downstream operations.
  - path: src/sandbox/check.h
    quote: >-
      It's unsafe to access sandbox memory during a SBXCHECK since such an
      access will be inherently racy as we need to assume an attacker can modify
      the value inside the sandbox right before and after the check.
---

**Rule.** Under the V8 sandbox threat model, treat all writable memory inside
the sandbox address space as concurrently attacker-modifiable. Whenever
in-sandbox data flows into out-of-sandbox (trusted) memory, pointer tables, or
execution, avoid double-fetching untrusted state across check-and-use
boundaries:

1. **Load in-sandbox fields once when they cross the sandbox boundary**:
   When scalar fields, lengths, capacities, offsets, bitfields, slot entries,
   or `Map` / `InstanceType` values read from in-sandbox `HeapObject`s (or
   in-sandbox `ArrayBuffer` / Wasm backing stores) flow into out-of-sandbox
   sizing, allocations, copies, indexing, or execution (or compiler broker
   queries like `MapRef::Is*Map()` vs. live `*map.object()`), load the value
   once into a local variable (using `Relaxed_Load` where concurrent mutation
   is possible) and reuse that local across the check and use.
2. **Preserve consistency across function boundaries**: When an in-sandbox
   length, handle, or resolved trusted/external pointer (via
   `TrustedPointerTable`, `ExternalPointerTable`, `CodePointerTable`,
   `CppHeapPointerTable`, `JSDispatchTable`, `JSArrayBuffer::extension()` /
   `GetBackingStore()`, `JSRegExp::data()`, or `Managed<T>` /
   `CppGCManaged<T>`) is needed across a call boundary, prefer passing the
   already-loaded length, view (`std::span` / `base::Vector`), or resolved
   trusted/external pointer into callees (or using single-load atomic helpers
   such as `ExchangeResource` or `load_if_published`) rather than re-fetching
   from the in-sandbox holder. If a second read from the sandbox is hard to
   avoid across a function boundary, load it into a new local and re-validate
   the required invariant with `SBXCHECK*` before trusting it for
   out-of-sandbox memory or execution instead of assuming the caller's check
   still holds.
3. **Never read in-sandbox memory inside `SBXCHECK*`**: Load untrusted
   in-sandbox values into local variables before evaluating `SBXCHECK`,
   `SBXCHECK_EQ`, `SBXCHECK_BOUNDS`, or any other `SBXCHECK_*` macro, and avoid
   calling helpers inside `SBXCHECK*` whose implementation (including debug
   `DCHECK`s) reads in-sandbox memory.
4. **Scope**: Do not flag benign TOCTOUs where a second read cannot affect
   out-of-sandbox (trusted) memory or execution (for example, purely in-sandbox
   reads/writes, harmless behavioral differences under corruption, or code that
   re-validates the second read with `SBXCHECK*`). Also do not flag repeated
   reads of immutable `ReadOnlySpace` objects, fields of an already-loaded
   out-of-sandbox `TrustedObject` (such as `BytecodeArray`, `RegExpData`, or
   `WasmTrustedInstanceData` after its handle was fetched once), or C++ stack /
   Zone / broker-cached values. Only flag double-fetches of untrusted
   in-sandbox memory where concurrent mutation between reads can cause
   out-of-sandbox corruption, out-of-bounds access, mismatched trusted/external
   state, or control-flow corruption, or trigger a `DisallowSandboxAccess`
   fault.

**Why.** Under the V8 sandbox attacker model, an attacker can arbitrarily and
concurrently modify any writable memory inside the sandbox address space from
another thread. Reading a field, length, map, handle, or pointer from an
in-sandbox object more than once creates a Time-of-Check to Time-of-Use (TOCTOU)
double-fetch race: a concurrent write between the check and the use can bypass
bounds or type validation, cause out-of-sandbox memory corruption, or leave
dependent trusted/external resources out of sync (such as a `JSRegExp`'s
`RegExpData` or a `JSArrayBuffer`'s `ArrayBufferExtension` and `BackingStore`).
Reading in-sandbox memory inside `SBXCHECK*` also triggers a hardware fault
under `DisallowSandboxAccess` in debug builds with sandbox hardware support
(PKU).

## Examples

Bad:

```cpp
// 1. Double-fetching in-sandbox lengths across sizing an out-of-sandbox buffer and copying:
size_t total = static_cast<size_t>(left->length()) + right->length();
std::vector<uint8_t> out(total);
CopyChars(out.data(), src_left, left->length());
CopyChars(out.data() + left->length(), src_right, right->length());

// 2. Re-fetching external/trusted pointers from an in-sandbox holder:
if (array_buffer->GetBackingStore()->ResizeInPlace(isolate, new_byte_length) ==
    BackingStore::ResizeOrGrowResult::kSuccess) {
  isolate->heap()->ResizeArrayBufferExtension(
      array_buffer->extension(),
      static_cast<int64_t>(new_byte_length) - array_buffer->byte_length());
}

// 3. Reading in-sandbox memory inside SBXCHECK* (TOCTOU + DisallowSandboxAccess):
SBXCHECK_BOUNDS(in_sandbox_obj->index(), trusted_table->length());
trusted_table->set(in_sandbox_obj->index(), value);

// 4. Mixing broker-cached MapRef reads with a live in-sandbox *map.object() read:
if (map.instance_type() < LAST_PRIMITIVE_HEAP_OBJECT_TYPE) return true;
if (IsJSObjectMap(*map.object())) { ... }
```

Good:

```cpp
// 1. Load in-sandbox lengths once before sizing and copying into an out-of-sandbox buffer:
const size_t left_length = left->length();
const size_t right_length = right->length();
std::vector<uint8_t> out(left_length + right_length);
CopyChars(out.data(), src_left, left_length);
CopyChars(out.data() + left_length, src_right, right_length);

// 2. Resolve the in-sandbox pointer once and reuse it (or pass to callees):
ArrayBufferExtension* extension = array_buffer->extension();
SBXCHECK(extension->is_resizable_by_js());
std::shared_ptr<BackingStore> backing_store = extension->backing_store();
const size_t old_byte_length = array_buffer->byte_length();
if (backing_store->ResizeInPlace(isolate, new_byte_length) ==
    BackingStore::ResizeOrGrowResult::kSuccess) {
  isolate->heap()->ResizeArrayBufferExtension(
      extension, static_cast<int64_t>(new_byte_length) - old_byte_length);
}

// 3. Load from the in-sandbox object before SBXCHECK* and reuse the local:
const uint32_t index = in_sandbox_obj->index();
SBXCHECK_BOUNDS(index, trusted_table->length());
trusted_table->set(index, value);

// 4. Stay on the broker-cached MapRef snapshot throughout compilation:
if (map.instance_type() < LAST_PRIMITIVE_HEAP_OBJECT_TYPE) return true;
if (map.IsJSObjectMap()) { ... }
```
