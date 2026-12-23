#!/usr/bin/env python3
"""Headless GDScript syntax validation for the DirectStorage addon scripts.

Replacement for the deprecated check_scripts.ps1. Resolves the Godot console
executable from environment variables, .env, or PATH (the PATH_ALLOWLIST.md lookup
is intentionally omitted). Runs the project import helper if present, then validates
every *.gd file under the addon scripts directory with `godot --headless --editor
--check-only`.

Exit codes: 0 on success, 1 on parse/import failure, 2 when the compiled GDExtension
editor library is missing or its reloadable shadow copy is locked by another Godot
process (an environment precondition: no script was validated).
"""

import argparse
import subprocess
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS_DIR))
from godot_path import resolve_godot, resolve_powershell  # noqa: E402
from verify_staging import (  # noqa: E402
    cleanup_verify_project,
    editor_library_path,
    locked_shadow_library,
    stage_verify_project,
)


# Engine warnings that indicate a bug in our own ProjectSettings/module
# registration rather than benign headless editor noise.
DISALLOWED_STARTUP_WARNINGS = (
    '"usage" is not supported in add_property_info()',
    'Property info is missing "name" field.',
    'Property info is missing "type" field.',
)


def find_disallowed_warnings(output: str) -> list[str]:
    matches = []
    for line in output.splitlines():
        if any(pattern in line for pattern in DISALLOWED_STARTUP_WARNINGS):
            matches.append(line.strip())
    return matches


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--godot", default="", help="Godot console executable path")
    parser.add_argument("--project", default="project", help="Project directory")
    parser.add_argument("--scripts", default="project/addons/directstorage_accelerator/scripts", help="Scripts directory")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    project_dir = Path(args.project)
    if not project_dir.is_absolute():
        project_dir = repo_root / project_dir
    scripts_dir = Path(args.scripts)
    if not scripts_dir.is_absolute():
        scripts_dir = repo_root / scripts_dir

    if not project_dir.is_dir():
        print(f"[check_scripts] Project directory not found at '{project_dir}'.", file=sys.stderr)
        return 1
    if not scripts_dir.is_dir():
        print(f"[check_scripts] Scripts directory not found at '{scripts_dir}'.", file=sys.stderr)
        return 1

    godot = resolve_godot(repo_root, args.godot)
    if not godot:
        print("[check_scripts] Could not locate Godot console executable. Set GODOT_CONSOLE_PATH or check .env.", file=sys.stderr)
        return 1

    script_files = sorted(scripts_dir.glob("*.gd"))
    if not script_files:
        print(f"[check_scripts] No GDScript (*.gd) files found in '{scripts_dir}'.")
        return 0

    # A --check-only run loads the editor library named in the addon manifest. Without
    # the binary Godot registers no native classes, so scripts referencing DSPkg,
    # DSCrypto or DSTools report false "Identifier ... not declared" errors and the
    # footer blames the source. Fail before the import helper and before one Godot
    # process per script.
    manifest = scripts_dir.parent / "directstorage_accelerator.gdextension"
    library = editor_library_path(manifest)
    if library is not None and not library.is_file():
        print("=" * 80, file=sys.stderr)
        print(" [PARSE CHECK SKIPPED] GDExtension editor library is not built in this checkout.", file=sys.stderr)
        print(f" Missing: {library}", file=sys.stderr)
        print(" Without it Godot cannot register DSPkg, DSCrypto, DSTools and the other native", file=sys.stderr)
        print(" classes, so a parse check would only report false 'Identifier not declared' errors.", file=sys.stderr)
        print(" Build the addon first (for example .vscode/build_remote.ps1 -Local -Target", file=sys.stderr)
        print(" template_debug), then re-run this check. No GDScript file was validated.", file=sys.stderr)
        print("=" * 80, file=sys.stderr)
        return 2

    staged_dir = None
    active_project_dir = project_dir
    if library is not None:
        shadow = locked_shadow_library(library)
        if shadow is not None:
            print(f"[check_scripts] Shadow library is locked ({shadow}); staging a fresh verify copy under build/verify_project/...")
            staged_dir = stage_verify_project(repo_root, project_dir, label="scripts")
            active_project_dir = staged_dir

    try:
        # Runtime version table check (best effort)
        runtime_check_py = repo_root / "tools" / "check_runtime_versions.py"
        runtime_check_ps1 = repo_root / "tools" / "check_runtime_versions.ps1"
        if runtime_check_py.is_file():
            try:
                subprocess.run(
                    [sys.executable, str(runtime_check_py), "--repo-root", str(repo_root)],
                    check=True,
                )
            except (subprocess.CalledProcessError, FileNotFoundError):
                print("[check_scripts] Runtime version table check failed.", file=sys.stderr)
                return 1
        elif runtime_check_ps1.is_file():
            ps = resolve_powershell() or "powershell"
            try:
                subprocess.run(
                    [ps, "-ExecutionPolicy", "Bypass", "-File", str(runtime_check_ps1), "-RepoRoot", str(repo_root)],
                    check=True,
                )
            except (subprocess.CalledProcessError, FileNotFoundError):
                print("[check_scripts] Runtime version table check failed.", file=sys.stderr)
                return 1

        # Import helper
        import_helper_py = repo_root / "tools" / "ensure_project_imported.py"
        import_helper_ps1 = repo_root / "tools" / "ensure_project_imported.ps1"
        if import_helper_py.is_file():
            try:
                subprocess.run(
                    [sys.executable, str(import_helper_py),
                     "--project", str(active_project_dir), "--godot", godot, "--quiet"],
                    check=True,
                )
            except (subprocess.CalledProcessError, FileNotFoundError):
                print("[check_scripts] Project import failed; stopping here instead of reporting misleading parse errors.", file=sys.stderr)
                return 1
        elif import_helper_ps1.is_file():
            ps = resolve_powershell() or "powershell"
            try:
                subprocess.run(
                    [ps, "-ExecutionPolicy", "Bypass", "-File", str(import_helper_ps1),
                     "-ProjectDir", str(active_project_dir), "-GodotPath", godot, "-Quiet"],
                    check=True,
                )
            except (subprocess.CalledProcessError, FileNotFoundError):
                print("[check_scripts] Project import failed; stopping here instead of reporting misleading parse errors.", file=sys.stderr)
                return 1

        print("=" * 80)
        print(f" [GDScript Parse Check] Validating {len(script_files)} addon script(s)...")
        print(f" Godot Binary : {godot}")
        print(f" Project Root : {active_project_dir}")
        print("=" * 80)

        failed = []
        passed = 0
        for f in script_files:
            full = f.resolve()
            try:
                rel = full.relative_to(project_dir.resolve()).as_posix()
            except ValueError:
                rel = str(full)
            if args.verbose:
                print(f"Checking: {rel}", file=sys.stderr)

            try:
                result = subprocess.run(
                    [godot, "--path", str(active_project_dir), "--headless", "--editor", "--check-only", "--script", rel],
                    capture_output=True, text=True,
                )
            except Exception as e:
                print(f"  [FAIL] {rel}: {e}", file=sys.stderr)
                failed.append((f.name, rel, str(e)))
                continue

            out = (result.stdout or "") + (result.stderr or "")
            bad_warnings = find_disallowed_warnings(out)
            has_error = (
                (result.returncode != 0)
                or ("SCRIPT ERROR" in out)
                or ("Parse Error" in out)
                or bool(bad_warnings)
            )

            if has_error:
                print(f"  [FAIL] {rel}", file=sys.stderr)
                if bad_warnings:
                    print("         Disallowed ProjectSettings/startup warning(s):", file=sys.stderr)
                    for warning in bad_warnings:
                        print(f"           {warning}", file=sys.stderr)
                for line in out.splitlines():
                    if line.strip():
                        print(f"         {line}", file=sys.stderr)
                failed.append((f.name, rel, out))
            else:
                passed += 1
                print(f"  [PASS] {rel}")

        print("-" * 80)
        if failed:
            print(f" [PARSE CHECK FAILED] {len(failed)} of {len(script_files)} script(s) failed syntax validation.", file=sys.stderr)
            if any("Error copying library:" in out for _, _, out in failed):
                print(" Note: 'Error copying library:' was detected above. If a Godot editor is open,", file=sys.stderr)
                print(" it likely locked the reloadable '~' shadow DLL mid-run, causing false", file=sys.stderr)
                print(" 'Identifier not declared' errors.", file=sys.stderr)
            print("=" * 80, file=sys.stderr)
            return 1
        print(f" [PARSE CHECK PASSED] All {passed} script(s) passed GDScript validation.")
        print("=" * 80)
        return 0
    finally:
        if staged_dir is not None:
            cleanup_verify_project(staged_dir)


if __name__ == "__main__":
    sys.exit(main())
