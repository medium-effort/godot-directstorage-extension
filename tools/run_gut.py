#!/usr/bin/env python3
"""Run the GDScript GUT unit test suite headless (fetching GUT if missing).

Cross-platform runner for local development and CI. Resolves the Godot console
binary from --godot, environment variables, or the repo .env file, ensures
GUT is fetched into project/addons/gut/, and invokes GUT with
res://tests/.gutconfig.json.

Output is filtered by default: the full GUT log is captured and replaced by 
a one-line result summary, with failing-test details and a bounded log tail
printed on failure. Pass --verbose to stream the full log, which is useful
when debugging an init abort that produces no JUnit report.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

from fetch_gut import ensure_gut


def read_dotenv(dotenv_path: Path) -> dict[str, str]:
    """Parse simple KEY=VALUE entries from a .env file."""
    values: dict[str, str] = {}
    if not dotenv_path.is_file():
        return values
    for raw_line in dotenv_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, val = line.split("=", 1)
        values[key.strip()] = val.strip().strip('"').strip("'")
    return values


def resolve_godot_bin(repo_root: Path, explicit: str | None) -> str:
    """Resolve the Godot console executable path."""
    if explicit:
        return explicit
    for env_key in ("GODOT_CONSOLE_PATH", "GODOT_BIN", "GODOT"):
        val = os.environ.get(env_key, "").strip()
        if val:
            return val
    dotenv = read_dotenv(repo_root / ".env")
    for env_key in ("GODOT_CONSOLE_PATH", "GODOT_BIN", "GODOT"):
        val = dotenv.get(env_key, "").strip()
        if val:
            return val
    for candidate in ("godot", "godot4"):
        found = shutil.which(candidate)
        if found:
            return found
    raise FileNotFoundError(
        "Could not locate Godot binary. Pass --godot or set GODOT_CONSOLE_PATH / GODOT_BIN / GODOT."
    )


def ensure_imported(godot_bin: str, project_dir: Path, verbose: bool) -> None:
    """Run --headless --import if extension_list.cfg or GUT class_names are missing."""
    ext_cfg = project_dir / ".godot" / "extension_list.cfg"
    class_cache = project_dir / ".godot" / "global_script_class_cache.cfg"
    has_ext = ext_cfg.is_file()
    has_gut_classes = False
    if class_cache.is_file():
        cache_text = class_cache.read_text(encoding="utf-8", errors="replace")
        has_gut_classes = '"GutTest"' in cache_text and "res://addons/gut/" in cache_text
    if has_ext and has_gut_classes:
        return
    cmd = [godot_bin, "--headless", "--path", str(project_dir), "--import"]
    if verbose:
        print("[gut] Importing project to register GDExtension and GUT classes...")
        subprocess.run(cmd, check=False)
    else:
        # Godot streams reimport progress directly to stdout/stderr.
        subprocess.run(
            cmd,
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


# Mirrors the bounded tail .vscode/run_gdextest_local.ps1 prints for a failed run.
_FAILURE_TAIL_LINES = 30


def _int_attr(elem: ET.Element, name: str) -> int:
    """Read an integer XML attribute; treat missing or malformed values as 0."""
    try:
        return int(elem.get(name, "0"))
    except (TypeError, ValueError):
        return 0


def parse_junit_summary(path: Path) -> dict | None:
    """Return GUT totals plus failed cases, or None when the report is unreadable."""
    try:
        root = ET.parse(path).getroot()
    except (OSError, ET.ParseError):
        return None

    tests = _int_attr(root, "tests")
    failures = _int_attr(root, "failures")
    suites = list(root.iter("testsuite"))
    pending = sum(_int_attr(suite, "skipped") for suite in suites)
    if not pending:
        pending = sum(1 for _ in root.iter("skipped"))

    failed_cases: list[tuple[str, str]] = []
    for case in root.iter("testcase"):
        failure = case.find("failure")
        if failure is None and (case.get("status") or "").lower() != "fail":
            continue
        name = ".".join(
            part for part in (case.get("classname", ""), case.get("name", "")) if part
        )
        message = (failure.text or "").strip() if failure is not None else ""
        failed_cases.append((name, message or "failed without a recorded message"))

    return {
        "tests": tests,
        "failures": failures,
        "pending": pending,
        "failed_cases": failed_cases,
    }


def print_summary(summary: dict) -> None:
    """Print the one-line result derived from the JUnit report."""
    passed = max(0, summary["tests"] - summary["failures"] - summary["pending"])
    print(
        f"[gut] {passed} passed, {summary['failures']} failed, "
        f"{summary['pending']} pending ({summary['tests']} tests)"
    )


def print_tail(log_lines: list[str], header: str = "[gut] --- GUT output (tail) ---") -> None:
    """Print the last _FAILURE_TAIL_LINES lines of the captured GUT log."""
    if not log_lines:
        return
    print(header, file=sys.stderr)
    for line in log_lines[-_FAILURE_TAIL_LINES:]:
        print(line, file=sys.stderr)


def print_failure_details(summary: dict | None, log_lines: list[str]) -> None:
    """Print failing tests from JUnit plus a bounded tail of the captured GUT log."""
    if summary and summary["failed_cases"]:
        print("[gut] Failed tests:", file=sys.stderr)
        for name, message in summary["failed_cases"]:
            first, *rest = message.splitlines()
            print(f"[gut]   [FAIL] {name}: {first}", file=sys.stderr)
            for line in rest:
                print(f"[gut]     {line}", file=sys.stderr)
    print_tail(log_lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Fetch GUT if needed and run GDScript unit tests.")
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="Repository root directory.",
    )
    parser.add_argument("--godot", default=None, help="Path to Godot console executable.")
    parser.add_argument("--select", default=None, help="Optional GUT -gselect script filter.")
    parser.add_argument("--no-fetch", action="store_true", help="Do not download GUT if missing.")
    parser.add_argument(
        "--junit-file",
        default="gut-results.xml",
        help="JUnit XML file name written under project/ (default: gut-results.xml).",
    )
    parser.add_argument(
        "--verbose",
        "-v",
        action="store_true",
        help="Stream the full GUT log (default: quiet summary, with details on failure).",
    )
    args, extra_gut_args = parser.parse_known_args(argv)

    repo_root = args.repo_root.resolve()
    project_dir = repo_root / "project"

    if not args.no_fetch:
        ensure_gut(repo_root)

    godot_bin = resolve_godot_bin(repo_root, args.godot)
    ensure_imported(godot_bin, project_dir, args.verbose)

    cmd = [
        godot_bin,
        "--headless",
        "--path",
        str(project_dir),
        "-s",
        "addons/gut/gut_cmdln.gd",
        "-gconfig=res://tests/.gutconfig.json",
    ]
    if args.select:
        cmd.append(f"-gselect={args.select}")

    # GUT writes the junit report under res://. An explicit -gjunit_xml_file in
    # the pass-through args still wins, but then the post-run existence check
    # cannot know the path and is skipped (as before).
    explicit_junit_arg = any(a.startswith("-gjunit_xml_file") for a in extra_gut_args)
    junit_name = (args.junit_file or "").strip() or "gut-results.xml"
    if junit_name.startswith("res://"):
        junit_name = junit_name[len("res://"):]
    if not explicit_junit_arg:
        cmd.append(f"-gjunit_xml_file=res://{junit_name}")
    cmd.extend(extra_gut_args)

    results_xml = project_dir / junit_name
    check_junit = not explicit_junit_arg
    if check_junit and results_xml.is_file():
        results_xml.unlink()

    if args.verbose:
        print(f"[gut] Running: {' '.join(cmd)}")
        completed = subprocess.run(cmd)
        log_lines: list[str] = []
    else:
        # One shared pipe keeps the tail in GUT's original stdout/stderr order.
        completed = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
        )
        log_lines = (completed.stdout or "").splitlines()

    junit_missing = check_junit and not results_xml.is_file()
    summary = parse_junit_summary(results_xml) if check_junit and not junit_missing else None
    if summary:
        print_summary(summary)

    junit_failures = summary["failures"] if summary else 0
    failed = completed.returncode != 0 or junit_failures > 0 or junit_missing

    if not args.verbose:
        if failed:
            print_failure_details(summary, log_lines)
        elif summary is None and log_lines:
            # A caller-supplied -gjunit_xml_file means there is no known path to
            # parse; show a bounded tail so the result is still visible.
            print_tail(log_lines, "[gut] --- GUT output (tail, JUnit path caller-supplied) ---")

    # Preserve the original init-abort guard: exit 0 with no report is a failure.
    if junit_missing and completed.returncode == 0:
        print(
            f"[gut] ERROR: GUT exited 0 without producing {junit_name} (aborted during init?).",
            file=sys.stderr,
        )
        return 1

    if completed.returncode != 0:
        return completed.returncode
    return 1 if (junit_missing or junit_failures > 0) else 0


if __name__ == "__main__":
    raise SystemExit(main())
