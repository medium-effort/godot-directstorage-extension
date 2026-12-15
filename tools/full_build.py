#!/usr/bin/env python3
"""Full build runner: compile templates + run test suite + GUT + deferred sync."""

import argparse
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
VSCODE = REPO_ROOT / ".vscode"
TOOLS = REPO_ROOT / "tools"

sys.path.insert(0, str(TOOLS))
from godot_path import resolve_powershell  # noqa: E402


def run(cmd, **kw):
    return subprocess.run(cmd, **kw)


def fmt(ts):
    if ts.total_seconds() >= 60:
        total_secs = int(ts.total_seconds())
        mins, secs = divmod(total_secs, 60)
        return f"{mins}m {secs:02d}s ({ts.total_seconds():.1f}s total)"
    return f"{ts.total_seconds():.1f}s"


def banner(success, stage_failed="", build=None, test=None, sync=None, total=None):
    green = "\033[32m"
    red = "\033[31m"
    reset = "\033[0m"
    print()
    print("=" * 80)
    if success:
        print(f"{green} [FULL BUILD SUCCESS] All stages completed successfully! {reset}")
    else:
        print(f"{red} [FULL BUILD FAILED] Failed at stage: {stage_failed} {reset}")
    print("=" * 80)
    if build and test and total:
        b = fmt(build)
        t = fmt(test)
        tot = fmt(total)
        parts = [f"Build: {b}", f"Tests: {t}"]
        if sync is not None and sync.total_seconds() > 0:
            parts.append(f"Sync: {fmt(sync)}")
        print(" Stage Timings       : " + " | ".join(parts))
        print(f" Total Combined Time : {tot}")
    print("=" * 80)
    print()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--verbose", "-v", action="store_true")
    ap.add_argument("--filter", default="")
    ap.add_argument("--skip-verify", action="store_true")
    ap.add_argument("--skip-gut", action="store_true")
    ap.add_argument("--skip-sync", action="store_true")
    ap.add_argument("--local", action="store_true")
    ap.add_argument("--remote", action="store_true")
    args = ap.parse_args()

    import time as _t
    start = _t.monotonic()

    build_script = VSCODE / "build_remote.ps1"
    if not build_script.is_file():
        print("Error: Build script not found.", file=sys.stderr)
        return 1

    _ps = resolve_powershell() or "powershell"
    build_args = [_ps, "-ExecutionPolicy", "Bypass", "-File", str(build_script),
                  "-Target", "template_debug_and_release", "-IncludeTests", "-SkipPostBuildSync"]
    if args.verbose:
        build_args.append("-Verbose")
    if args.skip_verify:
        build_args.append("-SkipVerify")
    if args.local:
        build_args.append("-Local")
    if args.remote:
        build_args.append("-Remote")

    build_sw_start = _t.monotonic()
    r = subprocess.run(build_args)
    build_elapsed = _t.monotonic() - build_sw_start
    build_td = __import__("datetime").timedelta(seconds=build_elapsed)

    if r.returncode != 0:
        total_td = __import__("datetime").timedelta(seconds=_t.monotonic() - start)
        banner(False, "Compilation & Artifact Sync", build_td, __import__("datetime").timedelta(0), total_td)
        return r.returncode

    # Stage 2: tests
    test_script = VSCODE / "run_gdextest_local.ps1"
    if not test_script.is_file():
        print("Error: Test runner script not found.", file=sys.stderr)
        total_td = __import__("datetime").timedelta(seconds=_t.monotonic() - start)
        banner(False, "Test Suite Execution", build_td, __import__("datetime").timedelta(0), total_td)
        return 1

    test_args = [_ps, "-ExecutionPolicy", "Bypass", "-File", str(test_script),
                 "-RunTimeoutSec", "240"]
    if args.verbose:
        test_args.append("-Verbose")
    if args.filter:
        test_args += ["-Filter", args.filter]

    test_sw_start = _t.monotonic()
    r = subprocess.run(test_args)
    test_elapsed = _t.monotonic() - test_sw_start
    test_td = __import__("datetime").timedelta(seconds=test_elapsed)

    if r.returncode != 0:
        total_td = __import__("datetime").timedelta(seconds=_t.monotonic() - start)
        banner(False, "Test Suite Execution", build_td, test_td, total_td)
        return r.returncode

    test_total_td = test_td

    # Stage 3: GUT
    if not args.skip_gut:
        gut_runner = TOOLS / "run_gut.py"
        if not gut_runner.is_file():
            total_td = __import__("datetime").timedelta(seconds=_t.monotonic() - start)
            banner(False, "GDScript GUT Suite", build_td, test_td, total_td)
            return 1
        gut_start = _t.monotonic()
        gut_args = [sys.executable, str(gut_runner)]
        if args.verbose:
            gut_args.append("--verbose")
        r = subprocess.run(gut_args)
        gut_elapsed = _t.monotonic() - gut_start
        gut_td = __import__("datetime").timedelta(seconds=gut_elapsed)
        if r.returncode != 0:
            total_td = __import__("datetime").timedelta(seconds=_t.monotonic() - start)
            banner(False, "GDScript GUT Suite", build_td, test_td + gut_td, total_td)
            return r.returncode
        test_total_td = test_td + gut_td

    # Stage 4: deferred sync
    sync_td = __import__("datetime").timedelta(0)
    if not args.skip_sync:
        sync_script = TOOLS / "sync_artifacts.py"
        if sync_script.is_file():
            sync_start = _t.monotonic()
            r = subprocess.run([sys.executable, str(sync_script), "--targets", "all"])
            sync_td = __import__("datetime").timedelta(seconds=_t.monotonic() - sync_start)
            if r.returncode != 0:
                total_td = __import__("datetime").timedelta(seconds=_t.monotonic() - start)
                banner(False, "Post-build Sync", build_td, test_total_td, sync_td, total_td)
                return r.returncode

    total_td = __import__("datetime").timedelta(seconds=_t.monotonic() - start)
    banner(True, build=build_td, test=test_total_td, sync=sync_td, total=total_td)
    return 0


if __name__ == "__main__":
    sys.exit(main())
