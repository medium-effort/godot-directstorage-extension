#!/usr/bin/env python3
"""Package the DirectStorage GDExtension addon into a distributable zip archive."""

from __future__ import annotations

import argparse
import hashlib
import re
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ADDON_SRC = ROOT / "project" / "addons" / "directstorage_accelerator"
ARCHIVE_PREFIX = "addons/directstorage_accelerator"

CANONICAL_BINARIES = (
    "dsgd_64.debug.dll",
    "dsgd_64.dll",
    "dsgd_arm64.debug.dll",
    "dsgd_arm64.dll",
    "libdsgd_64.debug.so",
    "libdsgd_64.so",
    "libdsgd_64.debug.dylib",
    "libdsgd_64.dylib",
)

TARGETS = ("github", "asset-store")

COMMON_REQUIRED_ADDON_FILES = (
    "directstorage_accelerator.gdextension",
    "directstorage_accelerator.gdextension.uid",
    "plugin.cfg",
    "README.md",
    "LICENSE",
    "LICENSE-MIT",
    "THIRD_PARTY_NOTICES.txt",
    "runtime_versions.json",
)
GITHUB_ONLY_REQUIRED_FILES = (".gitignore",)

FORBIDDEN_DIR_NAMES = frozenset({
    "bin",
    ".migration_backup",
    ".versions",
    "__pycache__",
    "__macosx",
    ".github",
})

FORBIDDEN_FILE_NAMES = frozenset({
    "dstorage.dll",
    "dstoragecore.dll",
    "build_manifest.json",
    ".runtime.json",
    ".pending.json",
    "packages.config",
    "thumbs.db",
    ".ds_store",
})

ASSET_STORE_ONLY_FORBIDDEN_FILE_NAMES = frozenset({".gitignore", ".gitattributes"})

FORBIDDEN_EXTENSIONS = frozenset({
    ".pdb",
    ".ilk",
    ".exp",
    ".lib",
    ".old",
    ".nupkg",
    ".nuspec",
    ".exe",
    ".bat",
    ".cmd",
    ".ps1",
    ".sh",
    ".msi",
})

KEYED_TAG_RE = re.compile(rb"dspkg-key-id=(?!none\b)[0-9a-fA-F]+")
KEYLESS_TAG = b"dspkg-key-id=none"
SECTION_RE = re.compile(r"^\s*\[([^\]]+)\]\s*$")
QUOTED_RE = re.compile(r'"([^",:]+)"')
COPYRIGHT_LINE_RE = re.compile(r"^Copyright\b.*\b20\d{2}\b.*\S+", re.IGNORECASE | re.MULTILINE)
MANIFEST_ARCNAME = f"{ARCHIVE_PREFIX}/directstorage_accelerator.gdextension"


def parse_plugin_cfg(cfg_path: Path) -> dict[str, str]:
    """Parse key=value pairs from plugin.cfg."""
    if not cfg_path.is_file():
        raise RuntimeError(f"Missing plugin.cfg: {cfg_path}")
    values: dict[str, str] = {}
    for raw_line in cfg_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith("["):
            continue
        if "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if len(val) >= 2 and val[0] == '"' and val[-1] == '"':
            val = val[1:-1]
        values[key] = val
    return values


def verify_keyless_binary(bin_path: Path) -> None:
    """Fail closed if a binary is empty, missing the keyless tag, or carries a baked key."""
    data = bin_path.read_bytes()
    if not data:
        raise RuntimeError(f"Binary is empty: {bin_path}")
    if KEYED_TAG_RE.search(data):
        raise RuntimeError(f"Binary contains a baked encryption key tag (refusing to pack): {bin_path}")
    if KEYLESS_TAG not in data:
        raise RuntimeError(f"Binary is missing required keyless tag 'dspkg-key-id=none': {bin_path}")


def required_files_for(target: str) -> tuple[str, ...]:
    """Required addon files for the selected packaging target."""
    if target == "github":
        return COMMON_REQUIRED_ADDON_FILES + GITHUB_ONLY_REQUIRED_FILES
    return COMMON_REQUIRED_ADDON_FILES


def manifest_sections(manifest_text: str) -> set[str]:
    """Return the lowercased section names present in a manifest."""
    sections: set[str] = set()
    for line in manifest_text.splitlines():
        match = SECTION_RE.match(line)
        if match:
            sections.add(match.group(1).strip().lower())
    return sections


