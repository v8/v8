"""Repository rule for exposing the bundled LLVM toolchain to Bazel."""

_PLACEHOLDER_DOC = (
    " Supported placeholders: {WORKSPACE_ROOT}, {CLANG_VERSION}, " +
    "{MACOS_SDK_ROOT}, {FALSE_BIN}, and (when container_image_file is set) " +
    "{CONTAINER_IMAGE}."
)

def _resolve_workspace_path(workspace_root, rel_path):
    components = rel_path.split("/")
    if (
        not rel_path or
        rel_path.startswith("/") or
        ".." in components or
        "." in components or
        "" in components
    ):
        fail("Expected a normalized workspace-relative path, got %r" % rel_path)

    # Traverse component by component because get_child handles one segment.
    path = workspace_root
    for component in components:
        path = path.get_child(component)
    return path

def _read_container_image(ctx, workspace_root, rel_path):
    # Coupled to the `container_image = "..."` assignment in Chromium's
    # DEPS-rolled Siso config (e.g. google.star); fails loudly if refactored.
    # ctx.read() automatically watches the file so digest bumps refetch.
    path = _resolve_workspace_path(workspace_root, rel_path)
    matches = []
    for line in ctx.read(path).splitlines():
        key, sep, value = line.partition("=")
        if not sep or key.strip() != "container_image":
            continue
        value = value.strip()
        if len(value) >= 2 and value[0] in ('"', "'") and value[-1] == value[0]:
            matches.append(value[1:-1])
    if len(matches) != 1:
        fail("Expected exactly one container_image assignment in %s, found: %s" % (rel_path, matches))
    image = matches[0]
    if (
        not image.startswith("docker://") or
        "@sha256:" not in image or
        '"' in image or
        "'" in image or
        any([c.isspace() for c in image.elems()])
    ):
        fail("Expected a single digest-pinned docker:// container_image in %s, got: %s" % (rel_path, image))
    return image

def _apply_substitutions(content, substitutions, attr_name):
    for placeholder, value in substitutions.items():
        content = content.replace(placeholder, value)

    # Fail loudly on leftover {UPPER_SNAKE} placeholders (e.g. typos or an
    # unset container_image_file).
    for chunk in content.split("{")[1:]:
        token, sep, _ = chunk.partition("}")
        if sep and token and all([c == "_" or ("A" <= c and c <= "Z") for c in token.elems()]):
            if token == "CONTAINER_IMAGE":
                fail("%s contains {CONTAINER_IMAGE} but container_image_file is unset" % attr_name)
            fail("%s contains unreplaced placeholder {%s}" % (attr_name, token))
    return content

def _llvm_toolchain_impl(ctx):
    # Find the workspace root by resolving a label in the main repository
    # This assumes the main repo is "@" or the default.
    workspace_root = ctx.path(Label("@//:BUILD.bazel")).dirname

    # Construct the path to the LLVM build directory within the workspace
    # ctx.attr.path should be relative to the workspace root,
    # e.g. "third_party/llvm-build/Release+Asserts"
    llvm_path = _resolve_workspace_path(workspace_root, ctx.attr.path)

    # Symlink top-level directories and files
    items = ["bin", "lib", "include", "share"]
    for item in items:
        # Check if the item exists before symlinking to avoid errors
        src_path = llvm_path.get_child(item)
        if src_path.exists:
            ctx.symlink(src_path, item)

    # Optional extra workspace directories (e.g. sysroot and libc++ headers)
    # exposed inside the repository so remote execution can address them via
    # execroot-relative paths and include them in toolchain filegroups.
    reserved_names = items + [
        "BUILD",
        "BUILD.bazel",
        "MODULE.bazel",
        "REPO.bazel",
        "WORKSPACE",
        "WORKSPACE.bazel",
        "cc_toolchain_config.bzl",
    ]
    for link_name, rel_path in ctx.attr.extra_symlinks.items():
        if not link_name or "/" in link_name or link_name in (".", "..") or link_name in reserved_names:
            fail("extra_symlinks key %r is invalid or collides with a reserved repository entry" % link_name)
        src_path = _resolve_workspace_path(workspace_root, rel_path)
        if not src_path.exists:
            fail("extra_symlinks target %r (%s) does not exist" % (link_name, src_path))
        ctx.symlink(src_path, link_name)

    # Detect Clang resource version directory (e.g. "24") under lib/clang/.
    clang_version = "24"
    clang_lib_dir = llvm_path.get_child("lib").get_child("clang")
    if clang_lib_dir.exists:
        versions = [
            entry.basename
            for entry in clang_lib_dir.readdir()
            if entry.basename.isdigit() and entry.get_child("include").exists
        ]
        if versions:
            clang_version = sorted(versions, key = int)[-1]

    # On macOS, use the hermetic SDK from build/mac_files if present, otherwise
    # fall back to the active system SDK via xcrun.
    macos_sdk_root = ""
    is_macos = ctx.os.name.lower().startswith("mac")
    if is_macos:
        hermetic_sdk = (
            workspace_root
                .get_child("build")
                .get_child("mac_files")
                .get_child("xcode_binaries")
                .get_child("Contents")
                .get_child("Developer")
                .get_child("Platforms")
                .get_child("MacOSX.platform")
                .get_child("Developer")
                .get_child("SDKs")
                .get_child("MacOSX.sdk")
        )
        ctx.watch(hermetic_sdk)
        if hermetic_sdk.exists:
            macos_sdk_root = str(hermetic_sdk)
        else:
            res = ctx.execute(["xcrun", "--sdk", "macosx", "--show-sdk-path"])
            if res.return_code != 0:
                fail("Failed to find macOS SDK via xcrun --sdk macosx --show-sdk-path: " + res.stderr)
            macos_sdk_root = res.stdout.strip()

    false_bin = "/usr/bin/false" if is_macos else "/bin/false"

    substitutions = {
        "{CLANG_VERSION}": clang_version,
        "{FALSE_BIN}": false_bin,
        "{MACOS_SDK_ROOT}": macos_sdk_root,
        "{WORKSPACE_ROOT}": str(workspace_root),
    }
    if ctx.attr.container_image_file:
        substitutions["{CONTAINER_IMAGE}"] = _read_container_image(
            ctx,
            workspace_root,
            ctx.attr.container_image_file,
        )

    # Create the config and BUILD files
    ctx.file(
        "cc_toolchain_config.bzl",
        _apply_substitutions(ctx.attr.config_file_content, substitutions, "config_file_content"),
    )
    ctx.file(
        "BUILD.bazel",
        _apply_substitutions(ctx.attr.build_file_content, substitutions, "build_file_content"),
    )

llvm_toolchain_repository = repository_rule(
    implementation = _llvm_toolchain_impl,
    attrs = {
        "path": attr.string(
            mandatory = True,
            doc = "Path to the LLVM install directory relative to workspace root",
        ),
        "extra_symlinks": attr.string_dict(
            default = {},
            doc = "Extra repo-relative symlink names mapped to workspace-relative paths",
        ),
        "container_image_file": attr.string(
            default = "",
            doc = "Optional workspace-relative Starlark file defining container_image for {CONTAINER_IMAGE}",
        ),
        "build_file_content": attr.string(
            mandatory = True,
            doc = "Content of the BUILD file." + _PLACEHOLDER_DOC,
        ),
        "config_file_content": attr.string(
            mandatory = True,
            doc = "Content of the cc_toolchain_config.bzl file." + _PLACEHOLDER_DOC,
        ),
    },
    local = True,
    configure = True,  # Indicates this rule depends on system configuration/files
)
