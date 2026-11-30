#!/usr/bin/env python3
"""Shared Godot console executable resolution."""

import os
import re
import shutil
from pathlib import Path


def resolve_godot(repo_root, explicit: str = "") -> str | None:
    repo_root = Path(repo_root)
    candidates: list[str] = []
    if explicit:
        candidates.append(explicit)
    if os.environ.get("GODOT_CONSOLE_PATH"):
        candidates.append(os.environ["GODOT_CONSOLE_PATH"])
    if os.environ.get("GODOT"):
        candidates.append(os.environ["GODOT"])

    env_file = repo_root / ".env"
    if env_file.is_file():
        for line in env_file.read_text(encoding="utf-8", errors="ignore").splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            m = re.match(r"^GODOT_CONSOLE_PATH\s*=\s*(.*)$", line)
            if m:
                val = m.group(1).strip().strip('"').strip("'")
                if val:
                    candidates.append(val)

    for name in ("godot_console", "godot4_console", "godot"):
        found = shutil.which(name)
        if found:
            candidates.append(found)

    for c in candidates:
        p = Path(c)
        if p.is_file():
            return str(p.resolve())
    return None


def resolve_powershell() -> str | None:
    """Prefer pwsh (PowerShell Core), fall back to Windows PowerShell."""
    import shutil
    for name in ("pwsh", "powershell"):
        found = shutil.which(name)
        if found:
            return found
    # common locations
    for c in (r"C:\Program Files\PowerShell\7\pwsh.exe",
              r"C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe"):
        p = Path(c)
        if p.is_file():
            return str(p)
    return None