def strip_gdextension_dependencies(manifest_text: str) -> str:
    """Return a manifest copy with [dependencies] removed, preserving every other line."""
    section_counts: dict[str, int] = {}
    current = ""
    kept: list[str] = []
    for line in manifest_text.splitlines():
        match = SECTION_RE.match(line)
        if match:
            current = match.group(1).strip().lower()
            section_counts.setdefault(current, 0)
            if current != "dependencies":
                kept.append(line)
            continue
        if current == "dependencies":
            continue
        kept.append(line)
        if current and line.strip() and not line.lstrip().startswith(";"):
            section_counts[current] += 1
    for section in ("configuration", "libraries"):
        if section_counts.get(section, 0) == 0:
            raise RuntimeError(f"Manifest has no usable [{section}] section after stripping dependencies")
    return "\n".join(kept).rstrip("\n") + "\n"


def parse_gdextension_shared_libs(manifest_text: str) -> tuple[set[str], set[str]]:
    """Return (library paths, dependency paths) declared in a manifest."""
    libraries: set[str] = set()
    dependencies: set[str] = set()
    current = ""
    for line in manifest_text.splitlines():
        match = SECTION_RE.match(line)
        if match:
            current = match.group(1).strip().lower()
            continue
        if "=" not in line:
            continue
        values = [value for value in QUOTED_RE.findall(line) if value.startswith("bin/")]
        if current == "libraries":
            libraries.update(values)
        elif current == "dependencies":
            dependencies.update(values)
    return libraries, dependencies


def is_forbidden_addon_path(rel_parts: tuple[str, ...], target: str = "github") -> bool:
    """Return True if an addon-relative path must be excluded from the zip."""
    if any(part in FORBIDDEN_DIR_NAMES for part in rel_parts[:-1]):
        return True
    name = rel_parts[-1]
    lower_name = name.lower()
    if lower_name in FORBIDDEN_FILE_NAMES:
        return True
    if target == "asset-store" and lower_name in ASSET_STORE_ONLY_FORBIDDEN_FILE_NAMES:
        return True
    if name.startswith("~"):
        return True
    if Path(lower_name).suffix in FORBIDDEN_EXTENSIONS:
        return True
    return False


def _git_tracked_addon_files(addon_dir: Path) -> list[Path] | None:
    """Return sorted git-tracked file paths under addon_dir, or None outside a git work tree."""
    probe = subprocess.run(
        ["git", "-C", str(ROOT), "rev-parse", "--is-inside-work-tree"],
        capture_output=True,
        text=True,
        check=False,
    )
    if probe.returncode != 0 or probe.stdout.strip().lower() != "true":
        return None

    rel_addon = addon_dir.relative_to(ROOT).as_posix()
    res = subprocess.run(
        ["git", "-C", str(ROOT), "ls-files", "-z", "--", rel_addon],
        capture_output=True,
        check=True,
    )
    paths: list[Path] = []
    for raw_rel in res.stdout.split(b"\x00"):
        if not raw_rel:
            continue
        rel_str = raw_rel.decode("utf-8")
        paths.append(ROOT / rel_str)
    return sorted(paths)


def collect_addon_entries(addon_dir: Path, target: str = "github") -> list[tuple[Path, str]]:
    """Collect tracked non-binary addon files and their archive paths."""
    if not addon_dir.is_dir():
        raise RuntimeError(f"Addon directory not found: {addon_dir}")

    tracked = _git_tracked_addon_files(addon_dir)
    candidates = tracked if tracked is not None else sorted(addon_dir.rglob("*"))

    entries: list[tuple[Path, str]] = []
    for path in candidates:
        if not path.is_file():
            continue
        rel = path.relative_to(addon_dir)
        if is_forbidden_addon_path(rel.parts, target):
            continue
        arcname = f"{ARCHIVE_PREFIX}/{rel.as_posix()}"
        entries.append((path, arcname))

    present_rels = {
        path.relative_to(addon_dir).as_posix()
        for path, _ in entries
    }
    missing_required = [req for req in required_files_for(target) if req not in present_rels]
    if missing_required:
        raise RuntimeError(f"Missing required addon file(s): {', '.join(missing_required)}")
    return entries


