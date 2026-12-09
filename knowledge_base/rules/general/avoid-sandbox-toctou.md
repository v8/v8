---
name: v8/avoid-sandbox-toctou
description: When in-sandbox data flows into out-of-sandbox writes, trusted state, or execution, load fields, lengths, maps, handles, or pointers once (or re-validate with SBXCHECK), and never read sandbox memory inside SBXCHECK.
rubric: security
severity: blocking
citations:
  - path: docs/sandbox/architecture.md
    heading: 1. TOCTOU (Time-of-Check to Time-of-Use) Double-Fetch
    quote: >-
      Load the in-sandbox value into a local C++ variable once (using
      Relaxed_Load if concurrent mutation is possible), run SBXCHECK on the
      local variable, and pass that local variable to all downstream operations.
  - path: src/sandbox/README.md
    quote: >-
      Further, it is assumed that an attacker will be able to read memory
      outside of the sandbox, for example through hardware side channels. The
      sandbox then aims to protect the rest of the process from such an
      attacker. As such, any write access leading to a corruption of memory
      outside of the sandbox address space that is not otherwise safeguarded is
      considered a sandbox violation.
  - path: src/sandbox/check.h
    quote: >-
      It's unsafe to access sandbox memory during a SBXCHECK since such an
      access will be inherently racy as we need to assume an attacker can modify
      the value inside the sandbox right before and after the check.
---

**Rule.** Under the V8 sandbox threat model, treat all writable memory inside
the sandbox address space as concurrently attacker-modifiable. The sandbox
protects against out-of-sandbox memory corruption (writes) and control-flow
hijacking; read-only out-of-sandbox access is outside the sandbox attack model.
Whenever in-sandbox data flows into out-of-sandbox writes, trusted metadata or
objects, pointer tables, or execution, avoid double-fetching untrusted state
across check-and-use boundaries:

1. **Load in-sandbox fields once when they cross the sandbox boundary**:
   When scalar fields, lengths, capacities, offsets, bitfields, slot entries,
   or `Map` / `InstanceType` values read from in-sandbox `HeapObject`s (or
   in-sandbox `ArrayBuffer` / Wasm backing stores) flow into out-of-sandbox
   sizing, allocations, writes (including copies into out-of-sandbox buffers),
   indexing into trusted objects or pointer-bearing out-of-sandbox structures,
   or execution (or compiler broker queries like `MapRef::Is*Map()` vs. live
   `*map.object()`), load the value once into a local variable (using
   `Relaxed_Load` where concurrent mutation is possible) and reuse that local
   across the check and use.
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
   out-of-sandbox writes, trusted state, or execution instead of assuming the
   caller's check still holds.
3. **Never read in-sandbox memory inside `SBXCHECK*`**: Load untrusted
   in-sandbox values into local variables before evaluating `SBXCHECK`,
   `SBXCHECK_EQ`, `SBXCHECK_BOUNDS`, or any other `SBXCHECK_*` macro, and avoid
   calling helpers inside `SBXCHECK*` whose implementation (including debug
   `DCHECK`s) reads in-sandbox memory.
4. **Scope**:
   - Do not flag read-only out-of-sandbox issues, which are not part of the V8
     sandbox attack model. In particular, do not flag double-fetches of
     in-sandbox `String` length, flatness, or one-byte/two-byte encoding (for
     example, checking `length()` or `String::IsOneByteRepresentationUnderneath`
     and later calling `GetFlatContent()`, `ExternalString::GetChars()`, or
     `String::WriteToFlat()`) when concurrent mutation can at most cause an
     out-of-bounds read from an `ExternalString` character buffer, an encoding
     mismatch read (such as reading 2x bytes from an `ExternalOneByteString`),
     or a read-only `nullptr` (+ offset) dereference (for example, `NON_FLAT`
     returning `nullptr` as a read source) while all writes stay in-sandbox or
     within an already bounds-checked / consistently-sized buffer. Do not
     recommend adding `SBXCHECK*` solely to guard such read-only accesses.
   - Do not flag benign TOCTOUs where a second read cannot affect out-of-sandbox
     writes, trusted state, or execution (for example, purely in-sandbox
     reads/writes, harmless behavioral differences under corruption, or code
     that re-validates the second read with `SBXCHECK*`).
   - Do not flag repeated reads of immutable `ReadOnlySpace` objects, fields of
     an already-loaded out-of-sandbox `TrustedObject` (such as `BytecodeArray`,
     `RegExpData`, or `WasmTrustedInstanceData` after its handle was fetched
     once), or C++ stack / Zone / broker-cached values.
   - Only flag double-fetches of untrusted in-sandbox memory where concurrent
     mutation between reads can cause out-of-sandbox memory corruption (writes),
     out-of-bounds reads of trusted objects, pointers, or metadata that lead to
     out-of-sandbox writes or control-flow corruption, mismatched
     trusted/external state that compromises out-of-sandbox write or
     control-flow safety, control-flow corruption, or a `DisallowSandboxAccess`
     fault inside an existing `SBXCHECK*`.

**Why.** Under the V8 sandbox attacker model, an attacker can arbitrarily and
concurrently modify any writable memory inside the sandbox address space from
another thread, and is assumed to already be able to read memory outside the
sandbox (for example, through hardware side channels). The sandbox therefore
protects against out-of-sandbox memory corruption (writes) and control-flow
hijacking, not read-only out-of-sandbox accesses such as out-of-bounds reads
from `ExternalString` buffers. Reading a field, length, map, handle, or pointer
from an in-sandbox object more than once creates a Time-of-Check to Time-of-Use
(TOCTOU) double-fetch race: when that data feeds out-of-sandbox writes, trusted
objects/metadata, or execution, a concurrent write between the check and the use
can bypass bounds or type validation, cause out-of-sandbox memory corruption, or
leave dependent trusted/external resources out of sync (such as a `JSRegExp`'s
`RegExpData` or a `JSArrayBuffer`'s `ArrayBufferExtension` and `BackingStore`).
Reading in-sandbox memory inside `SBXCHECK*` also triggers a hardware fault
under `DisallowSandboxAccess` in debug builds with sandbox hardware support
(PKU).

## Examples

Bad:

```cpp
// 1. Double-fetching in-sandbox lengths across sizing an out-of-sandbox buffer
//    and copying into it (causes an out-of-sandbox OOB write):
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

// 5. Out-of-scope (read-only): copying into an in-sandbox SeqString sized from
//    already-captured lengths. Re-reading subject's encoding/flatness via
//    GetFlatContent() can only cause a read-only OOB read from an
//    ExternalString (or a read-only nullptr dereference if mutated to
//    non-flat), which is outside the sandbox attack model and needs no
//    SBXCHECK:
const bool is_one_byte = String::IsOneByteRepresentationUnderneath(*subject);
if (is_one_byte) {
  DirectHandle<SeqOneByteString> out =
      isolate->factory()->NewRawOneByteString(total_len).ToHandleChecked();
  DisallowGarbageCollection no_gc;
  String::FlatContent flat = subject->GetFlatContent(no_gc);
  DCHECK(flat.IsFlat());
  DCHECK(flat.IsOneByte());
  DCHECK_LE(slice_end, flat.length());
  CopyChars(out->GetChars(no_gc), flat.ToOneByteVector().begin() + from, len);
}
```
