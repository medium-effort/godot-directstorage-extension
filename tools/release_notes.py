#!/usr/bin/env python3
"""Generate GitHub Release notes from the curated root CHANGELOG.md."""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from pack_addon import parse_plugin_cfg  # noqa: E402

ROOT = TOOLS_DIR.parents[0]
DEFAULT_PLUGIN_CFG = ROOT / "project" / "addons" / "directstorage_accelerator" / "plugin.cfg"
DEFAULT_REPO_URL = "https://github.com/medium-effort/godot-directstorage-extension"

HEADING_RE = re.compile(r"^## \[([^\]]+)\](?:\s*-\s*.*)?$")
LINK_DEF_RE = re.compile(r"^\[[^\]]+\]:\s+\S+")
SEMVER_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)$")

FIXED_FOOTER_TEMPLATE = """---

### Installation

1. Download `dsgd-<version>.zip` and extract `addons/directstorage_accelerator/` into your Godot 4.7 project's `addons/` folder.
2. On Windows, ensure **Project Settings > Rendering > Rendering Device > Driver.windows** is set to `d3d12` and restart the editor.
3. Enable **dsgd - Unofficial DirectStorage binding** in **Project Settings > Plugins**.
4. **Windows DirectStorage Runtime:** `dstorage.dll` and `dstoragecore.dll` are EULA-bound and not bundled in this archive. When enabling the plugin on Windows, use the **DirectStorage Runtime Manager** (**Project > Tools > dsgd Tools... (DirectStorage) > Manage DirectStorage Runtime...**) to review Microsoft's license and install the runtime DLLs.

### Assets & Verification

- `dsgd-<version>.zip`: Cross-platform addon archive (`addons/directstorage_accelerator/`).
- `dsgd-<version>.zip.sha256`: SHA-256 checksum for verifying the archive.

### License & Notice

Licensed under **MPL-2.0** (`LICENSE`), with the four shipped runtime GDScript helpers (`ds_runtime.gd`, `ds_preloader.gd`, `ds_batch_manager.gd`, `ds_dspkg_static.gd`) licensed under **MIT** (`LICENSE-MIT`).

*This is an independent, unofficial project and is not affiliated with, endorsed by, or sponsored by Microsoft. Microsoft and DirectStorage are trademarks of the Microsoft group of companies.*"""


def normalize_version(version: str) -> str:
    """Strip a single leading 'v' to match pack_addon.py version rules."""
    cleaned = version.strip()
    if not cleaned:
        raise RuntimeError("Version must not be empty")
    return cleaned[1:] if cleaned.startswith("v") else cleaned


def extract_changelog_section(changelog_text: str, version: str) -> str:
    """Extract the exact '## [<version>] - <date>' section from changelog_text.

    Stops at the next '## [' heading or at the trailing Markdown link-definition block.
    Fails closed if the section is missing or empty; never falls back to Unreleased.
    """
    normalized = normalize_version(version)
    if normalized.lower() == "unreleased":
        raise RuntimeError("Refusing to generate release notes from 'Unreleased'")

    lines = changelog_text.splitlines()
    start_idx: int | None = None
    for idx, line in enumerate(lines):
        match = HEADING_RE.match(line.strip())
        if match and match.group(1).strip() == normalized:
            start_idx = idx
            break

    if start_idx is None:
        raise RuntimeError(f"Changelog section for version '{normalized}' not found")

    end_idx = len(lines)
    for idx in range(start_idx + 1, len(lines)):
        stripped = lines[idx].strip()
        if HEADING_RE.match(stripped) or LINK_DEF_RE.match(stripped):
            end_idx = idx
            break

    section_lines = lines[start_idx:end_idx]
    while section_lines and not section_lines[-1].strip():
        section_lines.pop()

    body_lines = [line for line in section_lines[1:] if line.strip()]
    if not body_lines:
        raise RuntimeError(f"Changelog section for version '{normalized}' is empty")

    return "\n".join(section_lines)


