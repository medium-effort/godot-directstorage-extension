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


@dataclasses.dataclass
class VersionSpec:
    label: str
    target: str
    mode: str  # "primary", "existing_worktree", or "git_ref"
    source_dir: Path | None
    git_ref: str | None
    include_debug: bool = False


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


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def _classify_target(label: str, target: str, include_debug: bool) -> VersionSpec:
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
            include_debug=include_debug,
        )
    return VersionSpec(
        label=label,
        target=target,
        mode="git_ref",
        source_dir=None,
        git_ref=target,
        include_debug=include_debug,
    )


def _parse_specs(args: argparse.Namespace) -> list[VersionSpec]:
    specs: list[VersionSpec] = []
    seen_labels: set[str] = set()

    def _add(spec: VersionSpec) -> None:
        if spec.label in seen_labels:
            raise ValueError(f"Duplicate version label: {spec.label!r}")
        seen_labels.add(spec.label)
        specs.append(spec)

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
            inc_dbg = bool(item.get("include_debug", args.include_debug))
            if raw_path:
                spec = _classify_target(label, raw_path, inc_dbg)
                if spec.mode == "git_ref":
                    raise FileNotFoundError(f"Worktree path for {label!r} does not exist: {raw_path}")
            else:
                spec = VersionSpec(
                    label=label,
                    target=raw_ref,
                    mode="git_ref",
                    source_dir=None,
                    git_ref=raw_ref,
                    include_debug=inc_dbg,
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
        _add(_classify_target(label, target, args.include_debug))

    if not specs:
        raise ValueError("Provide at least one --version or --queue")
    return specs


def _is_snapshot_cached(
    snapshot_dir: Path,
    expected_commit: str,
    expected_fingerprint: str,
    is_clean: bool,
    include_debug: bool,
) -> tuple[bool, str]:
    manifest_path = snapshot_dir / "bin" / "build_manifest.json"
    rel_dll = snapshot_dir / "bin" / "dsgd_64.dll"
    if not manifest_path.is_file() or not rel_dll.is_file():
        return False, ""
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        targets = manifest.get("targets") or {}
        rel = targets.get("dsgd_64.dll") or {}
        if rel.get("is_dev_build"):
            return False, ""
        recorded_fp = str(manifest.get("snapshot_source_fingerprint") or "")
        if recorded_fp:
            if recorded_fp != expected_fingerprint:
                return False, ""
        else:
            git_commit = str((manifest.get("git") or {}).get("commit") or "")
            rel_commit = str(rel.get("last_commit") or "")
            commit_matches = (
                (git_commit == expected_commit)
                or (len(rel_commit) >= 7 and expected_commit.startswith(rel_commit))
            )
            if not is_clean or not commit_matches or not rel.get("binary_sources_clean"):
                return False, ""
        disk_sha = _sha256_file(rel_dll)
        if str(rel.get("sha256") or "").lower() != disk_sha.lower():
            return False, ""
        if include_debug:
            dbg_dll = snapshot_dir / "bin" / "dsgd_64.debug.dll"
            dbg = targets.get("dsgd_64.debug.dll") or {}
            if not dbg_dll.is_file() or not dbg.get("exists"):
                return False, ""
            if str(dbg.get("sha256") or "").lower() != _sha256_file(dbg_dll).lower():
                return False, ""
        return True, disk_sha
    except (OSError, json.JSONDecodeError):
        return False, ""


def _bootstrap_temp_worktree(ps_exe: str, worktree_dir: Path) -> None:
    steps = [
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_bootstrap_submodules.ps1"), str(REPO_ROOT), str(worktree_dir)],
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_bootstrap_directstorage.ps1"), str(REPO_ROOT), str(worktree_dir)],
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_bootstrap_env.ps1"), str(REPO_ROOT), str(worktree_dir / ".env")],
        [ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(TOOLS_DIR / "wt_share_godot_cpp.ps1"), str(REPO_ROOT), str(worktree_dir)],
    ]
    for cmd in steps:
        _run_cmd(cmd, cwd=worktree_dir)


def _build_in_dir(
    ps_exe: str,
    build_dir: Path,
    include_debug: bool,
    use_remote: bool,
    run_tests: bool,
    skip_verify: bool = False,
) -> None:
    target_arg = "template_debug_and_release" if include_debug else "template_release"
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
        if skip_verify or (not include_debug and not debug_dll_exists):
            if not skip_verify:
                print("[versions] Note: passing -SkipVerify because dsgd_64.debug.dll is absent (pass --include-debug to run GDScript verify).")
            cmd.append("-SkipVerify")
        _run_cmd(cmd, cwd=build_dir)
    else:
        _run_cmd(["scons", "target=template_release", "dev_build=no"], cwd=build_dir)
        if include_debug:
            _run_cmd(["scons", "target=template_debug"], cwd=build_dir)

    if run_tests:
        test_ps1 = build_dir / ".vscode" / "run_gdextest_local.ps1"
        if not test_ps1.is_file():
            raise FileNotFoundError(f"Test runner not found: {test_ps1}")
        _run_cmd([ps_exe, "-ExecutionPolicy", "Bypass", "-File", str(test_ps1), "-RunTimeoutSec", "240"], cwd=build_dir)


def _normalize_manifest(staging_dir: Path, commit: str, fingerprint: str, is_clean: bool, include_debug: bool) -> str:
    bin_dir = staging_dir / "bin"
    rel_dll = bin_dir / "dsgd_64.dll"
    if not rel_dll.is_file():
        raise FileNotFoundError(f"Release DLL missing after build: {rel_dll}")

    rel_sha = _sha256_file(rel_dll)
    now = datetime.datetime.now(datetime.timezone.utc)
    manifest_path = bin_dir / "build_manifest.json"
    manifest: dict[str, Any] = {}
    if manifest_path.is_file():
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            manifest = {}

    targets = manifest.setdefault("targets", {})
    rel_entry = targets.setdefault("dsgd_64.dll", {})
    rel_entry["exists"] = True
    rel_entry["sha256"] = rel_sha
    rel_entry["is_dev_build"] = False
    rel_entry.setdefault("last_commit", commit)
    rel_entry.setdefault("source_id", commit[:12])
    rel_entry.setdefault("last_built_at", now.isoformat())
    rel_entry.setdefault("last_built_unix", int(now.timestamp()))
    if "binary_sources_clean" not in rel_entry:
        rel_entry["binary_sources_clean"] = is_clean

    dbg_dll = bin_dir / "dsgd_64.debug.dll"
    if dbg_dll.is_file():
        dbg_entry = targets.setdefault("dsgd_64.debug.dll", {})
        dbg_entry["exists"] = True
        dbg_entry.setdefault("sha256", _sha256_file(dbg_dll))
        dbg_entry.setdefault("last_commit", rel_entry["last_commit"])
        dbg_entry.setdefault("source_id", rel_entry["source_id"])
        dbg_entry.setdefault("last_built_at", rel_entry["last_built_at"])
        dbg_entry.setdefault("last_built_unix", rel_entry["last_built_unix"])
    elif include_debug:
        raise FileNotFoundError(f"Debug DLL requested (--include-debug) but missing: {dbg_dll}")

    manifest["snapshot_source_fingerprint"] = fingerprint
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return rel_sha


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


def _export_snapshot(source_dir: Path, out_root: Path, label: str, commit: str, fingerprint: str, is_clean: bool, include_debug: bool) -> str:
    addon_src = source_dir / ADDON_REL
    if not addon_src.is_dir():
        raise FileNotFoundError(f"Addon directory missing: {addon_src}")

    out_root.mkdir(parents=True, exist_ok=True)
    staging_dir = out_root / f".staging-{label}"
    final_dir = out_root / label
    _rmtree_force(staging_dir)

    shutil.copytree(addon_src, staging_dir, ignore=shutil.ignore_patterns("__pycache__", "*.pdb", "*.ilk", "*.exp", "*.lib"))
    rel_sha = _normalize_manifest(staging_dir, commit, fingerprint, is_clean, include_debug)

    _replace_dir_with_retries(staging_dir, final_dir)
    return rel_sha


def _process_version(
    spec: VersionSpec,
    out_root: Path,
    ps_exe: str,
    args: argparse.Namespace,
) -> BuildResult:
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
    if not args.force:
        cached, cached_sha = _is_snapshot_cached(final_dir, commit, fingerprint, is_clean, spec.include_debug)
        if cached:
            print(f"[versions] CACHED  {spec.label} ({spec.mode}, {commit[:10]}) -> {final_dir}")
            return BuildResult(spec.label, spec.mode, commit, cached_sha, "cached")

    if args.dry_run:
        src_desc = str(work_dir) if work_dir else f"temp worktree for {spec.git_ref}"
        print(f"[versions] DRY-RUN {spec.label} ({spec.mode}, {commit[:10]}, clean={is_clean}) from {src_desc} -> {final_dir}")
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
        print(f"[versions] Building {spec.label} ({spec.mode}, {commit[:10]}) in {work_dir}...")
        _build_in_dir(ps_exe, work_dir, spec.include_debug, args.remote, args.run_tests, args.skip_verify)
        sha = _export_snapshot(work_dir, out_root, spec.label, commit, fingerprint, is_clean, spec.include_debug)
        print(f"[versions] BUILT   {spec.label} ({commit[:10]}, sha256={sha[:12]}...) -> {final_dir}")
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
    ap.add_argument("--include-debug", action="store_true", help="Also build/export dsgd_64.debug.dll.")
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
