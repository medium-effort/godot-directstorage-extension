#!/usr/bin/env python3
"""Ensure a Godot project checkout has been imported.

Both .godot/extension_list.cfg (so GDExtension classes resolve) and
.godot/uid_cache.bin (so uid:// preloads resolve) must exist. The short
--quit-after 4 pass writes the registry but exits before the scan persists the
UID cache, so a longer second pass runs until both files are present.
"""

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
    uid_cache = project_abs / ".godot" / "uid_cache.bin"

    godot = resolve_godot(repo_root, args.godot)
    if not godot:
        print("[ensure-project-imported] Could not locate a Godot console executable.", file=sys.stderr)
        return 1

    if registry.is_file() and uid_cache.is_file():
        if not args.quiet:
            print("[ensure-project-imported] already imported: registry + uid cache.")
        return 0

    if not args.quiet:
        print("[ensure-project-imported] Import needed; running the editor scan...")

    for frames in (4, 240):
        if registry.is_file() and uid_cache.is_file():
            break
        run_godot(godot, ["--headless", "--editor", "--quit-after", str(frames), "--path", str(project_abs)],
                  project_abs, args.timeout)

    if not registry.is_file() or not uid_cache.is_file():
        missing = []
        if not registry.is_file():
            missing.append("extension_list.cfg")
        if not uid_cache.is_file():
            missing.append("uid_cache.bin")
        print(f"[ensure-project-imported] The import did not produce: {', '.join(missing)}. GDExtension classes or uid:// preloads will not resolve.", file=sys.stderr)
        return 1

    if not args.quiet:
        print("[ensure-project-imported] Imported.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
