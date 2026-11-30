#!/usr/bin/env python3
"""Ensure a Godot project checkout has been imported (extension_list.cfg exists)."""

import argparse
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from godot_path import resolve_godot


def run_godot(godot, args, project_abs, timeout_sec):
    cmd = [godot, "--path", str(project_abs)] + args
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout_sec)
        return r.returncode, (r.stdout or "") + (r.stderr or "")
    except subprocess.TimeoutExpired as e:
        try:
            if e.process is not None:
                e.process.kill()
        except Exception:
            pass
        return -1, (e.stdout or "") + (e.stderr or "")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--project", default="project")
    parser.add_argument("--godot", default="")
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    project_abs = Path(args.project)
    if not project_abs.is_absolute():
        project_abs = repo_root / project_abs
    project_abs = project_abs.resolve()

    if not project_abs.is_dir():
        print(f"[ensure-project-imported] Project directory not found at '{project_abs}'.", file=sys.stderr)
        return 1

    registry = project_abs / ".godot" / "extension_list.cfg"

    godot = resolve_godot(repo_root, args.godot)
    if not godot:
        print("[ensure-project-imported] Could not locate a Godot console executable.", file=sys.stderr)
        return 1

    if registry.is_file():
        if not args.quiet:
            print("[ensure-project-imported] already imported.")
        return 0

    if not args.quiet:
        print("[ensure-project-imported] Import needed; running the editor scan...")

    for frames in (4, 240):
        if registry.is_file():
            break
        run_godot(godot, ["--headless", "--editor", "--quit-after", str(frames), "--path", str(project_abs)],
                  project_abs, args.timeout)

    if not registry.is_file():
        print("[ensure-project-imported] The import did not produce extension_list.cfg.", file=sys.stderr)
        return 1

    if not args.quiet:
        print("[ensure-project-imported] Imported.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
