"""SCons site tool: record build provenance in build_manifest.json.

SCons builds artifacts; this tool records what was built, from which commit and
which key state, so a shipped DLL can be related back to the source that
produced it. It writes only inside the addon bin directory (the shared library
output directory) and never touches another project - deployment lives in
tools/sync_artifacts.py and is driven by the pipeline.

Usage (from SConstruct, after the naming constants and BUILD_START_TIME exist):

    env.Tool("build_manifest")
    env.RegisterBuildManifest(
        output_dir=output_dir,
        target_name=target_name,
        addon_binary_stem=ADDON_BINARY_STEM,
        addon_binary_name=ADDON_BINARY_NAME,
        addon_debug_suffix=ADDON_BINARY_DEBUG_SUFFIX,
        gen_header_file=gen_header_file,
        build_start_time=BUILD_START_TIME,
        skip=_non_build,
    )
"""
import atexit
import datetime
import hashlib
import json
import os
import re
import subprocess

import SCons.Script

# Legacy long-form binary names from the pre-dsgd naming scheme.
_LEGACY_PREFIXES = ("directstorage_accelerator.windows.", "libdirectstorage_accelerator.")

_KEY_ID_RE = re.compile(r'DSPKG_KEY_ID_TAG\s+"dspkg-key-id=([0-9a-fA-F]{16})"')
_KEY_TAG_RE = re.compile(rb"dspkg-key-id=([0-9a-fA-F]{16}|none)")
_BUILD_INFO_TAG_RE = re.compile(
    rb"dsgd-build-info=ver=([^;\x00]+);rev=(\d+);commit=([0-9a-fA-F]+|unknown);source=([0-9a-fA-F]+|none);dirty=([01])"
)
_PLUGIN_VERSION_RE = re.compile(r'^version\s*=\s*"([^"]+)"', re.MULTILINE)

# Paths whose content can reach a compiled binary. A source snapshot id covers
# only these, so editing a GDScript file (which never enters a DLL) cannot make a
# debug and a release binary look like builds of different source.
_BINARY_SOURCE_PATHS = (
    "src",
    "SConstruct",
    "site_scons",
    "thirdparty/gdeflate",
    "thirdparty/libdeflate",
    "thirdparty/zstd",
    "thirdparty/monocypher",
    "project/addons/directstorage_accelerator/directstorage_accelerator.gdextension",
)

_STATE = {}


def exists(env):
    return True


def generate(env):
    env.AddMethod(register, "RegisterBuildManifest")
    env.AddMethod(generate_build_provenance, "GenerateBuildProvenance")


def register(
    env,
    output_dir,
    target_name,
    addon_binary_stem,
    addon_binary_name,
    addon_debug_suffix,
    gen_header_file,
    build_start_time,
    skip,
):
    """Capture the build context and install the atexit writer."""
    if skip:
        return
    _STATE.update(
        env=env,
        output_dir=output_dir,
        target_name=target_name,
        addon_binary_stem=addon_binary_stem,
        addon_binary_name=addon_binary_name,
        addon_debug_suffix=addon_debug_suffix,
        gen_header_file=gen_header_file,
        build_start_time=build_start_time,
    )
    if not _STATE.get("registered"):
        atexit.register(_write)
        _STATE["registered"] = True


def _sha256_file(path):
    """Content hash of one binary, or None when it cannot be read."""
    try:
        digest = hashlib.sha256()
        with open(path, "rb") as f:
            for chunk in iter(lambda: f.read(1024 * 1024), b""):
                digest.update(chunk)
        return digest.hexdigest()
    except Exception:
        return None