def collect_binary_entries(binaries_dir: Path, allow_partial: bool) -> list[tuple[Path, str]]:
    """Collect and validate canonical binaries from binaries_dir."""
    if not binaries_dir.is_dir():
        raise RuntimeError(f"Binaries directory not found: {binaries_dir}")

    entries: list[tuple[Path, str]] = []
    missing: list[str] = []
    for name in CANONICAL_BINARIES:
        candidate = binaries_dir / name
        if candidate.is_file():
            verify_keyless_binary(candidate)
            entries.append((candidate, f"{ARCHIVE_PREFIX}/bin/{name}"))
        else:
            missing.append(name)

    if missing and not allow_partial:
        raise RuntimeError(
            "Missing canonical binary/binaries for release pack: "
            + ", ".join(missing)
        )
    if not entries:
        raise RuntimeError(f"No canonical binaries found in {binaries_dir}")
    return entries


def audit_zip(
    zip_path: Path,
    expected_binaries: list[str],
    *,
    target: str = "github",
    allow_partial: bool = False,
) -> None:
    """Re-open the generated zip and audit its layout, manifest, and exclusions."""
    with zipfile.ZipFile(zip_path, "r") as zf:
        names = zf.namelist()
        if not names:
            raise RuntimeError(f"Zip audit failed: archive is empty ({zip_path})")

        name_set = set(names)
        forbidden_dirs = FORBIDDEN_DIR_NAMES - {"bin"}
        expected_binary_names = {Path(binary).name for binary in expected_binaries}
        for name in names:
            if not name.startswith(f"{ARCHIVE_PREFIX}/"):
                raise RuntimeError(f"Zip audit failed: entry outside {ARCHIVE_PREFIX}/: {name}")
            rel = name[len(ARCHIVE_PREFIX) + 1:]
            parts = tuple(rel.split("/"))
            if parts[0] == "bin" and (len(parts) != 2 or parts[1] not in CANONICAL_BINARIES):
                raise RuntimeError(f"Zip audit failed: non-canonical entry in bin/: {name}")
            if any(part.lower() in forbidden_dirs for part in parts[:-1]):
                raise RuntimeError(f"Zip audit failed: forbidden directory in entry: {name}")
            base = parts[-1]
            lower_base = base.lower()
            forbidden_file = lower_base in FORBIDDEN_FILE_NAMES or (
                target == "asset-store" and lower_base in ASSET_STORE_ONLY_FORBIDDEN_FILE_NAMES
            )
            if forbidden_file:
                raise RuntimeError(f"Zip audit failed: forbidden file in archive: {name}")
            if base.startswith("~") or Path(lower_base).suffix in FORBIDDEN_EXTENSIONS:
                raise RuntimeError(f"Zip audit failed: forbidden artifact in archive: {name}")

        for req in required_files_for(target):
            expected = f"{ARCHIVE_PREFIX}/{req}"
            if expected not in name_set:
                raise RuntimeError(f"Zip audit failed: missing required entry {expected}")

        for bin_arcname in expected_binaries:
            if bin_arcname not in name_set:
                raise RuntimeError(f"Zip audit failed: missing expected binary {bin_arcname}")
            info = zf.getinfo(bin_arcname)
            if info.file_size <= 0:
                raise RuntimeError(f"Zip audit failed: zero-byte binary {bin_arcname}")

        if MANIFEST_ARCNAME not in name_set:
            raise RuntimeError(f"Zip audit failed: missing manifest {MANIFEST_ARCNAME}")
        manifest_text = zf.read(MANIFEST_ARCNAME).decode("utf-8", errors="replace")
        libraries, dependencies = parse_gdextension_shared_libs(manifest_text)
        if target == "asset-store":
            if "dependencies" in manifest_sections(manifest_text) or dependencies:
                raise RuntimeError("Zip audit failed: asset-store manifest still declares [dependencies]")
            for license_name, header in (
                ("LICENSE", "Mozilla Public License Version 2.0"),
                ("LICENSE-MIT", "MIT License"),
            ):
                license_arcname = f"{ARCHIVE_PREFIX}/{license_name}"
                text = zf.read(license_arcname).decode("utf-8", errors="replace")
                if header not in text or not COPYRIGHT_LINE_RE.search(text):
                    raise RuntimeError(f"Zip audit failed: {license_name} lacks a license header or copyright statement")
        for library in sorted(libraries):
            library_arcname = f"{ARCHIVE_PREFIX}/{library}"
            info = zf.getinfo(library_arcname) if library_arcname in name_set else None
            if allow_partial and info is None and Path(library).name not in expected_binary_names:
                continue
            if info is None:
                raise RuntimeError(f"Zip audit failed: missing library declared in manifest: {library_arcname}")
            if info.file_size <= 0:
                raise RuntimeError(f"Zip audit failed: zero-byte library declared in manifest: {library_arcname}")