def extract_previous_minor_sections(changelog_text: str, version: str) -> list[tuple[str, str]]:
    """Return earlier (ver, section) entries from the same major.minor line, newest first.

    Returns an empty list for '.0' releases or non-plain major.minor.patch versions.
    """
    normalized = normalize_version(version)
    ver_match = SEMVER_RE.match(normalized)
    if not ver_match:
        return []

    major, minor, patch = (int(part) for part in ver_match.groups())
    if patch == 0:
        return []

    matches: list[tuple[int, str, str]] = []
    seen: set[str] = set()
    for line in changelog_text.splitlines():
        heading_match = HEADING_RE.match(line.strip())
        if not heading_match:
            continue
        candidate = heading_match.group(1).strip()
        if candidate in seen:
            continue
        cand_match = SEMVER_RE.match(candidate)
        if not cand_match:
            continue
        cand_major, cand_minor, cand_patch = (int(part) for part in cand_match.groups())
        if cand_major == major and cand_minor == minor and cand_patch < patch:
            seen.add(candidate)
            matches.append((cand_patch, candidate, extract_changelog_section(changelog_text, candidate)))

    matches.sort(key=lambda item: item[0], reverse=True)
    return [(candidate, section) for _, candidate, section in matches]


def render_release_notes(
    changelog_text: str,
    version: str,
    previous_tag: str,
    plugin_cfg_path: Path = DEFAULT_PLUGIN_CFG,
    repo_url: str = DEFAULT_REPO_URL,
) -> str:
    """Validate version against plugin.cfg and render the complete GitHub Release body."""
    normalized = normalize_version(version)
    prev = previous_tag.strip()
    if not prev:
        raise RuntimeError("Previous tag must not be empty")

    cfg = parse_plugin_cfg(plugin_cfg_path)
    plugin_version = cfg.get("version", "").strip()
    if not plugin_version:
        raise RuntimeError(f"plugin.cfg is missing a 'version' value: {plugin_cfg_path}")
    if normalized != plugin_version:
        raise RuntimeError(
            f"Version mismatch: requested '{normalized}' != plugin.cfg version '{plugin_version}'"
        )

    section = extract_changelog_section(changelog_text, normalized)
    previous_sections = extract_previous_minor_sections(changelog_text, normalized)
    footer = FIXED_FOOTER_TEMPLATE.replace("<version>", normalized)
    base_url = repo_url.rstrip("/")
    full_changelog = f"**Full Changelog**: {base_url}/compare/{prev}...v{normalized}"

    if previous_sections:
        ver_match = SEMVER_RE.match(normalized)
        assert ver_match is not None
        major, minor = ver_match.group(1), ver_match.group(2)
        ver_list = ", ".join(ver for ver, _ in previous_sections)
        inner = "\n\n".join(sec for _, sec in previous_sections)
        previous_block = (
            f"<details>\n"
            f"<summary>Previous changes in {major}.{minor}.x ({ver_list})</summary>\n\n"
            f"{inner}\n\n"
            f"</details>"
        )
        return f"{section}\n\n{previous_block}\n\n{footer}\n\n{full_changelog}\n"

    return f"{section}\n\n{footer}\n\n{full_changelog}\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate GitHub Release notes from the curated root CHANGELOG.md."
    )
    parser.add_argument(
        "--changelog",
        type=Path,
        required=True,
        help="Path to the root CHANGELOG.md file.",
    )
    parser.add_argument(
        "--version",
        type=str,
        required=True,
        help="Release version (leading 'v' is stripped; must match plugin.cfg).",
    )
    parser.add_argument(
        "--previous-tag",
        type=str,
        required=True,
        help="Previous release tag for the Full Changelog compare link (e.g. v1.1.0).",
    )
    parser.add_argument(
        "--output",
        type=Path,
        required=True,
        help="Destination path for the rendered Markdown release notes.",
    )
    parser.add_argument(
        "--plugin-cfg",
        type=Path,
        default=DEFAULT_PLUGIN_CFG,
        help="Optional path to plugin.cfg for version validation.",
    )
    parser.add_argument(
        "--repo-url",
        type=str,
        default=DEFAULT_REPO_URL,
        help="Repository base URL for the Full Changelog compare link.",
    )
    args = parser.parse_args(argv)

    if not args.changelog.is_file():
        raise RuntimeError(f"Missing changelog file: {args.changelog}")

    changelog_text = args.changelog.read_text(encoding="utf-8")
    rendered = render_release_notes(
        changelog_text=changelog_text,
        version=args.version,
        previous_tag=args.previous_tag,
        plugin_cfg_path=args.plugin_cfg,
        repo_url=args.repo_url,
    )

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(rendered, encoding="utf-8", newline="\n")
    print(f"release_notes.py PASSED: {args.output} (version={normalize_version(args.version)})")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RuntimeError as exc:
        print(f"release_notes.py FAILED: {exc}", file=sys.stderr)
        sys.exit(1)