def _binary_source_state():
    """Return (source id, binary sources clean), or None on git failure.

    HEAD alone is not enough: a dirty tree compiles uncommitted code, and two
    different dirty trees at the same commit must not compare equal. The diff is
    restricted to paths that can reach a binary so a script-only edit does not
    invalidate an otherwise matching pair. Untracked files contribute their path,
    not their content (their content is not in `git diff`), which still notices a
    file appearing or disappearing.

    The clean flag answers a different question from the id: whether the binary
    can be reproduced from its recorded commit. It is true only when both git
    outputs for the binary-forming paths are empty. Consumers that gate official
    results on a clean, published source snapshot should use this flag rather
    than the repo-wide `dirty` status, which also trips on GDScript and docs.
    """
    try:
        def _git(*args):
            return subprocess.check_output(
                ["git", *args],
                encoding="utf-8",
                errors="replace",
                stderr=subprocess.DEVNULL,
            )

        head = _git("rev-parse", "HEAD").strip()
        diff_out = _git("diff", "HEAD", "--binary", "--", *_BINARY_SOURCE_PATHS)
        status_out = _git("status", "--porcelain", "--untracked-files=all", "--", *_BINARY_SOURCE_PATHS)
        payload = head + "\n" + diff_out + status_out
        source_id = hashlib.sha256(payload.encode("utf-8", "replace")).hexdigest()[:16]
        clean = not diff_out.strip() and not status_out.strip()
        return source_id, clean
    except Exception:
        return None


def _read_extension_version(plugin_cfg_path="project/addons/directstorage_accelerator/plugin.cfg"):
    """Read the extension version string from plugin.cfg, falling back to 0.0.0."""
    try:
        with open(plugin_cfg_path, "r", encoding="utf-8") as f:
            match = _PLUGIN_VERSION_RE.search(f.read())
            if match:
                return match.group(1).strip()
    except Exception:
        pass
    return "0.0.0"


def _parse_version_tuple(version_str):
    """Return (major, minor, patch) integers from a semver-like string."""
    parts = re.findall(r"\d+", version_str or "")
    nums = [min(int(p), 65535) for p in parts[:3]]
    while len(nums) < 3:
        nums.append(0)
    return tuple(nums)


def _collect_git_provenance():
    """Collect commit hash, monotonic rev count, timestamp, dirty flag, and source_id."""
    commit_hash = "unknown"
    commit_short = "unknown"
    commit_msg = ""
    commit_date = ""
    commit_unix = 0
    commit_count = 0
    is_dirty = False

    try:
        commit_hash = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True, stderr=subprocess.DEVNULL).strip()
        commit_short = commit_hash[:7]
        commit_msg = subprocess.check_output(["git", "log", "-1", "--pretty=%s"], text=True, stderr=subprocess.DEVNULL).strip()
        commit_date = subprocess.check_output(["git", "log", "-1", "--pretty=%cI"], text=True, stderr=subprocess.DEVNULL).strip()
        commit_unix_str = subprocess.check_output(["git", "log", "-1", "--pretty=%ct"], text=True, stderr=subprocess.DEVNULL).strip()
        commit_unix = int(commit_unix_str) if commit_unix_str.isdigit() else 0
        count_str = subprocess.check_output(["git", "rev-list", "--count", "HEAD"], text=True, stderr=subprocess.DEVNULL).strip()
        commit_count = int(count_str) if count_str.isdigit() else 0
        status_out = subprocess.check_output(["git", "status", "--porcelain"], text=True, stderr=subprocess.DEVNULL).strip()
        is_dirty = len(status_out) > 0
    except Exception:
        pass

    source_state = _binary_source_state()
    return {
        "version": _read_extension_version(),
        "commit": commit_hash,
        "short_commit": commit_short,
        "commit_count": commit_count,
        "message": commit_msg,
        "date": commit_date,
        "commit_unix": commit_unix,
        "dirty": is_dirty,
        "source_id": source_state[0] if source_state else None,
        "binary_sources_clean": source_state[1] if source_state else None,
    }


