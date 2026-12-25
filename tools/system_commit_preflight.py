#!/usr/bin/env python3
"""Cross-platform system memory headroom preflight for build runners.

Measures available commit headroom before a compile starts:

- Windows: GlobalMemoryStatusEx (commit limit = ullTotalPageFile, available
  commit = ullAvailPageFile).
- Linux: /proc/meminfo CommitLimit / Committed_AS, falling back to
  MemAvailable when commit accounting is unavailable.
- macOS: available-memory proxy from sysctl hw.memsize plus vm_stat. macOS has
  no Windows-style per-process commit limit, so this metric is warn-only.

Prints one JSON report to stdout. Exit code 0 means the preflight passed, was
warn-only (macOS available-memory proxy), was bypassed with --min-free-mb 0,
or could not measure the platform (fail-open). Exit code 1 means free commit
is below --min-free-mb on a hard-enforced platform.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import re
import subprocess
import sys
from pathlib import Path

MIB = 1024 * 1024


def normalize_platform(platform_name: str | None = None) -> str:
    value = (platform_name or sys.platform or "").lower()
    if value.startswith("win"):
        return "windows"
    if value.startswith("linux"):
        return "linux"
    if value == "darwin" or value.startswith("macos"):
        return "macos"
    return "unknown"


def _clamp_nonnegative(value: int) -> int:
    return max(0, int(value))


def _snapshot_payload(
    platform: str,
    metric: str,
    hard_enforced: bool,
    source: str,
    total_bytes: int | None,
    free_bytes: int | None,
    physical_total_bytes: int | None,
    physical_free_bytes: int | None,
) -> dict:
    if total_bytes is not None:
        total_bytes = _clamp_nonnegative(total_bytes)
    if free_bytes is not None:
        free_bytes = _clamp_nonnegative(free_bytes)
    if total_bytes is not None and free_bytes is not None:
        free_bytes = min(free_bytes, total_bytes)
    if physical_total_bytes is not None:
        physical_total_bytes = _clamp_nonnegative(physical_total_bytes)
    if physical_free_bytes is not None:
        physical_free_bytes = _clamp_nonnegative(physical_free_bytes)
    if physical_total_bytes is not None and physical_free_bytes is not None:
        physical_free_bytes = min(physical_free_bytes, physical_total_bytes)
    return {
        "platform": platform,
        "metric": metric,
        "hard_enforced": bool(hard_enforced),
        "source": source,
        "total_mb": None if total_bytes is None else int(total_bytes // MIB),
        "free_mb": None if free_bytes is None else int(free_bytes // MIB),
        "physical_total_mb": None if physical_total_bytes is None else int(physical_total_bytes // MIB),
        "physical_free_mb": None if physical_free_bytes is None else int(physical_free_bytes // MIB),
    }


def collect_windows_snapshot() -> dict | None:
    if normalize_platform() != "windows":
        return None

    class MEMORYSTATUSEX(ctypes.Structure):
        _fields_ = [
            ("dwLength", ctypes.c_uint32),
            ("dwMemoryLoad", ctypes.c_uint32),
            ("ullTotalPhys", ctypes.c_uint64),
            ("ullAvailPhys", ctypes.c_uint64),
            ("ullTotalPageFile", ctypes.c_uint64),
            ("ullAvailPageFile", ctypes.c_uint64),
            ("ullTotalVirtual", ctypes.c_uint64),
            ("ullAvailVirtual", ctypes.c_uint64),
            ("ullAvailExtendedVirtual", ctypes.c_uint64),
        ]

    status = MEMORYSTATUSEX()
    status.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
    try:
        kernel32 = ctypes.windll.kernel32
        kernel32.GlobalMemoryStatusEx.argtypes = [ctypes.POINTER(MEMORYSTATUSEX)]
        kernel32.GlobalMemoryStatusEx.restype = ctypes.c_int
        if not kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
            return None
    except Exception:
        return None
    return _snapshot_payload(
        "windows",
        "commit",
        True,
        "GlobalMemoryStatusEx",
        int(status.ullTotalPageFile),
        int(status.ullAvailPageFile),
        int(status.ullTotalPhys),
        int(status.ullAvailPhys),
    )


def parse_linux_meminfo(text: str) -> dict[str, int]:
    values: dict[str, int] = {}
    for line in text.splitlines():
        match = re.match(r"^([A-Za-z0-9_()]+):\s+(\d+)\s+kB\s*$", line)
        if match:
            values[match.group(1)] = int(match.group(2)) * 1024
    return values


def collect_linux_snapshot() -> dict | None:
    if normalize_platform() != "linux":
        return None
    try:
        text = Path("/proc/meminfo").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    info = parse_linux_meminfo(text)
    mem_total = info.get("MemTotal")
    mem_available = info.get("MemAvailable")
    if mem_available is None:
        mem_available = info.get("MemFree")
    commit_limit = info.get("CommitLimit")
    committed_as = info.get("Committed_AS")
    if commit_limit is not None and committed_as is not None and commit_limit > 0:
        return _snapshot_payload(
            "linux",
            "commit",
            True,
            "/proc/meminfo",
            commit_limit,
            max(0, commit_limit - committed_as),
            mem_total,
            mem_available,
        )
    if mem_total is not None and mem_available is not None:
        return _snapshot_payload(
            "linux",
            "available_memory",
            False,
            "/proc/meminfo fallback",
            mem_total,
            mem_available,
            mem_total,
            mem_available,
        )
    return None


def _run_command(args: list[str]) -> str | None:
    try:
        completed = subprocess.run(
            args,
            check=False,
            capture_output=True,
            text=True,
            timeout=5,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    if completed.returncode != 0:
        return None
    return completed.stdout


def parse_macos_vm_stat(text: str) -> dict[str, int | None]:
    result: dict[str, int | None] = {
        "page_size": 0,
        "pages_free": None,
        "pages_inactive": None,
        "pages_speculative": None,
        "pages_purgeable": None,
    }
    page_size_match = re.search(r"page size of (\d+) bytes", text)
    if page_size_match:
        result["page_size"] = int(page_size_match.group(1))
    labels = {
        "pages free": "pages_free",
        "pages inactive": "pages_inactive",
        "pages speculative": "pages_speculative",
        "pages purgeable": "pages_purgeable",
    }
    for line in text.splitlines():
        match = re.match(r"^(Pages [^:]+):\s+(\d+)\.?", line.strip())
        if not match:
            continue
        key = labels.get(match.group(1).lower())
        if key is not None:
            result[key] = int(match.group(2))
    return result


def collect_macos_snapshot() -> dict | None:
    if normalize_platform() != "macos":
        return None
    memsize_text = _run_command(["sysctl", "-n", "hw.memsize"])
    vm_stat_text = _run_command(["vm_stat"])
    if not memsize_text or not vm_stat_text:
        return None
    try:
        total_bytes = int(memsize_text.strip())
    except ValueError:
        return None
    stats = parse_macos_vm_stat(vm_stat_text)
    page_size = int(stats.get("page_size") or 0)
    if page_size <= 0:
        page_size_text = _run_command(["sysctl", "-n", "hw.pagesize"])
        try:
            page_size = int(page_size_text.strip()) if page_size_text else 0
        except ValueError:
            page_size = 0
    if page_size <= 0:
        return None
    pages_free = stats.get("pages_free")
    if pages_free is None:
        return None
    available_pages = 0
    for key in ("pages_free", "pages_inactive", "pages_speculative", "pages_purgeable"):
        value = stats.get(key)
        if value is not None:
            available_pages += int(value)
    free_bytes = available_pages * page_size
    return _snapshot_payload(
        "macos",
        "available_memory",
        False,
        "sysctl hw.memsize + vm_stat",
        total_bytes,
        free_bytes,
        total_bytes,
        free_bytes,
    )


def collect_snapshot(platform_name: str | None = None) -> dict | None:
    platform = normalize_platform(platform_name)
    if platform == "windows":
        return collect_windows_snapshot()
    if platform == "linux":
        return collect_linux_snapshot()
    if platform == "macos":
        return collect_macos_snapshot()
    return None


def evaluate_preflight(
    snapshot: dict | None,
    min_free_mb: int,
    warn_free_mb: int,
    *,
    platform_name: str | None = None,
) -> dict:
    min_free_mb = _clamp_nonnegative(min_free_mb)
    warn_free_mb = _clamp_nonnegative(warn_free_mb)
    platform = normalize_platform(platform_name)
    if snapshot is not None:
        platform = str(snapshot.get("platform", platform))
    if min_free_mb <= 0:
        return {
            "ok": True,
            "skipped": True,
            "bypassed": True,
            "warn": False,
            "hard_failure": False,
            "platform": platform,
            "metric": "unknown",
            "hard_enforced": False,
            "source": "",
            "free_mb": None,
            "total_mb": None,
            "physical_free_mb": None,
            "physical_total_mb": None,
            "used_pct": 0.0,
            "min_free_mb": 0,
            "warn_free_mb": warn_free_mb,
            "message": "System memory preflight bypassed (min-free-mb <= 0).",
        }
    if snapshot is None:
        return {
            "ok": True,
            "skipped": True,
            "bypassed": False,
            "warn": False,
            "hard_failure": False,
            "platform": platform,
            "metric": "unknown",
            "hard_enforced": False,
            "source": "",
            "free_mb": None,
            "total_mb": None,
            "physical_free_mb": None,
            "physical_total_mb": None,
            "used_pct": 0.0,
            "min_free_mb": min_free_mb,
            "warn_free_mb": warn_free_mb,
            "message": "System memory headroom could not be measured on this platform; preflight skipped.",
        }

    total_mb = int(snapshot.get("total_mb") or 0)
    free_mb = int(snapshot.get("free_mb") or 0)
    physical_total_mb = int(snapshot.get("physical_total_mb") or 0)
    physical_free_mb = int(snapshot.get("physical_free_mb") or 0)
    metric = str(snapshot.get("metric", "unknown"))
    hard_enforced = bool(snapshot.get("hard_enforced", False))
    effective_warn_mb = max(warn_free_mb, min_free_mb)
    used_pct = round(100.0 * (total_mb - free_mb) / total_mb, 1) if total_mb > 0 else 0.0
    metric_label = "commit" if metric == "commit" else "available memory"
    below_min = free_mb < min_free_mb
    hard_failure = below_min and hard_enforced
    below_warn = free_mb < effective_warn_mb
    warn = below_warn or (below_min and not hard_enforced)
    if hard_failure:
        message = (
            f"Low {metric_label} headroom on {platform}: {free_mb} MiB free of {total_mb} MiB, "
            f"below the {min_free_mb} MiB minimum. Close memory-heavy applications or increase "
            "system virtual memory/pagefile, then retry (or pass -MinFreeCommitMB 0 to bypass)."
        )
    elif below_min and not hard_enforced:
        message = (
            f"Low {metric_label} on {platform}: {free_mb} MiB free of {total_mb} MiB, below the "
            f"{min_free_mb} MiB guidance. This available-memory proxy is warn-only and will not block the build."
        )
    elif below_warn:
        message = (
            f"Low system {metric_label} headroom on {platform}: {free_mb} MiB free of {total_mb} MiB "
            f"(warning threshold {effective_warn_mb} MiB)."
        )
    else:
        message = (
            f"System {metric_label} headroom OK on {platform}: {free_mb} MiB free of {total_mb} MiB "
            f"({used_pct:.1f}% used)."
        )
    return {
        "ok": not hard_failure,
        "skipped": False,
        "bypassed": False,
        "warn": warn,
        "hard_failure": hard_failure,
        "platform": platform,
        "metric": metric,
        "hard_enforced": hard_enforced,
        "source": str(snapshot.get("source", "")),
        "free_mb": free_mb,
        "total_mb": total_mb,
        "physical_free_mb": physical_free_mb,
        "physical_total_mb": physical_total_mb,
        "used_pct": used_pct,
        "min_free_mb": min_free_mb,
        "warn_free_mb": effective_warn_mb,
        "message": message,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Check system memory/commit headroom before compiling.")
    parser.add_argument(
        "--min-free-mb",
        type=int,
        default=2048,
        help="Minimum free commit (or available-memory proxy on macOS) in MiB; 0 bypasses the preflight.",
    )
    parser.add_argument(
        "--warn-free-mb",
        type=int,
        default=4096,
        help="Warn when free headroom is below this MiB threshold.",
    )
    args = parser.parse_args(argv)
    snapshot = collect_snapshot() if args.min_free_mb > 0 else None
    report = evaluate_preflight(snapshot, args.min_free_mb, args.warn_free_mb)
    sys.stdout.write(json.dumps(report, ensure_ascii=True) + "\n")
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