def write_sha256_file(zip_path: Path) -> Path:
    """Compute SHA-256 of zip_path and write <zip_path>.sha256."""
    digest = hashlib.sha256()
    with zip_path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            digest.update(chunk)
    sha_path = Path(f"{zip_path}.sha256")
    sha_path.write_text(f"{digest.hexdigest()}  {zip_path.name}\n", encoding="utf-8")
    return sha_path


def main() -> int:
    parser = argparse.ArgumentParser(description="Package the DirectStorage GDExtension addon.")
    parser.add_argument(
        "--target",
        choices=TARGETS,
        default="github",
        help="Packaging target: github (default) keeps dependencies and gitignore; asset-store strips both.",
    )
    parser.add_argument(
        "--binaries-dir",
        type=Path,
        default=ADDON_SRC / "bin",
        help="Directory containing collected platform binaries (default: project/addons/directstorage_accelerator/bin).",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=None,
        help="Output .zip path (default: dist/dsgd-<version>.zip).",
    )
    parser.add_argument(
        "--version",
        type=str,
        default=None,
        help="Optional version string; if provided, must match plugin.cfg version (leading 'v' is stripped).",
    )
    parser.add_argument(
        "--allow-partial",
        action="store_true",
        help="Allow packing a subset of the 8 canonical binaries (for local single-OS smoke tests).",
    )
    parser.add_argument(
        "--write-sha256",
        action="store_true",
        help="Write <output>.sha256 alongside the zip archive.",
    )
    args = parser.parse_args()

    cfg = parse_plugin_cfg(ADDON_SRC / "plugin.cfg")
    plugin_version = cfg.get("version", "").strip()
    if not plugin_version:
        raise RuntimeError("plugin.cfg is missing a 'version' value")

    icon_rel = cfg.get("icon", "").strip()
    if icon_rel and not (ADDON_SRC / icon_rel).is_file():
        raise RuntimeError(f"plugin.cfg icon path does not exist: {ADDON_SRC / icon_rel}")

    if args.version is not None:
        normalized = args.version[1:] if args.version.startswith("v") else args.version
        if normalized != plugin_version:
            raise RuntimeError(
                f"Version mismatch: requested '{normalized}' != plugin.cfg version '{plugin_version}'"
            )

    if args.output is not None:
        output_path: Path = args.output
    elif args.target == "asset-store":
        output_path = ROOT / "dist" / "asset-store" / f"dsgd-{plugin_version}-asset-store.zip"
    else:
        output_path = ROOT / "dist" / f"dsgd-{plugin_version}.zip"
    output_path.parent.mkdir(parents=True, exist_ok=True)

    addon_entries = collect_addon_entries(ADDON_SRC, args.target)
    binary_entries = collect_binary_entries(args.binaries_dir, allow_partial=args.allow_partial)
    all_entries = sorted(addon_entries + binary_entries, key=lambda item: item[1])

    with zipfile.ZipFile(output_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for src_path, arcname in all_entries:
            if args.target == "asset-store" and arcname == MANIFEST_ARCNAME:
                manifest_text = strip_gdextension_dependencies(src_path.read_text(encoding="utf-8"))
                info = zipfile.ZipInfo(arcname, date_time=(1980, 1, 1, 0, 0, 0))
                info.compress_type = zipfile.ZIP_DEFLATED
                info.external_attr = (src_path.stat().st_mode & 0xFFFF) << 16
                zf.writestr(info, manifest_text.encode("utf-8"))
            else:
                zf.write(src_path, arcname)

    audit_zip(
        output_path,
        [arc for _, arc in binary_entries],
        target=args.target,
        allow_partial=args.allow_partial,
    )

    sha_msg = ""
    if args.write_sha256:
        sha_path = write_sha256_file(output_path)
        sha_msg = f" + {sha_path}"

    print(
        f"pack_addon.py PASSED: {output_path}{sha_msg} "
        f"({len(addon_entries)} addon files, {len(binary_entries)}/{len(CANONICAL_BINARIES)} binaries)"
    )
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RuntimeError as exc:
        print(f"pack_addon.py FAILED: {exc}", file=sys.stderr)
        sys.exit(1)
