#!/usr/bin/env python3
"""Unit tests for the github and asset-store packaging targets."""

from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pack_addon  # noqa: E402

REAL_ADDON = Path(__file__).resolve().parents[1] / "project" / "addons" / "directstorage_accelerator"
PREFIX = pack_addon.ARCHIVE_PREFIX
MANIFEST = pack_addon.MANIFEST_ARCNAME


class PackagingTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.addon = self.root / "project" / "addons" / "directstorage_accelerator"
        self.addon.mkdir(parents=True)
        for name in pack_addon.COMMON_REQUIRED_ADDON_FILES + pack_addon.GITHUB_ONLY_REQUIRED_FILES:
            shutil.copy2(REAL_ADDON / name, self.addon / name)
        icon = pack_addon.parse_plugin_cfg(REAL_ADDON / "plugin.cfg").get("icon", "")
        if icon:
            icon_path = self.addon / icon
            icon_path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(REAL_ADDON / icon, icon_path)
        self.real_manifest = (REAL_ADDON / "directstorage_accelerator.gdextension").read_text(encoding="utf-8")

        self.binaries = self.root / "bin"
        self.binaries.mkdir()
        for name in pack_addon.CANONICAL_BINARIES:
            (self.binaries / name).write_bytes(b"mock keyless binary dspkg-key-id=none")

        self.saved_globals = (pack_addon.ROOT, pack_addon.ADDON_SRC)
        pack_addon.ROOT, pack_addon.ADDON_SRC = self.root, self.addon
        self.version = pack_addon.parse_plugin_cfg(self.addon / "plugin.cfg")["version"]

    def tearDown(self) -> None:
        pack_addon.ROOT, pack_addon.ADDON_SRC = self.saved_globals
        self.temp.cleanup()

    def run_pack(self, *extra: str) -> None:
        old_argv = sys.argv
        sys.argv = ["pack_addon.py", "--binaries-dir", str(self.binaries), *extra]
        try:
            self.assertEqual(pack_addon.main(), 0)
        finally:
            sys.argv = old_argv

    def zip_path(self, target: str = "github") -> Path:
        if target == "asset-store":
            return self.root / "dist" / "asset-store" / f"dsgd-{self.version}-asset-store.zip"
        return self.root / "dist" / f"dsgd-{self.version}.zip"

    def expected_binaries(self) -> list[str]:
        return [f"{PREFIX}/bin/{name}" for name in pack_addon.CANONICAL_BINARIES]

    def rewrite_zip(self, source: Path, changes: dict[str, bytes | None]) -> Path:
        """Return a copy of source with entries replaced, dropped, or added."""
        target = source.with_name(source.stem + "-mutated.zip")
        with zipfile.ZipFile(source, "r") as zin, zipfile.ZipFile(target, "w") as zout:
            original_names = set(zin.namelist())
            for info in zin.infolist():
                if info.filename in changes and changes[info.filename] is None:
                    continue
                data = zin.read(info.filename)
                if info.filename in changes and changes[info.filename] is not None:
                    data = changes[info.filename]
                zout.writestr(info, data)
            for name, data in changes.items():
                if name not in original_names and data is not None:
                    zout.writestr(name, data)
        return target

    def test_strip_gdextension_dependencies_preserves_config_and_libraries(self) -> None:
        stripped = pack_addon.strip_gdextension_dependencies(self.real_manifest)
        self.assertIn("[configuration]", stripped)
        self.assertIn("[libraries]", stripped)
        self.assertNotIn("[dependencies]", stripped)
        self.assertEqual(
            pack_addon.parse_gdextension_shared_libs(stripped)[0],
            pack_addon.parse_gdextension_shared_libs(self.real_manifest)[0],
        )
        with self.assertRaises(RuntimeError):
            pack_addon.strip_gdextension_dependencies("[configuration]\nx = 1\n")

    def test_parse_gdextension_shared_libs_reads_real_manifest(self) -> None:
        libraries, dependencies = pack_addon.parse_gdextension_shared_libs(self.real_manifest)
        self.assertTrue(libraries)
        self.assertTrue(dependencies)
        for library in libraries:
            self.assertTrue(library.startswith("bin/"), library)
        self.assertTrue(any("dstorage.dll" in name for name in dependencies))
        self.assertTrue(any("dstoragecore.dll" in name for name in dependencies))

    def test_pack_asset_store_strips_dependencies_and_gitignore(self) -> None:
        on_disk = (self.addon / "directstorage_accelerator.gdextension").read_text(encoding="utf-8")
        self.run_pack("--target", "asset-store")
        self.assertEqual(
            (self.addon / "directstorage_accelerator.gdextension").read_text(encoding="utf-8"),
            on_disk,
        )
        with zipfile.ZipFile(self.zip_path("asset-store")) as zf:
            names = set(zf.namelist())
            self.assertNotIn(f"{PREFIX}/.gitignore", names)
            manifest = zf.read(MANIFEST).decode("utf-8")
            self.assertNotIn("[dependencies]", manifest)
            libraries, _ = pack_addon.parse_gdextension_shared_libs(manifest)
            for library in libraries:
                self.assertIn(f"{PREFIX}/{library}", names)
            for dll in ("dstorage.dll", "dstoragecore.dll"):
                self.assertFalse(any(name.lower().endswith(dll) for name in names))
            for license_name in ("LICENSE", "LICENSE-MIT"):
                text = zf.read(f"{PREFIX}/{license_name}").decode("utf-8")
                self.assertRegex(text, pack_addon.COPYRIGHT_LINE_RE)
        pack_addon.audit_zip(
            self.zip_path("asset-store"),
            self.expected_binaries(),
            target="asset-store",
        )

    def test_pack_github_keeps_dependencies_and_gitignore(self) -> None:
        self.run_pack()
        with zipfile.ZipFile(self.zip_path()) as zf:
            names = set(zf.namelist())
            self.assertIn(f"{PREFIX}/.gitignore", names)
            self.assertIn("[dependencies]", zf.read(MANIFEST).decode("utf-8"))
        pack_addon.audit_zip(self.zip_path(), self.expected_binaries(), target="github")

    def test_audit_rejects_missing_gdextension_library(self) -> None:
        self.run_pack("--target", "asset-store")
        with zipfile.ZipFile(self.zip_path("asset-store")) as zf:
            libraries, _ = pack_addon.parse_gdextension_shared_libs(zf.read(MANIFEST).decode("utf-8"))
        missing = f"{PREFIX}/{sorted(libraries)[0]}"
        mutated = self.rewrite_zip(self.zip_path("asset-store"), {missing: None})
        with self.assertRaises(RuntimeError):
            pack_addon.audit_zip(mutated, self.expected_binaries(), target="asset-store")

    def test_audit_rejects_dependencies_section_in_asset_store(self) -> None:
        self.run_pack("--target", "asset-store")
        injected = b"\n[dependencies]\nwindows.debug.x86_64 = {\"bin/x64/dstorage.dll\": \"\"}\n"
        mutated = self.rewrite_zip(self.zip_path("asset-store"), {MANIFEST: injected})
        with self.assertRaises(RuntimeError):
            pack_addon.audit_zip(mutated, self.expected_binaries(), target="asset-store")

    def test_audit_rejects_nuget_executables_and_os_junk(self) -> None:
        self.run_pack("--target", "asset-store")
        junk = (
            f"{PREFIX}/packages.nupkg",
            f"{PREFIX}/packages.nuspec",
            f"{PREFIX}/packages.config",
            f"{PREFIX}/install.exe",
            f"{PREFIX}/Thumbs.db",
            f"{PREFIX}/.DS_Store",
            f"{PREFIX}/__MACOSX/junk",
            f"{PREFIX}/.gitignore",
        )
        for entry in junk:
            with self.subTest(entry=entry):
                mutated = self.rewrite_zip(self.zip_path("asset-store"), {entry: b"junk"})
                with self.assertRaises(RuntimeError):
                    pack_addon.audit_zip(mutated, self.expected_binaries(), target="asset-store")

    def test_audit_rejects_license_without_copyright_statement(self) -> None:
        self.run_pack("--target", "asset-store")
        with zipfile.ZipFile(self.zip_path("asset-store")) as zf:
            license_text = zf.read(f"{PREFIX}/LICENSE").decode("utf-8")
        stripped = "\n".join(
            line for line in license_text.splitlines() if not line.startswith("Copyright (c)")
        ).encode("utf-8")
        mutated = self.rewrite_zip(self.zip_path("asset-store"), {f"{PREFIX}/LICENSE": stripped})
        with self.assertRaises(RuntimeError):
            pack_addon.audit_zip(mutated, self.expected_binaries(), target="asset-store")


if __name__ == "__main__":
    unittest.main()