def _write_if_changed(path, content):
    """Write UTF-8 LF text only when content differs, preserving mtime for SCons cache."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if os.path.isfile(path):
        try:
            with open(path, "r", encoding="utf-8") as f:
                if f.read().replace("\r\n", "\n") == content:
                    return
        except Exception:
            pass
    tmp_path = path + ".tmp"
    try:
        with open(tmp_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(content)
        os.replace(tmp_path, path)
    finally:
        if os.path.exists(tmp_path):
            try:
                os.remove(tmp_path)
            except Exception:
                pass


def generate_build_provenance(
    env,
    cpp_path="src/gen/ds_build_info.gen.cpp",
    rc_path="src/gen/ds_version.gen.rc",
    target_name="dsgd_64.dll",
    addon_binary_stem="dsgd",
):
    """Generate C++ and optional Windows .rc provenance files from git/version state."""
    prov = _collect_git_provenance()
    _STATE["provenance"] = prov

    ver = prov["version"]
    rev = prov["commit_count"]
    short_commit = prov["short_commit"]
    source_id = prov["source_id"] or "none"
    dirty_flag = 1 if prov["dirty"] else 0
    tag = f"dsgd-build-info=ver={ver};rev={rev};commit={short_commit};source={source_id};dirty={dirty_flag}"

    cpp_content = (
        "// Auto-generated by site_scons/site_tools/build_manifest.py. DO NOT EDIT.\n"
        '#include "core/ds_build_provenance.h"\n\n'
        "namespace godot {\n\n"
        "const char *ds_get_build_info_tag() {\n"
        f'\treturn "{tag}";\n'
        "}\n\n"
        "} // namespace godot\n"
    )
    _write_if_changed(cpp_path, cpp_content)

    generated = {"cpp": cpp_path, "rc": None, "provenance": prov}
    if env.get("platform") == "windows" and "msvc" in env.get("TOOLS", []):
        major, minor, patch = _parse_version_tuple(ver)
        rev_clamped = min(max(int(rev), 0), 65535)
        dirty_suffix = ".dirty" if dirty_flag else ""
        product_ver = f"{ver}+{rev}.{short_commit}.{source_id}{dirty_suffix}"
        file_ver_str = f"{major}.{minor}.{patch}.{rev}"
        rc_content = (
            "// Auto-generated by site_scons/site_tools/build_manifest.py. DO NOT EDIT.\n"
            "#include <winres.h>\n\n"
            "VS_VERSION_INFO VERSIONINFO\n"
            f" FILEVERSION {major},{minor},{patch},{rev_clamped}\n"
            f" PRODUCTVERSION {major},{minor},{patch},{rev_clamped}\n"
            " FILEFLAGSMASK 0x3fL\n"
            " FILEFLAGS 0x0L\n"
            " FILEOS 0x40004L\n"
            " FILETYPE 0x2L\n"
            " FILESUBTYPE 0x0L\n"
            "BEGIN\n"
            '    BLOCK "StringFileInfo"\n'
            "    BEGIN\n"
            '        BLOCK "040904b0"\n'
            "        BEGIN\n"
            '            VALUE "FileDescription", "dsgd - Unofficial DirectStorage binding for Godot\\0"\n'
            f'            VALUE "FileVersion", "{file_ver_str}\\0"\n'
            f'            VALUE "InternalName", "{addon_binary_stem}\\0"\n'
            f'            VALUE "OriginalFilename", "{target_name}\\0"\n'
            '            VALUE "ProductName", "DirectStorage Accelerator (dsgd)\\0"\n'
            f'            VALUE "ProductVersion", "{product_ver}\\0"\n'
            "        END\n"
            "    END\n"
            '    BLOCK "VarFileInfo"\n'
            "    BEGIN\n"
            '        VALUE "Translation", 0x409, 1200\n'
            "    END\n"
            "END\n"
        )
        _write_if_changed(rc_path, rc_content)
        generated["rc"] = rc_path

    return generated


def _binary_source_id():
    """Backward-compatible source id only, or None on git failure."""
    state = _binary_source_state()
    return state[0] if state else None


def _write():
    state = _STATE
    if not state:
        return

    env = state["env"]
    output_dir = state["output_dir"]
    target_name = state["target_name"]
    addon_binary_stem = state["addon_binary_stem"]
    addon_binary_name = state["addon_binary_name"]
    addon_debug_suffix = state["addon_debug_suffix"]
    gen_header_file = state["gen_header_file"]
    build_start_time = state["build_start_time"]

    build_finish_time = datetime.datetime.now().astimezone()
    duration_seconds = round((build_finish_time - build_start_time).total_seconds(), 3)
    manifest_path = os.path.join(output_dir, "build_manifest.json")
    failures = SCons.Script.GetBuildFailures()

    prov = state.get("provenance") or _collect_git_provenance()
    ext_version = prov["version"]
    commit_hash = prov["commit"]
    commit_short = prov["short_commit"]
    commit_count = prov["commit_count"]
    commit_msg = prov["message"]
    commit_date = prov["date"]
    commit_unix = prov["commit_unix"]
    is_dirty = prov["dirty"]
    source_id = prov["source_id"]
    binary_sources_clean = prov["binary_sources_clean"]

    status = "FAILED" if failures else "SUCCESS"

    # Load existing manifest to preserve historical metadata for other targets
    targets_dict = {}
    if os.path.exists(manifest_path):
        try:
            with open(manifest_path, "r", encoding="utf-8") as f:
                old_manifest = json.load(f)
                if isinstance(old_manifest.get("targets"), dict):
                    targets_dict = old_manifest["targets"]
        except Exception:
            pass

    # Standard known binary targets: flat 2-binary model on Windows,
    # derived from the ADDON_BINARY_* naming constants. Both Windows arch
    # families are preserved so an x64 build never erases the arm64 provenance
    # (and vice versa) when both share one addon bin directory.
    known_targets = {
        addon_binary_name + ".dll": "template_release",
        addon_binary_name + addon_debug_suffix + ".dll": "template_debug",
    }
    if addon_binary_stem == "dsgd":
        for arch_suffix in ("_64", "_arm64"):
            stem = addon_binary_stem + arch_suffix
            known_targets[stem + ".dll"] = "template_release"
            known_targets[stem + addon_debug_suffix + ".dll"] = "template_debug"
    for kt_name, kt_type in known_targets.items():
        if kt_name not in targets_dict:
            targets_dict[kt_name] = {"target_type": kt_type}

    # Prune legacy long-form binary entries from the pre-dsgd naming scheme.
    for legacy_name in list(targets_dict.keys()):
        if legacy_name.startswith(_LEGACY_PREFIXES):
            targets_dict.pop(legacy_name, None)

    # Discover any additional compiled shared library binaries in output_dir
    if os.path.exists(output_dir):
        for fname in os.listdir(output_dir):
            if (fname.startswith(addon_binary_stem) or fname.startswith("lib" + addon_binary_stem)) and (
                fname.endswith(".dll") or fname.endswith(".so") or fname.endswith(".dylib")
            ):
                if fname not in targets_dict:
                    targets_dict[fname] = {}

    # Inspect all tracked targets on disk for existence, size, and last modification timestamp
    for fname, entry in list(targets_dict.items()):
        fpath = os.path.join(output_dir, fname)
        if os.path.isfile(fpath):
            try:
                st = os.stat(fpath)
                mtime_dt = datetime.datetime.fromtimestamp(st.st_mtime, tz=datetime.timezone.utc).astimezone()
                entry["exists"] = True
                entry["size_bytes"] = st.st_size
                entry["last_modified"] = mtime_dt.isoformat()
                entry["sha256"] = _sha256_file(fpath)
            except Exception:
                entry["exists"] = True
        else:
            entry["exists"] = False
            entry.pop("size_bytes", None)
            entry.pop("sha256", None)

    # Update metadata specifically for the target compiled in the current SCons run
    # NOTE: target_type intentionally omits the .dev suffix - flat dsgd_64
    # naming is identical for dev and non-dev builds.
    curr_target_type = env.get("target", "unknown")

    curr_entry = targets_dict.setdefault(target_name, {})
    curr_entry["target_type"] = curr_target_type
    curr_entry["is_dev_build"] = bool(env.get("dev_build", False))
    curr_entry.pop("aliased_from", None)
    curr_fpath = os.path.join(output_dir, target_name)
    if os.path.isfile(curr_fpath):
        try:
            st = os.stat(curr_fpath)
            mtime_dt = datetime.datetime.fromtimestamp(st.st_mtime, tz=datetime.timezone.utc).astimezone()
            curr_entry["exists"] = True
            curr_entry["size_bytes"] = st.st_size
            curr_entry["last_modified"] = mtime_dt.isoformat()
        except Exception:
            curr_entry["exists"] = True
    else:
        curr_entry["exists"] = False

    curr_entry["last_build_status"] = status
    curr_entry["version"] = ext_version
    curr_entry["commit"] = commit_hash
    curr_entry["last_commit"] = commit_short
    curr_entry["commit_count"] = commit_count
    curr_entry["commit_date"] = commit_date
    curr_entry["commit_unix"] = commit_unix
    curr_entry["last_built_at"] = build_finish_time.isoformat()
    # Unix form exists so a runtime reader never has to parse an ISO string whose
    # time zone belongs to a different machine.
    curr_entry["last_built_unix"] = int(build_finish_time.timestamp())
    curr_entry["last_dirty"] = is_dirty
    if source_id is not None:
        curr_entry["source_id"] = source_id
        curr_entry["binary_sources_clean"] = binary_sources_clean
    curr_entry["last_build_duration_seconds"] = duration_seconds

    # Per-target "built in this run" test instead of the run-global status: a
    # multi-target run in which another target fails must still record the key_id
    # of the target that DID compile, otherwise its freshly written DLL is audited
    # against a stale key and the run fails on a false mismatch.
    built_this_run = (
        os.path.isfile(curr_fpath)
        and os.path.getmtime(curr_fpath) >= (build_start_time.timestamp() - 2.0)
    )
    if built_this_run:
        is_enc = False
        key_id_hex = None
        if os.path.isfile(gen_header_file):
            try:
                with open(gen_header_file, "r", encoding="utf-8") as f:
                    txt = f.read()
                    if "DSPKG_ENCRYPTION_ENABLED 1" in txt:
                        match = _KEY_ID_RE.search(txt)
                        if match:
                            is_enc = True
                            key_id_hex = match.group(1).lower()
            except Exception:
                pass
        curr_entry["encryption"] = {
            "enabled": is_enc,
            "key_id": key_id_hex,
            # Provenance: where this binary's key came from. "baked" means the key
            # was compiled in by a source build; "none" means no key is in the DLL.
            "key_source": "baked" if is_enc else "none",
        }
    elif os.path.isfile(curr_fpath):
        # Target was up-to-date (not rebuilt this run): reconcile encryption metadata
        # directly from the binary's embedded tag so stale manifest entries cannot persist.
        try:
            with open(curr_fpath, "rb") as f:
                bin_data = f.read()
            match = _KEY_TAG_RE.search(bin_data)
            if match:
                tag = match.group(1).decode("ascii").lower()
                curr_entry["encryption"] = {
                    "enabled": tag != "none",
                    "key_id": tag if tag != "none" else None,
                    "key_source": "none" if tag == "none" else "baked",
                }
            # Also reconcile embedded build-info tag so an up-to-date binary's
            # recorded commit/rev/source_id reflects what is actually in the DLL.
            info_match = _BUILD_INFO_TAG_RE.search(bin_data)
            if info_match:
                curr_entry["version"] = info_match.group(1).decode("ascii", "replace")
                curr_entry["commit_count"] = int(info_match.group(2).decode("ascii"))
                curr_entry["last_commit"] = info_match.group(3).decode("ascii", "replace")
                tag_source = info_match.group(4).decode("ascii", "replace")
                if tag_source != "none":
                    curr_entry["source_id"] = tag_source
                curr_entry["last_dirty"] = info_match.group(5) == b"1"
        except Exception:
            pass
    else:
        curr_entry.pop("encryption", None)

    manifest_data = {
        "status": status,
        "last_built_target": target_name,
        "timestamps": {
            "started_at": build_start_time.isoformat(),
            "finished_at": build_finish_time.isoformat(),
            "duration_seconds": duration_seconds,
        },
        "target": target_name,
        "platform": env.get("platform", "unknown"),
        "arch": env.get("arch", "unknown"),
        "git": {
            "version": ext_version,
            "commit": commit_hash,
            "short_commit": commit_short,
            "commit_count": commit_count,
            "message": commit_msg,
            "date": commit_date,
            "commit_unix": commit_unix,
            "dirty": is_dirty,
        },
        "targets": targets_dict,
    }
    if failures:
        manifest_data["failures_count"] = len(failures)

    try:
        os.makedirs(os.path.dirname(manifest_path), exist_ok=True)
        with open(manifest_path, "w", encoding="utf-8") as f:
            json.dump(manifest_data, f, indent=2)
        print(f"[SCons] Updated build manifest ({status}): {manifest_path}")
    except Exception as exc:
        print(f"[SCons] Failed to write build manifest: {exc}")
