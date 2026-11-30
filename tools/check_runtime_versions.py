#!/usr/bin/env python3
"""Cross-check the addon's built-in runtime package pin against runtime_versions.json."""

import argparse
import json
import re
import sys
from pathlib import Path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo-root", default="")
    args = ap.parse_args()

    repo_root = Path(args.repo_root) if args.repo_root else Path(__file__).resolve().parent.parent
    repo_root = repo_root.resolve()

    manifest_path = repo_root / "project" / "addons" / "directstorage_accelerator" / "runtime_versions.json"
    installer_path = repo_root / "project" / "addons" / "directstorage_accelerator" / "scripts" / "ds_runtime_installer.gd"
    baseline_key = "1.3.0"

    for p in (manifest_path, installer_path):
        if not p.is_file():
            print(f"[runtime-versions] FAILED: required file missing: {p}", file=sys.stderr)
            return 1

    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (json.JSONDecodeError, OSError) as e:
        print(f"[runtime-versions] FAILED: runtime_versions.json is not valid JSON: {e}", file=sys.stderr)
        return 1

    entries = list(manifest.items()) if isinstance(manifest, dict) else []
    if not entries:
        print("[runtime-versions] FAILED: runtime_versions.json has no package entries.", file=sys.stderr)
        return 1

    problems = []
    for name, pkg in entries:
        url = str(pkg.get("url", "") or "")
        sha512 = str(pkg.get("sha512", "") or "")
        size = pkg.get("size", 0)
        try:
            size = int(size)
        except (TypeError, ValueError):
            size = 0

        if not url or not url.lower().startswith("https://"):
            problems.append(f"'{name}' has no https download URL.")
        if not sha512:
            problems.append(f"'{name}' has no sha512 (the only integrity check before extraction).")
        if size <= 0:
            problems.append(f"'{name}' has no positive size.")

    baseline_entry = next((e for e in entries if e[0] == baseline_key), None)
    if baseline_entry is None:
        problems.append(f"runtime_versions.json has no '{baseline_key}' entry; the build baseline must always be present.")

    # Built-in fallback in installer
    installer_text = installer_path.read_text(encoding="utf-8")
    pattern = re.compile(r'"' + re.escape(baseline_key) + r'"\s*:\s*\{(?P<body>[^}]*)\}')
    m = pattern.search(installer_text)
    if not m:
        problems.append(f"ds_runtime_installer.gd has no '{baseline_key}' entry in FALLBACK_VERSIONS.")
    else:
        body = m.group("body")
        url_m = re.search(r'"url"\s*:\s*"([^"]+)"', body)
        sha_m = re.search(r'"sha512"\s*:\s*"([^"]+)"', body)
        size_m = re.search(r'"size"\s*:\s*(\d+)', body)
        if not (url_m and sha_m and size_m):
            problems.append(f"ds_runtime_installer.gd's '{baseline_key}' fallback is missing url, sha512 or size.")
        elif baseline_entry is not None:
            bname, bpkg = baseline_entry
            if url_m.group(1) != str(bpkg.get("url", "")):
                problems.append(f"'{baseline_key}' url differs: manifest={bpkg.get('url')} code={url_m.group(1)}")
            if sha_m.group(1) != str(bpkg.get("sha512", "")):
                problems.append(f"'{baseline_key}' sha512 differs between runtime_versions.json and ds_runtime_installer.gd.")
            if int(size_m.group(1)) != int(bpkg.get("size", 0)):
                problems.append(f"'{baseline_key}' size differs: manifest={bpkg.get('size')} code={size_m.group(1)}")

    if problems:
        print(f"[runtime-versions] FAILED: {len(problems)} problem(s).", file=sys.stderr)
        for p in problems:
            print(f"  - {p}", file=sys.stderr)
        return 1

    known = ", ".join(n for n, _ in entries)
    print(f"[runtime-versions] OK: {len(entries)} package(s) [{known}]; '{baseline_key}' matches the built-in fallback.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
