#!/usr/bin/env python3
"""Shared disk-space preflight for gdextest runners.

Checks free space on the drive holding the gdextest fixture and on the drive
holding Godot's user:// directory for the fixture project. Tests write .dstex
and .dspkg fixtures to user://, which lives on a different drive than the repo
on Windows when the repo is on D: and Godot's user data is on C:.

Prints one JSON report to stdout. Exit code 0 means all enabled checks passed
(or were bypassed by passing 0 for the matching threshold); exit code 1 means
at least one check failed. A missing platform environment or an unreadable disk
skips that check rather than failing a run that cannot control it.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
from pathlib import Path


def resolve_godot_user_data_dir(
    project_name: str,
    *,
    platform_name: str | None = None,
    env: dict[str, str] | None = None,
    home: str | None = None,
) -> Path | None:
    """Return Godot's per-project user:// directory for the target platform."""
    if not project_name or not project_name.strip():
        return None
    platform_name = sys.platform if platform_name is None else platform_name
    env = os.environ if env is None else env

    if platform_name.startswith("win"):
        appdata = env.get("APPDATA", "")
        if not appdata.strip():
            return None
        return Path(appdata) / "Godot" / "app_userdata" / project_name

    if platform_name == "darwin":
        home_dir = home or env.get("HOME", "")
        if not home_dir.strip():
            return None
        return Path(home_dir) / "Library" / "Application Support" / "Godot" / "app_userdata" / project_name

    data_home = env.get("XDG_DATA_HOME", "")
    if data_home.strip():
        base = Path(data_home)
    else:
        home_dir = home or env.get("HOME", "")
        if not home_dir.strip():
            return None
        base = Path(home_dir) / ".local" / "share"
    return base / "godot" / "app_userdata" / project_name


def _nearest_existing_path(path: Path) -> Path:
    probe = path
    while not probe.exists():
        parent = probe.parent
        if parent == probe:
            break
        probe = parent
    return probe


def check_free_space(name: str, path: Path | None, min_free_mb: int) -> dict:
    """Check free space on the volume containing path.

    min_free_mb <= 0 bypasses the check (existing runner flag convention).
    The path itself may not exist yet (for example a fresh user:// directory),
    so the nearest existing ancestor is used for disk_usage().
    """
    result = {
        "name": name,
        "path": str(path) if path is not None else "",
        "drive": "",
        "free_mb": 0,
        "required_mb": min_free_mb,
        "ok": True,
        "skipped": False,
        "bypassed": False,
    }
    if min_free_mb <= 0:
        result["bypassed"] = True
        result["skipped"] = True
        return result
    if path is None or not str(path).strip():
        result["skipped"] = True
        return result
    try:
        absolute = Path(os.path.abspath(str(path)))
        probe = _nearest_existing_path(absolute)
        usage = shutil.disk_usage(str(probe))
        free_mb = int(usage.free // (1024 * 1024))
        drive = probe.anchor or os.path.sep
        result["path"] = str(path)
        result["drive"] = drive
        result["free_mb"] = free_mb
        result["ok"] = free_mb >= min_free_mb
    except OSError:
        # Keep the preflight fail-open when the volume cannot be inspected.
        result["skipped"] = True
    return result


def evaluate_preflight(
    fixture_path: str | Path,
    project_name: str,
    min_fixture_mb: int,
    min_user_data_mb: int,
    *,
    platform_name: str | None = None,
    env: dict[str, str] | None = None,
    home: str | None = None,
) -> dict:
    fixture_check = check_free_space("fixture", Path(fixture_path) if str(fixture_path) else None, min_fixture_mb)
    user_data_dir = resolve_godot_user_data_dir(
        project_name, platform_name=platform_name, env=env, home=home
    )
    user_data_check = check_free_space("user_data", user_data_dir, min_user_data_mb)

    failures: list[dict[str, str]] = []
    if not fixture_check["ok"]:
        failures.append(
            {
                "step": "Disk Space Preflight",
                "message": (
                    f"Insufficient free disk space on {fixture_check['drive']}: "
                    f"{fixture_check['free_mb']} MiB available, need at least "
                    f"{fixture_check['required_mb']} MiB for fixture staging, Godot GDExtension "
                    "shadow copy, and test logs. Free space and retry (or pass -MinFreeDiskMB 0 to bypass)."
                ),
            }
        )
    if not user_data_check["ok"]:
        failures.append(
            {
                "step": "User Data Disk Space Preflight",
                "message": (
                    f"Insufficient free disk space on {user_data_check['drive']} for Godot user:// "
                    f"({user_data_check['path']}): {user_data_check['free_mb']} MiB available, need at least "
                    f"{user_data_check['required_mb']} MiB for .dstex/.dspkg test fixtures and logs. "
                    "Tests write fixtures to user://, so this is an environment failure, not a test regression. "
                    f"Free space on {user_data_check['drive']} and retry (or pass -MinUserDataFreeMB 0 to bypass)."
                ),
            }
        )

    return {
        "ok": not failures,
        "checks": [fixture_check, user_data_check],
        "failures": failures,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Check free space for gdextest fixture and user:// drives.")
    parser.add_argument("--project-name", default="dsgd-tests", help="Fixture project name (Godot config/name).")
    parser.add_argument("--fixture-path", required=True, help="Path to the gdextest fixture project.")
    parser.add_argument("--min-fixture-mb", type=int, default=256, help="Required free MiB for the fixture drive (0 bypasses).")
    parser.add_argument("--min-user-data-mb", type=int, default=512, help="Required free MiB for the Godot user:// drive (0 bypasses).")
    args = parser.parse_args(argv)

    report = evaluate_preflight(
        args.fixture_path,
        args.project_name,
        args.min_fixture_mb,
        args.min_user_data_mb,
    )
    sys.stdout.write(json.dumps(report, ensure_ascii=True) + "\n")
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
