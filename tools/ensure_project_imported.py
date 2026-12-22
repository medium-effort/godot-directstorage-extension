#!/usr/bin/env python3
"""Ensure a Godot project checkout has been imported.

Both .godot/extension_list.cfg (so GDExtension classes resolve) and
.godot/uid_cache.bin (so uid:// preloads resolve) must exist. The short
--quit-after 4 pass writes the registry but exits before the scan persists the
UID cache, so a longer second pass runs until both files are present.
"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from godot_path import resolve_godot

_SKIP_DIRS = {".godot", ".import", ".git"}


def find_stale_reason(project_abs, registry, uid_cache):
    """Return (reason, needs_full_scan) if the import cache is missing or stale.

    Compares cache contents rather than mtimes so touching or checking out an
    already-registered file never triggers a redundant rescan.
    """
    missing = []
    if not registry.is_file():
        missing.append("extension_list.cfg")
    if not uid_cache.is_file():
        missing.append("uid_cache.bin")
    if missing:
        return f"missing {', '.join(missing)}", False

    registered = {
        line.strip()
        for line in registry.read_text(encoding="utf-8", errors="ignore").splitlines()
        if line.strip()
    }
    uid_cache_bytes = uid_cache.read_bytes()

    for dirpath, dirnames, filenames in os.walk(project_abs):
        if ".gdignore" in filenames:
            dirnames[:] = []
            continue
        dirnames[:] = [d for d in dirnames if d not in _SKIP_DIRS]
        base = Path(dirpath)
        for name in filenames:
            lower = name.lower()
            if lower.endswith(".gdextension"):
                res_path = f"res://{(base / name).relative_to(project_abs).as_posix()}"
                if res_path not in registered:
                    return f"extension_list.cfg missing {res_path}", True
            elif lower.endswith(".uid"):
                target = base / name[:-4]
                if not target.is_file():
                    continue
                res_path = f"res://{target.relative_to(project_abs).as_posix()}"
                if res_path.encode("utf-8") not in uid_cache_bytes:
                    return f"uid_cache.bin missing {res_path}", True

    return None, False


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

    stale_reason, needs_full_scan = find_stale_reason(project_abs, registry, uid_cache)
    if stale_reason is None:
        if not args.quiet:
            print("[ensure-project-imported] already imported: registry + uid cache.")
        return 0

    if not args.quiet:
        print(f"[ensure-project-imported] Import needed ({stale_reason}); running the editor scan...")

    # A stale cache already exists on disk, so --quit-after 4 would exit before
    # Godot persists the refreshed UID cache; go straight to the full scan.
    frame_passes = (240,) if needs_full_scan else (4, 240)
    for frames in frame_passes:
        if not needs_full_scan and registry.is_file() and uid_cache.is_file():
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
