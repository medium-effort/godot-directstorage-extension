#!/usr/bin/env python3
"""Unit tests for tools/release_notes.py."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import release_notes  # noqa: E402

SAMPLE_CHANGELOG = """# Changelog

All notable changes to this project will be documented in this file.

## [Unreleased]

### Added

- Unreleased feature that must never appear in tagged notes.

## [1.2.0] - 2026-12-20

### Added

- Boot-prefix prewarm sequence support.
- Per-scene prewarm diagnostics.

### Fixed

- Fixed something subtle.

## [1.1.0] - 2026-12-09

### Added

- Earlier release entry.

## [1.0.0] - 2026-11-28

### Added

- Initial release.

[Unreleased]: https://github.com/example/repo/compare/v1.2.0...HEAD
[1.2.0]: https://github.com/example/repo/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/example/repo/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/example/repo/releases/tag/v1.0.0
"""


class ReleaseNotesTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.plugin_cfg = self.root / "plugin.cfg"
        self.plugin_cfg.write_text(
            '[plugin]\nname="dsgd"\nversion="1.2.0"\n',
            encoding="utf-8",
        )
        self.changelog = self.root / "CHANGELOG.md"
        self.changelog.write_text(SAMPLE_CHANGELOG, encoding="utf-8")

    def tearDown(self) -> None:
        self.temp.cleanup()

    def test_extracts_known_section_and_stops_at_next_heading(self) -> None:
        section = release_notes.extract_changelog_section(SAMPLE_CHANGELOG, "1.2.0")
        expected = "\n".join(
            [
                "## [1.2.0] - 2026-12-20",
                "",
                "### Added",
                "",
                "- Boot-prefix prewarm sequence support.",
                "- Per-scene prewarm diagnostics.",
                "",
                "### Fixed",
                "",
                "- Fixed something subtle.",
            ]
        )
        self.assertEqual(section, expected)
        self.assertNotIn("Earlier release entry", section)
        self.assertNotIn("Unreleased feature", section)

    def test_stops_before_trailing_link_definitions(self) -> None:
        section = release_notes.extract_changelog_section(SAMPLE_CHANGELOG, "1.0.0")
        self.assertEqual(section, "## [1.0.0] - 2026-11-28\n\n### Added\n\n- Initial release.")
        self.assertNotIn("[Unreleased]:", section)
        self.assertNotIn("[1.0.0]:", section)

    def test_renders_fixed_block_and_full_changelog_link(self) -> None:
        rendered = release_notes.render_release_notes(
            changelog_text=SAMPLE_CHANGELOG,
            version="v1.2.0",
            previous_tag="v1.1.0",
            plugin_cfg_path=self.plugin_cfg,
            repo_url="https://github.com/medium-effort/godot-directstorage-extension",
        )
        self.assertTrue(rendered.startswith("## [1.2.0] - 2026-12-20\n"))
        self.assertNotIn("<version>", rendered)
        self.assertNotIn("Unreleased feature", rendered)
        self.assertIn("\n---\n\n### Installation\n", rendered)
        self.assertIn("1. Download `dsgd-1.2.0.zip`", rendered)
        self.assertIn("- `dsgd-1.2.0.zip`: Cross-platform addon archive", rendered)
        self.assertIn("- `dsgd-1.2.0.zip.sha256`: SHA-256 checksum", rendered)
        self.assertIn("### License & Notice", rendered)
        full_changelog = (
            "**Full Changelog**: "
            "https://github.com/medium-effort/godot-directstorage-extension/compare/v1.1.0...v1.2.0"
        )
        self.assertTrue(rendered.endswith(full_changelog + "\n"))
        self.assertGreater(rendered.index(full_changelog), rendered.index("### License & Notice"))

    def test_fails_on_missing_version_and_never_uses_unreleased(self) -> None:
        self.plugin_cfg.write_text('[plugin]\nversion="9.9.9"\n', encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "not found"):
            release_notes.render_release_notes(
                changelog_text=SAMPLE_CHANGELOG,
                version="9.9.9",
                previous_tag="v1.2.0",
                plugin_cfg_path=self.plugin_cfg,
            )

    def test_fails_on_unreleased_version_request(self) -> None:
        self.plugin_cfg.write_text('[plugin]\nversion="Unreleased"\n', encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "Unreleased"):
            release_notes.render_release_notes(
                changelog_text=SAMPLE_CHANGELOG,
                version="Unreleased",
                previous_tag="v1.2.0",
                plugin_cfg_path=self.plugin_cfg,
            )

    def test_fails_on_empty_section(self) -> None:
        empty_changelog = "## [1.2.0] - 2026-12-20\n\n\n## [1.1.0] - 2026-12-09\n\n- Old.\n"
        with self.assertRaisesRegex(RuntimeError, "empty"):
            release_notes.render_release_notes(
                changelog_text=empty_changelog,
                version="1.2.0",
                previous_tag="v1.1.0",
                plugin_cfg_path=self.plugin_cfg,
            )

    def test_fails_on_plugin_cfg_version_mismatch(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "Version mismatch"):
            release_notes.render_release_notes(
                changelog_text=SAMPLE_CHANGELOG,
                version="1.1.0",
                previous_tag="v1.0.1",
                plugin_cfg_path=self.plugin_cfg,
            )

    def test_cli_writes_output_file(self) -> None:
        output = self.root / "dist" / "release-notes.md"
        rc = release_notes.main(
            [
                "--changelog",
                str(self.changelog),
                "--version",
                "v1.2.0",
                "--previous-tag",
                "v1.1.0",
                "--output",
                str(output),
                "--plugin-cfg",
                str(self.plugin_cfg),
            ]
        )
        self.assertEqual(rc, 0)
        self.assertTrue(output.is_file())
        content = output.read_text(encoding="utf-8")
        self.assertIn("dsgd-1.2.0.zip", content)
        self.assertNotIn("<version>", content)
        self.assertNotIn("<details>", content)

    def test_patch_release_includes_collapsed_previous_minor_sections(self) -> None:
        patch_changelog = """# Changelog

