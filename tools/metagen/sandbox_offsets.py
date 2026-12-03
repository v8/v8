# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Generate SandboxTesting instance-type and field-offset tables.

Consumes the solved InstanceTypeTree and C++ ClassLayouts harvested by metagen
and emits `sandbox-field-offsets.cc` covering every in-sandbox HeapObject
subclass (everything outside the TrustedObject subtree) and all of its C++
fields (including inherited fields and flexible-array tails).
"""

from __future__ import annotations

from metagen.instance_types import InstanceTypeTree, capify_with_underscores
from metagen.layout_ir import ClassLayout

# String instance types use V8_IT_FLAG_BITS(7) rather than sequential
# metagen-assigned values, so InstanceTypeTree only holds the abstract String
# root. Map each concrete string InstanceType (matching STRING_TYPE_LIST in
# src/objects/objects-definitions.h) to the C++ class defining its layout.
_STRING_INSTANCE_TYPES: tuple[tuple[str, str], ...] = (
    ("CONS_ONE_BYTE_STRING_TYPE", "ConsString"),
    ("CONS_TWO_BYTE_STRING_TYPE", "ConsString"),
    ("EXTERNAL_INTERNALIZED_ONE_BYTE_STRING_TYPE", "ExternalOneByteString"),
    ("EXTERNAL_INTERNALIZED_TWO_BYTE_STRING_TYPE", "ExternalTwoByteString"),
    ("EXTERNAL_ONE_BYTE_STRING_TYPE", "ExternalOneByteString"),
    ("EXTERNAL_TWO_BYTE_STRING_TYPE", "ExternalTwoByteString"),
    ("INTERNALIZED_ONE_BYTE_STRING_TYPE", "SeqOneByteString"),
    ("INTERNALIZED_TWO_BYTE_STRING_TYPE", "SeqTwoByteString"),
    ("SEQ_ONE_BYTE_STRING_TYPE", "SeqOneByteString"),
    ("SEQ_TWO_BYTE_STRING_TYPE", "SeqTwoByteString"),
    ("SHARED_SEQ_ONE_BYTE_STRING_TYPE", "SeqOneByteString"),
    ("SHARED_SEQ_TWO_BYTE_STRING_TYPE", "SeqTwoByteString"),
    ("SLICED_ONE_BYTE_STRING_TYPE", "SlicedString"),
    ("SLICED_TWO_BYTE_STRING_TYPE", "SlicedString"),
    ("THIN_ONE_BYTE_STRING_TYPE", "ThinString"),
    ("THIN_TWO_BYTE_STRING_TYPE", "ThinString"),
    ("UNCACHED_EXTERNAL_INTERNALIZED_ONE_BYTE_STRING_TYPE",
     "UncachedExternalString"),
    ("UNCACHED_EXTERNAL_INTERNALIZED_TWO_BYTE_STRING_TYPE",
     "UncachedExternalString"),
    ("UNCACHED_EXTERNAL_ONE_BYTE_STRING_TYPE", "UncachedExternalString"),
    ("UNCACHED_EXTERNAL_TWO_BYTE_STRING_TYPE", "UncachedExternalString"),
)

# Official InstanceType enum aliases defined in src/objects/instance-type.h,
# mapped to the canonical InstanceType they alias.
_INSTANCE_TYPE_ALIASES: tuple[tuple[str, str], ...] = (
    ("BIGINT_TYPE", "BIG_INT_BASE_TYPE"),
    ("DEPENDENT_CODE_TYPE", "WEAK_ARRAY_LIST_TYPE"),
    ("JS_FUNCTION_TYPE", "JS_FUNCTION_WITH_PROTOTYPE_TYPE"),
)

_TRUSTED_ROOT = "TrustedObject"
_JS_API_OBJECT_TYPE = "JS_API_OBJECT_TYPE"
_JS_LAST_DUMMY_API_OBJECT_TYPE = "JS_LAST_DUMMY_API_OBJECT_TYPE"


def _unqualify(cpp_name: str) -> str:
  """Strip the leading `v8::internal::` namespace qualifier from a C++ name."""
  prefix = "v8::internal::"
  if not cpp_name.startswith(prefix):
    raise ValueError(
        f"expected v8::internal::-qualified name, got {cpp_name!r}")
  return cpp_name[len(prefix):]


def _annotation_arg(annotations, name: str) -> str | None:
  """Return the argument of the first annotation matching `name`, or None."""
  for ann in annotations:
    if ann.name == name:
      return ann.arg
  return None


def _field_name(cpp_name: str, annotations) -> str:
  """Derive the canonical JS-facing field name from a C++ member and its
  annotations (honoring `V8_TQ_NAME`, otherwise stripping trailing `_`)."""
  override = _annotation_arg(annotations, "V8_TQ_NAME")
  if override is not None:
    return override
  name = cpp_name.rstrip("_")
  if not name:
    raise ValueError(f"C++ member {cpp_name!r} maps to an empty field name")
  return name


def _is_trusted(cls_name: str, layouts_by_name: dict[str, ClassLayout]) -> bool:
  """Return True if `cls_name` is `TrustedObject` or inherits from it."""
  cur: str | None = cls_name
  while cur is not None:
    if cur == _TRUSTED_ROOT:
      return True
    base = layouts_by_name[cur].base_cpp_name
    cur = _unqualify(base) if base is not None else None
  return False


def _collect_fields(
    cls_name: str,
    layouts_by_name: dict[str, ClassLayout],
) -> tuple[tuple[str, int], ...]:
  """Collect all sorted `(field_name, byte_offset)` pairs for `cls_name`,
  including inherited fields and flexible-array tails, skipping 0-byte padding."""
  chain: list[str] = []
  cur: str | None = cls_name
  while cur is not None:
    chain.append(cur)
    base = layouts_by_name[cur].base_cpp_name
    cur = _unqualify(base) if base is not None else None
  chain.reverse()

  fields: dict[str, int] = {}
  fields_origin: dict[str, str] = {}
  for anc in chain:
    layout = layouts_by_name[anc]
    for fld in layout.fields:
      # Skip zero-length padding arrays (e.g. `char padding_0_[0]`).
      if fld.size == 0:
        continue
      name = _field_name(fld.cpp_name, fld.annotations)
      if name in fields:
        raise ValueError(f"{cls_name}: duplicate field name {name!r} "
                         f"(declared in {fields_origin[name]} and {anc})")
      fields[name] = fld.offset
      fields_origin[name] = anc
    if layout.tail is not None:
      tail_name = _field_name(layout.tail.cpp_name, layout.tail.annotations)
      if tail_name in fields:
        raise ValueError(f"{cls_name}: duplicate tail field name {tail_name!r} "
                         f"(declared in {fields_origin[tail_name]} and {anc})")
      fields[tail_name] = layout.tail.offset
      fields_origin[tail_name] = anc
  return tuple(sorted(fields.items()))


def _canonical_table_owner(
    cls_name: str,
    layouts_by_name: dict[str, ClassLayout],
    fields_cache: dict[str, tuple[tuple[str, int], ...]],
) -> str:
  """Return the highest ancestor with the exact same field set as `cls_name`,
  used to give deduplicated field tables a readable C++ identifier."""
  target = fields_cache[cls_name]
  owner = cls_name
  cur = layouts_by_name[cls_name].base_cpp_name
  while cur is not None:
    parent = _unqualify(cur)
    if fields_cache.get(parent) == target:
      owner = parent
      cur = layouts_by_name[parent].base_cpp_name
    else:
      break
  return owner


def emit_sandbox_field_offsets(
    tree: InstanceTypeTree | None,
    layouts: list[ClassLayout],
) -> str:
  """Emit the complete `sandbox-field-offsets.cc` translation unit."""
  layouts_by_name = {_unqualify(layout.cpp_name): layout for layout in layouts}

  # Map concrete in-sandbox InstanceType enum names -> layout class name.
  it_to_layout: dict[str, str] = {}

  def walk(node: InstanceTypeTree, parent_layout: str | None) -> None:
    """Recursively map concrete in-sandbox InstanceTypes to their C++ layout
    class, skipping the `TrustedObject` subtree."""
    if node.cls.name == _TRUSTED_ROOT:
      return
    layout_cls = (
        node.cls.name if node.cls.name in layouts_by_name else parent_layout)
    # Classes using V8_IT_FLAG_BITS reserve multiple flag-encoded InstanceType
    # values rather than a single metagen-assigned enum value, so their concrete
    # types aren't represented as individual tree nodes. Only `String` is
    # currently handled (via `_STRING_INSTANCE_TYPES` below); fail loudly if
    # another flag-encoded class is introduced instead of silently omitting it.
    if node.num_own_values > 1 and node.cls.name != "String":
      raise ValueError(
          f"class {node.cls.name} has {node.num_own_values} flag-encoded "
          f"instance types; add explicit mapping in sandbox_offsets.py")
    if node.num_own_values == 1:
      if layout_cls is None:
        raise ValueError(
            f"concrete instance type class {node.cls.name} has no C++ layout "
            f"on itself or any ancestor")
      if _is_trusted(layout_cls, layouts_by_name):
        raise ValueError(
            f"trusted class {node.cls.name} reached outside {_TRUSTED_ROOT} "
            f"subtree")
      it_name = capify_with_underscores(node.cls.name) + "_TYPE"
      it_to_layout[it_name] = layout_cls
    for child in node.children:
      walk(child, layout_cls)

  if tree is not None:
    walk(tree, None)

  # String types (flag-encoded InstanceTypes outside TORQUE_ASSIGNED_*).
  has_strings = "String" in layouts_by_name
  if has_strings:
    for it_name, cls_name in _STRING_INSTANCE_TYPES:
      if cls_name not in layouts_by_name:
        raise ValueError(
            f"string instance type {it_name} references missing layout "
            f"{cls_name}")
      it_to_layout[it_name] = cls_name

  # Collect fields for every needed layout class (and its ancestors for naming).
  fields_cache: dict[str, tuple[tuple[str, int], ...]] = {}

  def ensure_fields(cls_name: str) -> tuple[tuple[str, int], ...]:
    """Memoize `_collect_fields` for `cls_name` and all of its C++ ancestors."""
    if cls_name not in fields_cache:
      fields_cache[cls_name] = _collect_fields(cls_name, layouts_by_name)
      base = layouts_by_name[cls_name].base_cpp_name
      if base is not None:
        ensure_fields(_unqualify(base))
    return fields_cache[cls_name]

  for cls_name in it_to_layout.values():
    ensure_fields(cls_name)

  # Deduplicate identical field tables, naming each table after the highest
  # ancestor that defines that exact field set (breaking ties alphabetically).
  fields_to_table_name: dict[tuple[tuple[str, int], ...], str] = {}
  table_fields: dict[str, tuple[tuple[str, int], ...]] = {}
  it_to_table_name: dict[str, str] = {}

  for it_name in sorted(it_to_layout):
    cls_name = it_to_layout[it_name]
    fields = fields_cache[cls_name]
    if fields not in fields_to_table_name:
      owner = _canonical_table_owner(cls_name, layouts_by_name, fields_cache)
      table_name = f"k{owner}Fields"
      # Reject collisions if two unrelated classes ever happen to share an owner
      # name (should not happen since owner names are unique unqualified C++
      # names).
      if table_name in table_fields:
        raise ValueError(f"duplicate field table name {table_name}")
      fields_to_table_name[fields] = table_name
      table_fields[table_name] = fields
    it_to_table_name[it_name] = fields_to_table_name[fields]

  # Embedder JSApiObject types occupy the dynamic range
  # [FIRST_JS_API_OBJECT_TYPE, LAST_JS_API_OBJECT_TYPE].
  has_js_api_range = _JS_API_OBJECT_TYPE in it_to_table_name
  js_api_table_name: str | None = None
  if has_js_api_range:
    js_api_table_name = it_to_table_name[_JS_API_OBJECT_TYPE]
    if (_JS_LAST_DUMMY_API_OBJECT_TYPE in it_to_table_name and
        it_to_table_name[_JS_LAST_DUMMY_API_OBJECT_TYPE] != js_api_table_name):
      raise ValueError(f"{_JS_LAST_DUMMY_API_OBJECT_TYPE} layout differs from "
                       f"{_JS_API_OBJECT_TYPE}")

  # Build sorted InstanceType name -> enum table, including official aliases
  # whose target type is present in this build configuration.
  instance_type_names: list[str] = list(it_to_layout.keys())
  active_aliases: list[tuple[str, str]] = [
      (alias, target)
      for alias, target in _INSTANCE_TYPE_ALIASES
      if target in it_to_layout
  ]
  for alias, _ in active_aliases:
    instance_type_names.append(alias)
  instance_type_names.sort()
  if len(instance_type_names) != len(set(instance_type_names)):
    raise ValueError("duplicate instance type name in kInstanceTypes")

  def _return_table(name: str) -> str:
    if table_fields[name]:
      return f"base::VectorOf({name})"
    return "base::Vector<const FieldOffsetEntry>{}"

  lines: list[str] = [
      "// This file is automatically generated by tools/metagen/metagen.py.",
      "// Do not edit manually.",
      "",
  ]
  if has_strings:
    lines.append("#include \"src/objects/objects-definitions.h\"")
  lines.extend([
      "#include \"src/sandbox/testing.h\"",
      "",
      "namespace v8::internal {",
      "",
      "#if defined(V8_ENABLE_SANDBOX) && defined(V8_ENABLE_MEMORY_CORRUPTION_API)",
      "",
  ])

  if has_strings:
    lines.extend([
        "#define COUNT_STRING_TYPE(...) +1",
        f"static_assert((0 STRING_TYPE_LIST(COUNT_STRING_TYPE)) == "
        f"{len(_STRING_INSTANCE_TYPES)},",
        "              \"_STRING_INSTANCE_TYPES in "
        "tools/metagen/sandbox_offsets.py \"",
        "              \"is out of sync with STRING_TYPE_LIST\");",
        "#undef COUNT_STRING_TYPE",
        "",
    ])

  if active_aliases:
    for alias, target in active_aliases:
      lines.append(f"static_assert({alias} == {target});")
    lines.append("")

  if instance_type_names or any(table_fields.values()):
    lines.extend([
        "namespace {",
        "",
        "// Enforce strictly ascending alphabetical (std::string_view) order on",
        "// generated tables so SandboxTesting can binary-search them with",
        "// std::lower_bound.",
        "template <typename Entry, size_t N>",
        "constexpr bool IsSortedByName(const Entry (&entries)[N]) {",
        "  for (size_t i = 1; i < N; ++i) {",
        "    if (!(entries[i - 1].name < entries[i].name)) return false;",
        "  }",
        "  return true;",
        "}",
        "",
        "}  // namespace",
        "",
    ])

  lines.extend([
      "base::Vector<const SandboxTesting::InstanceTypeEntry>",
      "SandboxTesting::GetGeneratedInstanceTypes() {",
  ])
  if instance_type_names:
    lines.append("  static constexpr InstanceTypeEntry kInstanceTypes[] = {")
    for name in instance_type_names:
      lines.append(f"      {{\"{name}\", {name}}},")
    lines.extend([
        "  };",
        "  static_assert(IsSortedByName(kInstanceTypes));",
        "  return base::VectorOf(kInstanceTypes);",
    ])
  else:
    lines.append("  return {};")
  lines.extend([
      "}",
      "",
      "std::optional<base::Vector<const SandboxTesting::FieldOffsetEntry>>",
      "SandboxTesting::GetGeneratedFieldOffsets(InstanceType instance_type) {",
  ])

  for table_name in sorted(table_fields):
    entries = table_fields[table_name]
    if not entries:
      continue
    lines.append(f"  static constexpr FieldOffsetEntry {table_name}[] = {{")
    for field_name, offset in entries:
      lines.append(f"      {{\"{field_name}\", {offset}}},")
    lines.append("  };")
    lines.append(f"  static_assert(IsSortedByName({table_name}));")
    lines.append("")

  # Group switch cases by table name for compact, readable output.
  table_to_its: dict[str, list[str]] = {}
  for it_name in sorted(it_to_table_name):
    if has_js_api_range and it_name in (_JS_API_OBJECT_TYPE,
                                        _JS_LAST_DUMMY_API_OBJECT_TYPE):
      continue
    table_to_its.setdefault(it_to_table_name[it_name], []).append(it_name)

  lines.append("  switch (instance_type) {")
  for table_name in sorted(table_to_its):
    for it_name in table_to_its[table_name]:
      lines.append(f"    case {it_name}:")
    lines.append(f"      return {_return_table(table_name)};")
  lines.append("    default:")
  if has_js_api_range:
    assert js_api_table_name is not None
    lines.extend([
        "      if (instance_type >= FIRST_JS_API_OBJECT_TYPE &&",
        "          instance_type <= LAST_JS_API_OBJECT_TYPE) {",
        f"        return {_return_table(js_api_table_name)};",
        "      }",
    ])
  lines.extend([
      "      return std::nullopt;",
      "  }",
      "}",
      "",
      "#endif  // V8_ENABLE_SANDBOX && V8_ENABLE_MEMORY_CORRUPTION_API",
      "",
      "}  // namespace v8::internal",
      "",
  ])
  return "\n".join(lines)
