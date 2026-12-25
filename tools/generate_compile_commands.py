#!/usr/bin/env python3
"""Generate compile_commands.json for clangd.

By default, generates locally with SCons on this machine.
Use --remote (or REMOTE_BUILD=1 in .env) to offload generation to a remote
host where MSVC and SCons are configured, then download and normalize paths.
Use --local to explicitly force local generation.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

EXCLUDED_PREFIX_RE = re.compile(r"^(?:.*/)?(?:godot-cpp|thirdparty)/", re.IGNORECASE)
ADDON_BINARY_STEM = "dsgd"


def _log_verbose(message: str, verbose: bool) -> None:
    if verbose:
        print(message)


def load_env_file(workspace_root: Path) -> Path | None:
    """Load key=value entries from the first matching .env file without overriding existing env vars."""
    candidates = (
        workspace_root / ".env",
        workspace_root / ".vscode" / "build_remote.env",
    )
    env_path = next((p.resolve() for p in candidates if p.is_file()), None)
    if env_path is None:
        return None

    for raw_line in env_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        k = key.strip()
        if not k or os.environ.get(k):
            continue
        v = value.strip()
        if len(v) >= 2 and v[0] == v[-1] and v[0] in ("'", '"'):
            v = v[1:-1]
        os.environ[k] = v
    return env_path


def filter_compile_commands(path: Path) -> tuple[int, int]:
    """Drop godot-cpp/ and thirdparty/ entries from compile_commands.json in place (UTF-8, no BOM).

    Returns (kept_count, total_count).
    """
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, list):
        print(f"Warning: Expected a JSON array in {path}; leaving file unchanged.")
        return (0, 0)

    kept = []
    for entry in data:
        if not isinstance(entry, dict):
            continue
        file_field = str(entry.get("file", "")).replace("\\", "/")
        if not EXCLUDED_PREFIX_RE.match(file_field):
            kept.append(entry)

    if not kept:
        print(f"Warning: Filtering left 0 entries in {path}; keeping original file.")
        return (0, len(data))

    path.write_text(json.dumps(kept, indent=2) + "\n", encoding="utf-8")
    print(
        f"Filtered compile_commands.json: kept {len(kept)} of {len(data)} entries "
        "(dropped godot-cpp/ and thirdparty/)."
    )
    return (len(kept), len(data))


def normalize_remote_paths(content: str, remote_dir_win: str, remote_dir_tar: str, local_win: str) -> str:
    """Replace remote workspace paths in compile_commands.json text with local workspace paths."""
    local_tar = local_win.replace("\\", "/")
    remote_json_escaped = remote_dir_win.replace("\\", "\\\\")
    local_json_escaped = local_win.replace("\\", "\\\\")

    content = content.replace(remote_json_escaped, local_json_escaped)
    content = content.replace(remote_dir_tar, local_tar)
    content = content.replace(remote_dir_win, local_win)

    quad_backslashes = local_win.replace("\\", "\\\\\\\\")
    if quad_backslashes in content:
        content = content.replace(quad_backslashes, local_json_escaped)
    return content


def _ping_host(remote_host: str) -> bool:
    target = remote_host.split("@")[-1]
    if sys.platform == "win32":
        cmd = ["ping", "-n", "1", "-w", "1000", target]
    else:
        cmd = ["ping", "-c", "1", "-W", "1", target]
    res = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
    return res.returncode == 0


def _build_tar_excludes(workspace_root: Path) -> tuple[list[str], str]:
    excludes = [
        "--exclude=.git",
        "--exclude=.vscode",
        "--exclude=.codegraph",
        "--exclude=.opencode",
        "--exclude=.agents",
        "--exclude=.crewmate",
        "--exclude=.godot",
        "--exclude=godot-cpp",
        "--exclude=.env*",
        "--exclude=.sconsign*",
        "--exclude=*.obj",
        "--exclude=*.pdb",
        "--exclude=*.exp",
        "--exclude=*.lib",
        "--exclude=*.ilk",
        "--exclude=*.idb",
        "--exclude=src/gen/dspkg_encryption_key.h*",
        "--exclude=.keys",
        "--exclude=*.key",
        "--exclude=*.key.txt",
        f"--exclude=project/addons/directstorage_accelerator/bin/{ADDON_BINARY_STEM}*",
        "--exclude=project/addons/directstorage_accelerator/bin/~*",
        "--exclude=sync_manifest.tmp",
        "--exclude=./wavexecute_tasks",
    ]
    key_file_rel_win = ""
    raw_key_file = os.environ.get("DSPKG_ENCRYPTION_KEY_FILE", "")
    if raw_key_file:
        cand = Path(raw_key_file)
        if not cand.is_absolute():
            cand = (workspace_root / cand).resolve()
        else:
            cand = cand.resolve()
        try:
            rel = cand.relative_to(workspace_root.resolve())
        except ValueError:
            rel = None
        if rel is not None:
            key_file_rel_win = str(rel).replace("/", "\\")
            excludes.append("--exclude=" + str(rel).replace("\\", "/"))
    return excludes, key_file_rel_win


def run_local(workspace_root: Path, compile_commands_local: Path, start: float) -> int:
    print("[1/2] Generating compile_commands.json locally...")
    try:
        res = subprocess.run(
            ["scons", "platform=windows", "compiledb"],
            cwd=workspace_root,
            check=False,
        )
    except OSError as exc:
        print(f"Error: Failed to invoke scons locally: {exc}", file=sys.stderr)
        return 1

    if res.returncode != 0:
        print(f"Error: Local SCons invocation failed with exit code {res.returncode}.", file=sys.stderr)
        return res.returncode

    if not compile_commands_local.is_file():
        print(f"Error: compile_commands.json not found at {compile_commands_local}.", file=sys.stderr)
        return 1

    filter_compile_commands(compile_commands_local)
    elapsed = time.monotonic() - start
    print(f"[2/2] compile_commands.json generated locally successfully ({elapsed:.1f}s)!")
    return 0


def run_remote(
    workspace_root: Path,
    compile_commands_local: Path,
    env_path: Path | None,
    verbose: bool,
    start: float,
) -> int:
    if env_path is None:
        print(
            "Configuration file '.env' not found! Please ensure REMOTE_HOST and REMOTE_DIR are configured.",
            file=sys.stderr,
        )
        return 1

    remote_host = os.environ.get("REMOTE_HOST", "")
    remote_host_fallback = os.environ.get("REMOTE_HOST_FALLBACK", "")
    remote_dir = os.environ.get("REMOTE_DIR", "")
    if not remote_host or not remote_dir:
        print(f"Error: REMOTE_HOST or REMOTE_DIR missing from {env_path}.", file=sys.stderr)
        return 1

    remote_dir_win = remote_dir.replace("/", "\\")
    remote_dir_tar = remote_dir.replace("\\", "/")

    print("[1/5] Checking connectivity to remote host...")
    active_host: str | None = None
    if _ping_host(remote_host):
        active_host = remote_host
        _log_verbose(f"Connected to primary host ({active_host}).", verbose)
    elif remote_host_fallback and _ping_host(remote_host_fallback):
        active_host = remote_host_fallback
        _log_verbose(f"Primary unreachable, connected to fallback ({active_host}).", verbose)

    if active_host is None:
        print(
            f"Error: Neither primary ({remote_host}) nor fallback ({remote_host_fallback}) could be reached!",
            file=sys.stderr,
        )
        return 1

    print("[2/5] Syncing source files to remote host...")
    tar_excludes, key_file_rel_win = _build_tar_excludes(workspace_root)
    excludes_str = " ".join(tar_excludes)

    try:
        tar_cmd = (
            f'tar -czf - {excludes_str} . | '
            f'ssh -o BatchMode=yes -o ConnectTimeout=5 {active_host} "tar -xzf - -C {remote_dir_tar}"'
        )
        sync_res = subprocess.run(tar_cmd, shell=True, cwd=workspace_root, check=False)
        if sync_res.returncode != 0:
            print(
                f"Warning: Fast source sync returned code {sync_res.returncode}; "
                "continuing with remote database generation."
            )

        print("[3/5] Generating compilation database on remote host...")
        remote_marker = f"{remote_dir_win}\\compiledb.ok"
        subprocess.run(
            ["ssh", "-n", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", active_host, f'del /f /q "{remote_marker}" 2>nul'],
            check=False,
        )
        remote_cmd = f'cd /d "{remote_dir_win}" && call scons platform=windows compiledb && echo ok> "{remote_marker}"'
        subprocess.run(
            ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", active_host, remote_cmd],
            check=False,
        )
        marker_check = subprocess.run(
            ["ssh", "-n", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", active_host, f'type "{remote_marker}" >nul 2>nul'],
            check=False,
        )
        if marker_check.returncode != 0:
            print("Error: Remote SCons compiledb failed on remote host.", file=sys.stderr)
            return 1

        print("[4/5] Downloading compile_commands.json from remote host...")
        remote_compiledb_tar = f"{remote_dir_tar}/compile_commands.json"
        scp_res = subprocess.run(
            ["scp", "-4", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", f"{active_host}:{remote_compiledb_tar}", str(compile_commands_local)],
            check=False,
        )
        if scp_res.returncode != 0 or not compile_commands_local.is_file():
            print("Error: Failed to transfer compile_commands.json via SCP.", file=sys.stderr)
            return 1

        print("[5/5] Normalizing paths in compile_commands.json for local workspace...")
        content = compile_commands_local.read_text(encoding="utf-8")
        content = normalize_remote_paths(content, remote_dir_win, remote_dir_tar, str(workspace_root))
        compile_commands_local.write_text(content, encoding="utf-8")
        filter_compile_commands(compile_commands_local)

        elapsed = time.monotonic() - start
        print(f"compile_commands.json successfully created and configured at {compile_commands_local} ({elapsed:.1f}s)!")
        return 0
    finally:
        if active_host:
            header_win = f"{remote_dir_win}\\src\\gen\\dspkg_encryption_key.h"
            purge_targets = [f'"{header_win}*"', f'"{header_win}.tmp*"']
            if key_file_rel_win:
                purge_targets.append(f'"{remote_dir_win}\\{key_file_rel_win}"')
            subprocess.run(
                [
                    "ssh",
                    "-n",
                    "-o",
                    "BatchMode=yes",
                    "-o",
                    "ConnectTimeout=5",
                    active_host,
                    f"del /f /q {' '.join(purge_targets)} 2>nul",
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
            )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate compile_commands.json for clangd.")
    parser.add_argument("--local", action="store_true", help="Explicitly force local generation.")
    parser.add_argument("--remote", action="store_true", help="Offload generation to a remote host.")
    parser.add_argument("--verbose", action="store_true", help="Enable verbose logging.")
    args = parser.parse_args(argv)

    start = time.monotonic()
    workspace_root = Path(__file__).resolve().parent.parent
    compile_commands_local = workspace_root / "compile_commands.json"
    env_path = load_env_file(workspace_root)

    is_remote = args.remote or (
        not args.local and os.environ.get("REMOTE_BUILD", "").lower() in {"1", "true", "yes"}
    )
    if not is_remote:
        return run_local(workspace_root, compile_commands_local, start)
    return run_remote(workspace_root, compile_commands_local, env_path, args.verbose, start)


if __name__ == "__main__":
    sys.exit(main())