## [Unreleased]

### Added

- Must stay excluded.

## [1.2.2] - 2026-12-26

### Fixed

- Second patch fix.

## [1.2.1] - 2026-12-24

### Fixed

- First patch fix.

## [1.2.0] - 2026-12-20

### Added

- Minor release feature.

## [1.1.0] - 2026-12-09

### Added

- Older minor release entry.

[Unreleased]: https://github.com/example/repo/compare/v1.2.2...HEAD
[1.2.2]: https://github.com/example/repo/compare/v1.2.1...v1.2.2
[1.2.1]: https://github.com/example/repo/compare/v1.2.0...v1.2.1
[1.2.0]: https://github.com/example/repo/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/example/repo/compare/v1.0.0...v1.1.0
"""
        self.plugin_cfg.write_text('[plugin]\nname="dsgd"\nversion="1.2.2"\n', encoding="utf-8")
        rendered = release_notes.render_release_notes(
            changelog_text=patch_changelog,
            version="v1.2.2",
            previous_tag="v1.2.1",
            plugin_cfg_path=self.plugin_cfg,
            repo_url="https://github.com/medium-effort/godot-directstorage-extension",
        )
        self.assertTrue(rendered.startswith("## [1.2.2] - 2026-12-26\n"))
        self.assertIn(
            "<details>\n<summary>Previous changes in 1.2.x (1.2.1, 1.2.0)</summary>\n\n## [1.2.1] - 2026-12-24",
            rendered,
        )
        self.assertIn("## [1.2.0] - 2026-12-20", rendered)
        self.assertLess(rendered.index("## [1.2.1] - 2026-12-24"), rendered.index("## [1.2.0] - 2026-12-20"))
        self.assertLess(rendered.index("</details>"), rendered.index("\n---\n\n### Installation\n"))
        self.assertNotIn("Older minor release entry", rendered)
        self.assertNotIn("Must stay excluded", rendered)
        self.assertIn("compare/v1.2.1...v1.2.2", rendered)

    def test_first_patch_release_includes_only_base_minor(self) -> None:
        patch_changelog = """## [1.2.1] - 2026-12-24

### Fixed

- First patch fix.

## [1.2.0] - 2026-12-20

### Added

- Minor release feature.

## [1.1.0] - 2026-12-09

### Added

- Older minor release entry.
"""
        self.plugin_cfg.write_text('[plugin]\nname="dsgd"\nversion="1.2.1"\n', encoding="utf-8")
        rendered = release_notes.render_release_notes(
            changelog_text=patch_changelog,
            version="1.2.1",
            previous_tag="v1.2.0",
            plugin_cfg_path=self.plugin_cfg,
        )
        self.assertIn(
            "<details>\n<summary>Previous changes in 1.2.x (1.2.0)</summary>\n\n## [1.2.0] - 2026-12-20",
            rendered,
        )
        self.assertNotIn("Older minor release entry", rendered)


if __name__ == "__main__":
    unittest.main()
