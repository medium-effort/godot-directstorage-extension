# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

This file covers the repository as a whole. The distributable addon also carries its own
CHANGELOG.md with the user-facing entries for the version it ships. Work on the 1.1 development
line is recorded here when that line is released.

## [Unreleased]

## [1.0.1] - 2026-12-02

### Added

- Add an Asset Store packaging target that produces a ZIP without bundled Microsoft redistributables or manifest dependency declarations.
- Deploy both DirectStorage runtime DLLs into the export root when the shipped addon manifest declares no dependencies, so a Windows executable export keeps a working runtime without bundling Microsoft redistributables in the addon itself.
- Stage the runtime pair in an architecture-specific directory and treat an install as present only when both DLLs are there.

### Changed

- Runtime DLLs, cached runtime payloads, and manifest dependency paths now use an architecture-specific directory layout.
- Runtime extraction and activation use an explicit entry-to-destination map, with a fallback for caches created before that layout existed.

### Fixed

- A half-installed runtime is no longer reported as usable by licensing notices and export preset validation.
- ZIP exports skip runtime deployment, and DLLs the engine already deployed are never overwritten.

## [1.0.0] - 2026-11-28

### Added

- Initial release of the Godot 4 GDExtension binding for Microsoft DirectStorage, with GPU texture decompression, a software fallback, and export-time archive bundling.

[Unreleased]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.1...HEAD
[1.0.1]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.0.0
