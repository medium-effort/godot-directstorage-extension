#!/usr/bin/env python3
"""Helpers for staging a fresh verify copy of the Godot project.

When the Godot editor is open on Windows and the addon manifest uses
`reloadable = true`, the editor locks the `~<lib>.dll` shadow copy under
`project/addons/directstorage_accelerator/bin/`. Launching a second headless
Godot process against the same `project/` fails to overwrite that shadow copy
and registers no native classes.

These helpers let `tools/check_scripts.py` and `tools/check_scenes.py` detect
the locked shadow DLL and automatically stage a fresh, isolated copy under
`build/verify_project/<label>-<random>/` instead of reusing a stale directory.
"""

from __future__ import annotations

import fnmatch
import platform
import shutil
import tempfile
from pathlib import Path

STAGING_ROOT_REL = Path("build") / "verify_project"

_TOP_LEVEL_SKIP_DIRS = {
    "exports",
    "tests",
    "headless_tests",
    "benchmark",
    "test_assets",
    "demo_generated",
    ".dsgd_migration_backup",
}

_ANY_LEVEL_SKIP_DIRS = {
    ".migration_backup",
    ".versions",
    "__pycache__",
}

_DOT_GODOT_SKIP_DIRS = {
    "imported",
    "shader_cache",
    "editor",
    "exported",
    "dsgd",
}

_SKIP_FILE_PATTERNS = (
    "~*",
    "*.dll.old",
    "*.pdb",
    "*.ilk",
    "*.exp",
)


def editor_library_path(manifest: Path) -> Path | None:
    """Resolve the editor library named in the addon manifest for this OS/arch.

    Returns None when the platform has no matching entry, so an unsupported
    architecture falls through to Godot's own error instead of a false guard.
    """
    system = platform.system().lower()
    machine = platform.machine().lower()
    if system == "windows":
        key = "windows.editor.arm64" if machine in ("arm64", "aarch64") else "windows.editor.x86_64"
    elif system == "linux":
        key = "linux.editor.x86_64"
    elif system == "darwin":
        key = "macos.editor"
    else:
        return None

    if not manifest.is_file():
        return None
    in_libraries = False
    with manifest.open("r", encoding="utf-8") as handle:
        for raw in handle:
            line = raw.strip()
            if line.startswith("[") and line.endswith("]"):
                in_libraries = line[1:-1].strip() == "libraries"
                continue
            if not in_libraries or line.startswith(";") or line.startswith("#") or "=" not in line:
                continue
            name, value = line.split("=", 1)
            if name.strip() == key:
                relative = value.strip().strip('"').strip("'")
                if relative:
                    return manifest.parent / relative
    return None


def locked_shadow_library(library: Path) -> Path | None:
    """Return the locked reloadable shadow-copy DLL path on Windows, else None."""
    if platform.system().lower() != "windows":
        return None
    shadow = library.with_name("~" + library.name)
    if not shadow.is_file():
        return None
    try:
        with shadow.open("r+b"):
            pass
    except OSError:
        return shadow
    return None


def stage_verify_project(repo_root: Path, project_dir: Path, label: str = "verify") -> Path:
    """Copy `project_dir` into a brand-new directory under `build/verify_project/`.

    Always creates a unique directory via `tempfile.mkdtemp` so stale artifacts
    from earlier runs are never reused. Skips locked `~*` shadow DLLs and heavy
    non-essential directories.
    """
    staging_root = repo_root / STAGING_ROOT_REL
    staging_root.mkdir(parents=True, exist_ok=True)
    staged_dir = Path(tempfile.mkdtemp(prefix=f"{label}-", dir=str(staging_root)))

    project_resolved = project_dir.resolve()
    dot_godot_dir = project_resolved / ".godot"

    def _ignore(src: str, names: list[str]) -> set[str]:
        src_path = Path(src).resolve()
        ignored: set[str] = set()
        is_root = src_path == project_resolved
        is_dot_godot = src_path == dot_godot_dir
        for name in names:
            if name in _ANY_LEVEL_SKIP_DIRS:
                ignored.add(name)
                continue
            if is_root and name in _TOP_LEVEL_SKIP_DIRS:
                ignored.add(name)
                continue
            if is_dot_godot and name in _DOT_GODOT_SKIP_DIRS:
                ignored.add(name)
                continue
            if any(fnmatch.fnmatch(name, pat) for pat in _SKIP_FILE_PATTERNS):
                ignored.add(name)
        return ignored

    try:
        shutil.copytree(project_resolved, staged_dir, dirs_exist_ok=True, ignore=_ignore)
    except Exception:
        cleanup_verify_project(staged_dir)
        raise
    return staged_dir


def cleanup_verify_project(staged_dir: Path) -> None:
    """Remove a staged verification directory created by `stage_verify_project`."""
    shutil.rmtree(staged_dir, ignore_errors=True)
