#!/usr/bin/env python3
"""Headless .tscn load validation for the authored scenes of the Godot project.

Companion to check_scripts.py. Sends each scene to a tiny SceneTree validator
(tools/check_scenes.gd) in its own headless Godot process and judges the result
by Godot's output: ResourceLoader.load() returns a non-null PackedScene and
Godot exits 0 even when an ext_resource in the scene is missing, so exit code
and null checks alone would report a broken scene as valid.

Scope is deliberately limited to project scenes the main project owns. The
gate fixtures under project/tests/gates reference resources that only exist in
their staged fixture projects, and the GUT addon is third party.

Exit codes: 0 on success, 1 on any scene load failure or setup failure.
"""

import argparse
import subprocess
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
from godot_path import resolve_godot, resolve_powershell  # noqa: E402
from verify_staging import (  # noqa: E402
    cleanup_verify_project,
    editor_library_path,
    locked_shadow_library,
    stage_verify_project,
)

SCENE_ROOTS = ("main.tscn", "demo", "addons/directstorage_accelerator")
ERROR_MARKERS = ("ERROR:", "Parse Error:", "SCRIPT ERROR")


def collect_scenes(project_dir: Path) -> list[Path]:
    found: list[Path] = []
    for root in SCENE_ROOTS:
        candidate = project_dir / root
        if candidate.is_file() and candidate.suffix == ".tscn":
            found.append(candidate)
        elif candidate.is_dir():
            found.extend(sorted(candidate.rglob("*.tscn")))
    return sorted(set(found), key=lambda p: p.as_posix())


def ensure_imported(repo_root: Path, project_dir: Path, godot: str) -> bool:
    helper_py = TOOLS_DIR / "ensure_project_imported.py"
    if helper_py.is_file():
        cmd = [sys.executable, str(helper_py),
               "--project", str(project_dir), "--godot", godot, "--quiet"]
    else:
        helper_ps1 = TOOLS_DIR / "ensure_project_imported.ps1"
        if not helper_ps1.is_file():
            return True
        ps = resolve_powershell() or "powershell"
        cmd = [ps, "-ExecutionPolicy", "Bypass", "-File", str(helper_ps1),
               "-ProjectDir", str(project_dir), "-GodotPath", godot, "-Quiet"]
    try:
        subprocess.run(cmd, check=True)
    except (subprocess.CalledProcessError, FileNotFoundError):
        print("[check_scenes] Project import failed; stopping here instead of reporting misleading scene errors.",
              file=sys.stderr)
        return False
    return True


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--godot", default="", help="Godot console executable path")
    parser.add_argument("--project", default="project", help="Project directory")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    project_dir = Path(args.project)
    if not project_dir.is_absolute():
        project_dir = repo_root / project_dir
    project_dir = project_dir.resolve()

    if not project_dir.is_dir():
        print(f"[check_scenes] Project directory not found at '{project_dir}'.", file=sys.stderr)
        return 1

    godot = resolve_godot(repo_root, args.godot)
    if not godot:
        print("[check_scenes] Could not locate Godot console executable. Set GODOT_CONSOLE_PATH or check .env.",
              file=sys.stderr)
        return 1

    validator = TOOLS_DIR / "check_scenes.gd"
    if not validator.is_file():
        print(f"[check_scenes] Validator script not found at '{validator}'.", file=sys.stderr)
        return 1

    manifest = project_dir / "addons" / "directstorage_accelerator" / "directstorage_accelerator.gdextension"
    library = editor_library_path(manifest)
    staged_dir = None
    active_project_dir = project_dir
    if library is not None and library.is_file():
        shadow = locked_shadow_library(library)
        if shadow is not None:
            print(f"[check_scenes] Shadow library is locked ({shadow}); staging a fresh verify copy under build/verify_project/...")
            staged_dir = stage_verify_project(repo_root, project_dir, label="scenes")
            active_project_dir = staged_dir

    try:
        if not ensure_imported(repo_root, active_project_dir, godot):
            return 1

        scenes = collect_scenes(active_project_dir)
        if not scenes:
            print(f"[check_scenes] No .tscn files found under {', '.join(SCENE_ROOTS)}.")
            return 0

        print("=" * 80)
        print(f" [Scene Load Check] Validating {len(scenes)} authored scene(s)...")
        print(f" Godot Binary : {godot}")
        print(f" Project Root : {active_project_dir}")
        print("=" * 80)

        failed: list[str] = []
        for scene in scenes:
            resolved = scene.resolve()
            try:
                rel = resolved.relative_to(active_project_dir.resolve()).as_posix()
            except ValueError:
                rel = resolved.as_posix()
            res_path = "res://" + rel
            if args.verbose:
                print(f"Checking: {rel}", file=sys.stderr)

            try:
                result = subprocess.run(
                    [godot, "--path", str(active_project_dir), "--headless",
                     "--script", str(validator), "--", res_path],
                    capture_output=True, text=True,
                )
            except OSError as exc:
                print(f"  [FAIL] {rel}: {exc}", file=sys.stderr)
                failed.append(rel)
                continue

            out = (result.stdout or "") + (result.stderr or "")
            has_error = result.returncode != 0 or any(marker in out for marker in ERROR_MARKERS)

            if has_error:
                print(f"  [FAIL] {rel}", file=sys.stderr)
                for line in out.splitlines():
                    if line.strip():
                        print(f"         {line}", file=sys.stderr)
                failed.append(rel)
            else:
                print(f"  [PASS] {rel}")

        print("-" * 80)
        if failed:
            print(f" [SCENE CHECK FAILED] {len(failed)} of {len(scenes)} scene(s) failed load validation.",
                  file=sys.stderr)
            print("=" * 80, file=sys.stderr)
            return 1
        print(f" [SCENE CHECK PASSED] All {len(scenes)} scene(s) loaded cleanly.")
        print("=" * 80)
        return 0
    finally:
        if staged_dir is not None:
            cleanup_verify_project(staged_dir)


if __name__ == "__main__":
    sys.exit(main())
