#!/usr/bin/env python3
"""Batch-build and export self-contained DirectStorage addon snapshots.

Supports three source modes per version entry:
  1. Primary checkout (`.` or path resolving to repo root) - builds in place, never removed.
  2. Existing worktree directory (e.g. `.worktrees/dev-1.0.1`) - builds in place, never removed.
  3. Git ref (branch, tag, commit SHA) - creates a temporary detached worktree,
     bootstraps submodules/SDK/env/godot-cpp from primary, builds, and cleans up.

Output directory resolution order:
  1. --out-dir CLI argument
  2. DSGD_ADDON_VERSIONS_DIR environment variable (or .env)
  3. <repo_root>/build/addon_versions

The output is a local integration snapshot, not a redistributable release
artifact: it may keep installed runtime DLLs and bin/build_manifest.json, but it
strips symbols and installer bookkeeping, verifies shipped binaries are
keyless, and rewrites manifest provenance. Use tools/pack_addon.py for release
ZIPs; a --only-debug snapshot is editor-only and warns at startup.
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
ADDON_REL = Path("project") / "addons" / "directstorage_accelerator"

sys.path.insert(0, str(TOOLS_DIR))
from godot_path import resolve_powershell  # noqa: E402
import pack_addon  # noqa: E402

SNAPSHOT_IGNORE_PATTERNS = (
    "__pycache__",
    "*.pdb",
    "*.ilk",
    "*.exp",
    "*.lib",
    ".versions",
    ".runtime.json",
    ".pending.json",
    ".migration_backup",
    "*.nupkg",
    "*.nuspec",
    "*.old",
    "Thumbs.db",
    ".DS_Store",
    "packages.config",
)

DEBUG_ONLY_SNAPSHOT_WARNING = (
    "[versions] WARNING: --only-debug produces an editor-only snapshot. The .gdextension manifest "
    "still declares the release library (dsgd_64.dll), so a game runtime cannot load this snapshot. "
    "Use the default both target (or --only-release with a debug DLL) to exercise a game runtime, "
    "and use tools/pack_addon.py for redistributable release archives."
)


@dataclasses.dataclass
class VersionSpec:
    label: str
    target: str
    mode: str  # "primary", "existing_worktree", or "git_ref"
    source_dir: Path | None
    git_ref: str | None
    build_target: str = "both"  # "both", "release", or "debug"


@dataclasses.dataclass
class BuildResult:
    label: str
    mode: str
    commit: str
    sha256: str
    status: str  # "built", "cached", "dry-run", "failed"
    detail: str = ""


def _read_dotenv_value(key: str, env_path: Path) -> str:
    if not env_path.is_file():
        return ""
    try:
        for raw_line in env_path.read_text(encoding="utf-8").splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            if k.strip() == key:
                return v.strip().strip('"').strip("'")
    except OSError:
        return ""
    return ""


def _resolve_config_path(cli_value: str, env_key: str, default_path: Path | None) -> Path | None:
    raw = cli_value.strip() or os.environ.get(env_key, "").strip() or _read_dotenv_value(env_key, REPO_ROOT / ".env")
    if not raw:
        return default_path
    p = Path(raw).expanduser()
    if not p.is_absolute():
        p = (REPO_ROOT / p).resolve()
    return p


def _sanitize_label(raw: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "-", raw.strip()).strip("-")
    if not cleaned:
        raise ValueError(f"Invalid empty version label from {raw!r}")
    return cleaned


def _run_cmd(cmd: list[str], cwd: Path, check: bool = True, capture: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=str(cwd),
        check=check,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=capture,
    )


def _git_rev_parse(repo_dir: Path, ref: str) -> str:
    proc = _run_cmd(["git", "rev-parse", f"{ref}^{{commit}}"], cwd=repo_dir, capture=True)
    return proc.stdout.strip()


def _git_is_clean(repo_dir: Path) -> bool:
    proc = _run_cmd(["git", "status", "--porcelain"], cwd=repo_dir, capture=True)
    return proc.stdout.strip() == ""


def _compute_source_fingerprint(repo_dir: Path, commit: str, is_clean: bool) -> str:
    if is_clean:
        return f"clean:{commit}"
    h = hashlib.sha256()
    h.update(commit.encode("utf-8"))
    status_proc = _run_cmd(["git", "status", "--porcelain"], cwd=repo_dir, capture=True)
    h.update(status_proc.stdout.encode("utf-8", errors="replace"))
    diff_proc = subprocess.run(
        ["git", "diff", "HEAD"],
        cwd=str(repo_dir),
        check=False,
        capture_output=True,
    )
    h.update(diff_proc.stdout)
    for line in status_proc.stdout.splitlines():
        if line.startswith("?? "):
            rel_path = line[3:].strip().strip('"')
            p = repo_dir / rel_path
            if p.is_file():
                try:
                    st = p.stat()
                    h.update(f"{rel_path}:{st.st_size}:{st.st_mtime_ns}\n".encode("utf-8"))
                except OSError:
                    pass
    return f"dirty:{commit}:{h.hexdigest()[:16]}"


REPOSRC_BINARY_PATHS = (
    "src",
    "SConstruct",
    "site_scons",
    "thirdparty/gdeflate",
    "thirdparty/libdeflate",
    "thirdparty/zstd",
    "thirdparty/monocypher",
    "project/addons/directstorage_accelerator/directstorage_accelerator.gdextension",
)


def _compute_binary_source_state(repo_dir: Path) -> tuple[str, bool, bool] | None:
    """Mirror site_scons/site_tools/build_manifest.py::_binary_source_state."""
    try:
        head = _run_cmd(["git", "rev-parse", "HEAD"], cwd=repo_dir, capture=True).stdout.strip()
        diff_out = _run_cmd(
            ["git", "diff", "HEAD", "--binary", "--", *REPOSRC_BINARY_PATHS],
            cwd=repo_dir,
            capture=True,
        ).stdout
        status_out = _run_cmd(
            ["git", "status", "--porcelain", "--untracked-files=all", "--", *REPOSRC_BINARY_PATHS],
            cwd=repo_dir,
            capture=True,
        ).stdout
        payload = head + "\n" + diff_out + status_out
        source_id = hashlib.sha256(payload.encode("utf-8", errors="replace")).hexdigest()[:16]
        clean = not diff_out.strip() and not status_out.strip()
        has_untracked = any(line.startswith("?? ") for line in status_out.splitlines())
        return source_id, clean, has_untracked
    except (subprocess.CalledProcessError, OSError):
        return None


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def _normalize_build_target(raw: str) -> str:
    val = raw.strip().lower()
    aliases = {
        "both": "both",
        "template_debug_and_release": "both",
        "release": "release",
        "only_release": "release",
        "template_release": "release",
        "debug": "debug",
        "only_debug": "debug",
        "template_debug": "debug",
    }
    if val not in aliases:
        raise ValueError(f"Invalid build target {raw!r}; expected 'both', 'release', or 'debug'")
    return aliases[val]


def _classify_target(label: str, target: str, build_target: str) -> VersionSpec:
    candidate = Path(target).expanduser()
    if not candidate.is_absolute():
        candidate = REPO_ROOT / candidate
    if candidate.exists() and candidate.is_dir():
        resolved = candidate.resolve()
        mode = "primary" if resolved == REPO_ROOT.resolve() else "existing_worktree"
        return VersionSpec(
            label=label,
            target=target,
            mode=mode,
            source_dir=resolved,
            git_ref=None,
            build_target=build_target,
        )
    return VersionSpec(
        label=label,
        target=target,
        mode="git_ref",
        source_dir=None,
        git_ref=target,
        build_target=build_target,
    )


def _parse_specs(args: argparse.Namespace) -> list[VersionSpec]:
    specs: list[VersionSpec] = []
    seen_labels: set[str] = set()

    def _add(spec: VersionSpec) -> None:
        if spec.label in seen_labels:
            raise ValueError(f"Duplicate version label: {spec.label!r}")
        seen_labels.add(spec.label)
        specs.append(spec)

    default_target = "both"
    if args.only_release:
        default_target = "release"
    elif args.only_debug:
        default_target = "debug"

    if args.queue:
        queue_path = Path(args.queue).expanduser()
        if not queue_path.is_absolute():
            queue_path = (Path.cwd() / queue_path).resolve()
        data = json.loads(queue_path.read_text(encoding="utf-8"))
        entries = data.get("versions", data) if isinstance(data, dict) else data
        if not isinstance(entries, list):
            raise ValueError(f"Queue file must be a JSON list or {{\"versions\": [...]}}: {queue_path}")
        for idx, item in enumerate(entries):
            if not isinstance(item, dict):
                raise ValueError(f"Queue entry #{idx} must be a JSON object")
            raw_path = str(item.get("worktree") or item.get("path") or "").strip()
            raw_ref = str(item.get("ref") or "").strip()
            raw_label = str(item.get("label") or raw_ref or raw_path).strip()
            if not raw_label or (not raw_path and not raw_ref):
                raise ValueError(f"Queue entry #{idx} must define 'label' and 'worktree'/'path' or 'ref'")
            label = _sanitize_label(raw_label)
            if "target" in item and item["target"] is not None:
                entry_target = _normalize_build_target(str(item["target"]))
            elif "include_debug" in item:
                entry_target = "both" if bool(item["include_debug"]) else "release"
            else:
                entry_target = default_target
            if raw_path:
                spec = _classify_target(label, raw_path, entry_target)
                if spec.mode == "git_ref":
                    raise FileNotFoundError(f"Worktree path for {label!r} does not exist: {raw_path}")
            else:
                spec = VersionSpec(
                    label=label,
                    target=raw_ref,
                    mode="git_ref",
                    source_dir=None,
                    git_ref=raw_ref,
                    build_target=entry_target,
                )
            _add(spec)

    for raw in args.version:
        if "=" in raw:
            raw_label, raw_target = raw.split("=", 1)
            label = _sanitize_label(raw_label)
            target = raw_target.strip()
        else:
            target = raw.strip()
            label = _sanitize_label(target)
        if not target:
            raise ValueError(f"Empty target in --version {raw!r}")
        _add(_classify_target(label, target, default_target))

    if not specs:
        raise ValueError("Provide at least one --version or --queue")
    return specs


def _is_snapshot_cached(
    snapshot_dir: Path,
    expected_commit: str,
    expected_fingerprint: str,
    is_clean: bool,
    build_target: str,
) -> tuple[bool, str]:
    need_release = build_target in ("both", "release")
    need_debug = build_target in ("both", "debug")
    manifest_path = snapshot_dir / "bin" / "build_manifest.json"
    rel_dll = snapshot_dir / "bin" / "dsgd_64.dll"
    dbg_dll = snapshot_dir / "bin" / "dsgd_64.debug.dll"
    if not manifest_path.is_file():
        return False, ""
    if need_release and not rel_dll.is_file():
        return False, ""
    if need_debug and not dbg_dll.is_file():
        return False, ""
    if not need_release and rel_dll.is_file():
        return False, ""
    if not need_debug and dbg_dll.is_file():
        return False, ""
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        targets = manifest.get("targets") or {}
        rel = targets.get("dsgd_64.dll") or {}
        dbg = targets.get("dsgd_64.debug.dll") or {}
        primary_entry = rel if need_release else dbg

        if need_release and rel.get("is_dev_build"):
            return False, ""
        recorded_fp = str(manifest.get("snapshot_source_fingerprint") or "")
        if recorded_fp:
            if recorded_fp != expected_fingerprint:
                return False, ""
        else:
            git_commit = str((manifest.get("git") or {}).get("commit") or "")
            entry_commit = str(primary_entry.get("last_commit") or "")
            commit_matches = (
                (git_commit == expected_commit)
                or (len(entry_commit) >= 7 and expected_commit.startswith(entry_commit))
            )
            if not is_clean or not commit_matches or not primary_entry.get("binary_sources_clean"):
                return False, ""

        primary_sha = ""
        if need_release:
            rel_disk_sha = _sha256_file(rel_dll)
            if str(rel.get("sha256") or "").lower() != rel_disk_sha.lower():
                return False, ""
            primary_sha = rel_disk_sha
        if need_debug:
            if not dbg.get("exists"):
                return False, ""
            dbg_disk_sha = _sha256_file(dbg_dll)
            if str(dbg.get("sha256") or "").lower() != dbg_disk_sha.lower():
                return False, ""
            if not primary_sha:
                primary_sha = dbg_disk_sha
        return True, primary_sha
    except (OSError, json.JSONDecodeError):
        return False, ""


def _is_workdir_build_fresh(work_dir: Path, build_target: str) -> tuple[bool, str]:
    """Return (is_fresh, detail) if work_dir/bin already has up-to-date DLLs for build_target."""
    bin_dir = work_dir / ADDON_REL / "bin"
    manifest_path = bin_dir / "build_manifest.json"
    if not manifest_path.is_file():
        return False, "manifest missing"

    src_state = _compute_binary_source_state(work_dir)
    if src_state is None:
        return False, "git source state unavailable"
    expected_source_id, _binary_clean, has_untracked = src_state
    if has_untracked:
        return False, "untracked binary-source files present"

    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False, "manifest unreadable"

    targets = manifest.get("targets") or {}
    checks: list[tuple[str, bool]] = []
    if build_target in ("both", "release"):
        checks.append(("dsgd_64.dll", True))
    if build_target in ("both", "debug"):
        checks.append(("dsgd_64.debug.dll", False))

    for dll_name, disallow_dev_build in checks:
        dll_path = bin_dir / dll_name
        entry = targets.get(dll_name) or {}
        if not dll_path.is_file() or not entry.get("exists"):
            return False, f"{dll_name} missing"
        status = entry.get("last_build_status")
        if status is not None and status != "SUCCESS":
            return False, f"{dll_name} last_build_status={status}"
        if disallow_dev_build and entry.get("is_dev_build"):
            return False, f"{dll_name} is dev_build"
        if str(entry.get("source_id") or "") != expected_source_id:
            return False, f"{dll_name} source_id mismatch"
        if str(entry.get("sha256") or "").lower() != _sha256_file(dll_path).lower():
            return False, f"{dll_name} sha256 mismatch"

    return True, expected_source_id


def _bootstrap_temp_worktree(ps_exe: str, worktree_dir: Path) -> None:
    # Match .config/wt.toml pre-start order: share godot-cpp before writing .env.
    # wt_bootstrap_env.ps1 only sets GODOT_CPP_PREBUILT=1 when the -GodotCppPrebuilt
    # switch is passed and a prebuilt .lib is already linked here; SConstruct
    # refuses to compile otherwise when the shared gen/libs are present.
    steps = [
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_bootstrap_submodules.ps1"), str(REPO_ROOT), str(worktree_dir)],
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_bootstrap_directstorage.ps1"), str(REPO_ROOT), str(worktree_dir)],
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_share_godot_cpp.ps1"), str(REPO_ROOT), str(worktree_dir)],
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_bootstrap_env.ps1"), str(REPO_ROOT), str(worktree_dir / ".env"), "-GodotCppPrebuilt"],
    ]
    for cmd in steps:
        _run_cmd(cmd, cwd=worktree_dir)


def _build_in_dir(
    ps_exe: str,
    build_dir: Path,
    build_target: str,
    use_remote: bool,
    run_tests: bool,
    skip_verify: bool = False,
) -> None:
    target_map = {
        "both": "template_debug_and_release",
        "release": "template_release",
        "debug": "template_debug",
    }
    target_arg = target_map[build_target]
    build_ps1 = build_dir / ".vscode" / "build_remote.ps1"
    if build_ps1.is_file():
        cmd = [
            ps_exe,
            "-ExecutionPolicy",
            "Bypass",
            "-File",
            str(build_ps1),
            "-Target",
            target_arg,
            "-SkipPostBuildSync",
        ]
        cmd.append("-Remote" if use_remote else "-Local")
        if run_tests:
            cmd.append("-IncludeTests")
        debug_dll_exists = (build_dir / ADDON_REL / "bin" / "dsgd_64.debug.dll").is_file()
        if skip_verify or (build_target == "release" and not debug_dll_exists):
            if not skip_verify:
                print("[versions] Note: passing -SkipVerify because dsgd_64.debug.dll is absent in --only-release mode.")
            cmd.append("-SkipVerify")
        _run_cmd(cmd, cwd=build_dir)
    else:
        if build_target in ("both", "release"):
            _run_cmd(["scons", "target=template_release", "dev_build=no"], cwd=build_dir)
        if build_target in ("both", "debug"):
            _run_cmd(["scons", "target=template_debug"], cwd=build_dir)

    if run_tests:
        test_ps1 = build_dir / ".vscode" / "run_gdextest_local.ps1"
        if not test_ps1.is_file():
            raise FileNotFoundError(f"Test runner not found: {test_ps1}")
        _run_cmd([ps_exe, "-ExecutionPolicy", "Bypass", "-File", str(test_ps1), "-RunTimeoutSec", "240"], cwd=build_dir)


def _normalize_manifest(staging_dir: Path, commit: str, fingerprint: str, is_clean: bool, build_target: str) -> str:
    need_release = build_target in ("both", "release")
    need_debug = build_target in ("both", "debug")
    bin_dir = staging_dir / "bin"
    rel_dll = bin_dir / "dsgd_64.dll"
    dbg_dll = bin_dir / "dsgd_64.debug.dll"

    if need_release and not rel_dll.is_file():
        raise FileNotFoundError(f"Release DLL missing after build: {rel_dll}")
    if need_debug and not dbg_dll.is_file():
        raise FileNotFoundError(f"Debug DLL missing after build: {dbg_dll}")

    now = datetime.datetime.now(datetime.timezone.utc)
    manifest_path = bin_dir / "build_manifest.json"
    manifest: dict[str, Any] = {}
    if manifest_path.is_file():
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            manifest = {}

    targets = manifest.setdefault("targets", {})
    primary_sha = ""

    if need_release:
        rel_sha = _sha256_file(rel_dll)
        rel_entry = targets.setdefault("dsgd_64.dll", {})
        rel_entry["exists"] = True
        rel_entry["sha256"] = rel_sha
        rel_entry["is_dev_build"] = False
        rel_entry["last_commit"] = commit
        rel_entry["source_id"] = commit[:12]
        rel_entry["last_built_at"] = now.isoformat()
        rel_entry["last_built_unix"] = int(now.timestamp())
        rel_entry["binary_sources_clean"] = is_clean
        primary_sha = rel_sha
    else:
        targets.pop("dsgd_64.dll", None)

    if need_debug:
        dbg_sha = _sha256_file(dbg_dll)
        dbg_entry = targets.setdefault("dsgd_64.debug.dll", {})
        dbg_entry["exists"] = True
        dbg_entry["sha256"] = dbg_sha
        dbg_entry.setdefault("is_dev_build", False)
        dbg_entry["last_commit"] = commit
        dbg_entry["source_id"] = commit[:12]
        dbg_entry["last_built_at"] = now.isoformat()
        dbg_entry["last_built_unix"] = int(now.timestamp())
        dbg_entry["binary_sources_clean"] = is_clean
        if not primary_sha:
            primary_sha = dbg_sha
    else:
        targets.pop("dsgd_64.debug.dll", None)

    manifest["snapshot_source_fingerprint"] = fingerprint
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return primary_sha


def _rmtree_force(path: Path) -> None:
    def _on_error(func: Any, p: str, _exc_info: Any) -> None:
        try:
            os.chmod(p, stat.S_IWRITE)
            func(p)
        except OSError:
            pass

    if path.exists():
        shutil.rmtree(path, onerror=_on_error)


def _replace_dir_with_retries(staging_dir: Path, final_dir: Path) -> None:
    last_err: OSError | None = None
    for attempt in range(6):
        if final_dir.exists():
            _rmtree_force(final_dir)
        try:
            staging_dir.rename(final_dir)
            return
        except PermissionError as exc:
            last_err = exc
            time.sleep(0.25 * (attempt + 1))

    # Fallback when Windows Defender / indexer briefly locks directory rename.
    try:
        shutil.copytree(staging_dir, final_dir, dirs_exist_ok=True)
        _rmtree_force(staging_dir)
    except OSError as exc:
        raise last_err or exc


def _verify_snapshot_binaries(snapshot_dir: Path) -> None:
    bin_dir = snapshot_dir / "bin"
    if not bin_dir.is_dir():
        return
    canonical = set(pack_addon.CANONICAL_BINARIES)
    for candidate in sorted(bin_dir.rglob("*")):
        if not candidate.is_file():
            continue
        if candidate.name in canonical:
            pack_addon.verify_keyless_binary(candidate)
        elif candidate.suffix.lower() in (".dll", ".so", ".dylib"):
            if pack_addon.KEYED_TAG_RE.search(candidate.read_bytes()):
                raise RuntimeError(
                    f"Binary contains a baked encryption key tag (refusing to export snapshot): {candidate}"
                )


def _describe_snapshot_payload(snapshot_dir: Path) -> str:
    runtime_files = sorted(
        path.relative_to(snapshot_dir).as_posix()
        for path in snapshot_dir.rglob("dstorage*.dll")
        if path.is_file()
    )
    kept: list[str] = []
    if runtime_files:
        kept.append("runtime DLLs (" + ", ".join(runtime_files) + ")")
    if (snapshot_dir / "bin" / "build_manifest.json").is_file():
        kept.append("bin/build_manifest.json")
    return "; ".join(kept) if kept else "no runtime DLLs or build_manifest.json"


def _warn_debug_only_snapshot(build_target: str) -> None:
    if build_target == "debug":
        print(DEBUG_ONLY_SNAPSHOT_WARNING, file=sys.stderr)


def _mirror_snapshot_to_install_dir(snapshot_dir: Path, install_dir: str) -> Path:
    snapshot = snapshot_dir.resolve()
    if not snapshot.is_dir():
        raise FileNotFoundError(f"Snapshot directory missing: {snapshot}")
    target = Path(install_dir).expanduser()
    if not target.is_absolute():
        target = (Path.cwd() / target).resolve()
    else:
        target = target.resolve()
    if target == snapshot:
        raise ValueError(f"Install directory must not be the snapshot directory itself: {target}")
    if target.exists() and not target.is_dir():
        raise FileNotFoundError(f"Install directory is not a directory: {target}")
    if target.is_dir() and any(target.iterdir()) and not (target / "plugin.cfg").is_file():
        raise ValueError(
            f"Refusing to mirror snapshot into a non-addon directory (missing plugin.cfg): {target}"
        )

    target.mkdir(parents=True, exist_ok=True)

    def _sync_tree(source_dir: Path, target_dir: Path) -> None:
        target_dir.mkdir(parents=True, exist_ok=True)
        wanted = {entry.name for entry in source_dir.iterdir()}
        for existing in list(target_dir.iterdir()):
            if existing.name in wanted:
                continue
            if existing.is_dir() and not existing.is_symlink():
                _rmtree_force(existing)
            else:
                existing.unlink()
        for src in sorted(source_dir.iterdir()):
            dst = target_dir / src.name
            if src.is_dir():
                if dst.is_symlink() or (dst.exists() and not dst.is_dir()):
                    dst.unlink()
                _sync_tree(src, dst)
            else:
                if dst.is_symlink():
                    dst.unlink()
                elif dst.is_dir():
                    _rmtree_force(dst)
                shutil.copy2(src, dst)

    _sync_tree(snapshot, target)
    return target


def _install_snapshot(snapshot_dir: Path, install_dir: str) -> None:
    if not install_dir.strip():
        return
    target = _mirror_snapshot_to_install_dir(snapshot_dir, install_dir)
    print(f"[versions] INSTALLED {snapshot_dir.name} -> {target}")


def _export_snapshot(source_dir: Path, out_root: Path, label: str, commit: str, fingerprint: str, is_clean: bool, build_target: str) -> str:
    addon_src = source_dir / ADDON_REL
    if not addon_src.is_dir():
        raise FileNotFoundError(f"Addon directory missing: {addon_src}")

    out_root.mkdir(parents=True, exist_ok=True)
    staging_dir = out_root / f".staging-{label}"
    final_dir = out_root / label
    _rmtree_force(staging_dir)

    ignore_patterns = list(SNAPSHOT_IGNORE_PATTERNS)
    if build_target == "release":
        ignore_patterns.append("dsgd_64.debug.dll")
    elif build_target == "debug":
        ignore_patterns.append("dsgd_64.dll")

    try:
        shutil.copytree(addon_src, staging_dir, ignore=shutil.ignore_patterns(*ignore_patterns))
        _verify_snapshot_binaries(staging_dir)
        primary_sha = _normalize_manifest(staging_dir, commit, fingerprint, is_clean, build_target)
        _replace_dir_with_retries(staging_dir, final_dir)
    except Exception:
        _rmtree_force(staging_dir)
        raise

    print(
        f"[versions] SNAPSHOT  {label}: local integration snapshot, not a redistributable release artifact "
        f"(use tools/pack_addon.py for release zips). Kept {_describe_snapshot_payload(final_dir)}."
    )
    return primary_sha


def _process_version(
    spec: VersionSpec,
    out_root: Path,
    ps_exe: str,
    args: argparse.Namespace,
) -> BuildResult:
    _warn_debug_only_snapshot(spec.build_target)
    created_temp_wt = False
    work_dir = spec.source_dir

    if spec.mode == "git_ref":
        assert spec.git_ref is not None
        commit = _git_rev_parse(REPO_ROOT, spec.git_ref)
        is_clean = True
        fingerprint = f"clean:{commit}"
    else:
        assert work_dir is not None
        commit = _git_rev_parse(work_dir, "HEAD")
        is_clean = _git_is_clean(work_dir)
        fingerprint = _compute_source_fingerprint(work_dir, commit, is_clean)

    final_dir = out_root / spec.label
    install_dir = getattr(args, "install_dir", "")
    if not args.force:
        cached, cached_sha = _is_snapshot_cached(final_dir, commit, fingerprint, is_clean, spec.build_target)
        if cached:
            print(f"[versions] CACHED  {spec.label} ({spec.mode}, {spec.build_target}, {commit[:10]}) -> {final_dir}")
            print(
                f"[versions] SNAPSHOT  {spec.label}: local integration snapshot, not a redistributable release artifact "
                f"(use tools/pack_addon.py for release zips). Kept {_describe_snapshot_payload(final_dir)}."
            )
            _install_snapshot(final_dir, install_dir)
            return BuildResult(spec.label, spec.mode, commit, cached_sha, "cached")

    if args.dry_run:
        src_desc = str(work_dir) if work_dir else f"temp worktree for {spec.git_ref}"
        fresh_note = ""
        if work_dir is not None and not args.force and not args.run_tests:
            build_fresh, fresh_detail = _is_workdir_build_fresh(work_dir, spec.build_target)
            fresh_note = f", build_fresh={build_fresh} ({fresh_detail})"
        install_note = f", would_install -> {install_dir}" if install_dir.strip() else ""
        print(f"[versions] DRY-RUN {spec.label} ({spec.mode}, {spec.build_target}, {commit[:10]}, clean={is_clean}{fresh_note}{install_note}) from {src_desc} -> {final_dir}")
        return BuildResult(spec.label, spec.mode, commit, "", "dry-run")

    try:
        if spec.mode == "git_ref":
            wt_root = REPO_ROOT / ".worktrees" / f"_batch_{spec.label}"
            if wt_root.exists():
                raise RuntimeError(f"Temporary worktree path already exists: {wt_root}")
            wt_root.parent.mkdir(parents=True, exist_ok=True)
            print(f"[versions] Creating temporary detached worktree for {spec.label} @ {commit[:10]}...")
            _run_cmd(["git", "worktree", "add", "--detach", str(wt_root), commit], cwd=REPO_ROOT)
            created_temp_wt = True
            work_dir = wt_root
            _bootstrap_temp_worktree(ps_exe, work_dir)

        assert work_dir is not None
        build_fresh = False
        if not args.force and not args.run_tests:
            build_fresh, _ = _is_workdir_build_fresh(work_dir, spec.build_target)

        if build_fresh:
            print(f"[versions] FRESH   {spec.label} ({spec.mode}, {spec.build_target}, {commit[:10]}) - skipping build, exporting from {work_dir}")
            sha = _export_snapshot(work_dir, out_root, spec.label, commit, fingerprint, is_clean, spec.build_target)
            print(f"[versions] EXPORTED {spec.label} ({commit[:10]}, sha256={sha[:12]}...) -> {final_dir}")
            _install_snapshot(final_dir, install_dir)
            return BuildResult(spec.label, spec.mode, commit, sha, "exported")

        print(f"[versions] Building {spec.label} ({spec.mode}, {spec.build_target}, {commit[:10]}) in {work_dir}...")
        _build_in_dir(ps_exe, work_dir, spec.build_target, args.remote, args.run_tests, args.skip_verify)
        sha = _export_snapshot(work_dir, out_root, spec.label, commit, fingerprint, is_clean, spec.build_target)
        print(f"[versions] BUILT   {spec.label} ({commit[:10]}, sha256={sha[:12]}...) -> {final_dir}")
        _install_snapshot(final_dir, install_dir)
        return BuildResult(spec.label, spec.mode, commit, sha, "built")
    finally:
        if created_temp_wt and work_dir is not None and args.cleanup_temp_worktrees:
            print(f"[versions] Removing temporary worktree {work_dir}...")
            _run_cmd(["git", "worktree", "remove", "--force", str(work_dir)], cwd=REPO_ROOT, check=False)


def _print_summary(results: list[BuildResult]) -> None:
    print()
    print("=" * 88)
    print(f"{'LABEL':<20} {'MODE':<18} {'COMMIT':<12} {'SHA256':<14} {'STATUS'}")
    print("-" * 88)
    for r in results:
        sha_short = r.sha256[:12] if r.sha256 else "-"
        print(f"{r.label:<20} {r.mode:<18} {r.commit[:10]:<12} {sha_short:<14} {r.status}")
    print("=" * 88)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Build and export self-contained addon snapshots for multiple versions.")
    ap.add_argument("-v", "--version", action="append", default=[], help="Version spec: 'label=target' or 'target' (target is a directory like '.' / '.worktrees/foo' or a git ref).")
    ap.add_argument("--queue", default="", help="Path to JSON queue file listing version specs.")
    ap.add_argument("--out-dir", default="", help="Output directory for snapshots (or set DSGD_ADDON_VERSIONS_DIR; defaults to build/addon_versions).")
    ap.add_argument("--install-dir", default="", help="Optional addon destination folder to mirror the finished snapshot into after export or cache hit (for example <game>/addons/directstorage_accelerator). Replaces stale files there; refuses a non-empty folder without plugin.cfg; ignored by --dry-run.")
    target_group = ap.add_mutually_exclusive_group()
    target_group.add_argument("--only-release", action="store_true", help="Build/export only template_release (dsgd_64.dll) instead of both.")
    target_group.add_argument("--only-debug", action="store_true", help="Build/export only template_debug (dsgd_64.debug.dll) instead of both. Editor-only: warns that the manifest still declares the release library.")
    ap.add_argument("--force", action="store_true", help="Rebuild even if a matching cached snapshot exists.")
    ap.add_argument("--remote", action="store_true", help="Pass -Remote instead of -Local to build_remote.ps1.")
    ap.add_argument("--run-tests", action="store_true", help="Run native gdextest suite per built version.")
    ap.add_argument("--skip-verify", action="store_true", help="Pass -SkipVerify to build_remote.ps1.")
    ap.add_argument("--cleanup-temp-worktrees", action="store_true", help="Remove temporary detached worktrees created by this script for git refs (never removes primary or pre-existing worktrees).")
    ap.add_argument("--dry-run", action="store_true", help="Resolve specs and cache state without building.")
    ap.add_argument("--benchmark-dir", default="", help="Optional benchmark repo directory (or set DSGD_BENCHMARK_DIR) to invoke after building.")
    ap.add_argument("--benchmark-args", nargs=argparse.REMAINDER, default=[], help="Arguments forwarded to <benchmark_dir>/benchmark/run_benchmark.py.")
    args = ap.parse_args(argv)

    specs = _parse_specs(args)
    out_root = _resolve_config_path(args.out_dir, "DSGD_ADDON_VERSIONS_DIR", REPO_ROOT / "build" / "addon_versions")
    assert out_root is not None
    ps_exe = resolve_powershell() or "powershell"

    results: list[BuildResult] = []
    for spec in specs:
        try:
            results.append(_process_version(spec, out_root, ps_exe, args))
        except Exception as exc:
            print(f"[versions] FAILED  {spec.label}: {exc}", file=sys.stderr)
            results.append(BuildResult(spec.label, spec.mode, "-", "", "failed", str(exc)))
            _print_summary(results)
            return 1

    _print_summary(results)

    bench_dir = _resolve_config_path(args.benchmark_dir, "DSGD_BENCHMARK_DIR", None)
    if bench_dir is not None and not args.dry_run:
        runner = bench_dir / "benchmark" / "run_benchmark.py"
        if not runner.is_file():
            print(f"[versions] Benchmark runner not found: {runner}", file=sys.stderr)
            return 1
        cmd = [sys.executable, str(runner), *args.benchmark_args]
        print(f"[versions] Invoking benchmark runner: {' '.join(cmd)}")
        proc = subprocess.run(cmd, cwd=str(bench_dir))
        return proc.returncode

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
