# Changelog

All notable changes to this addon will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [1.0.1] - 2026-12-02

### Added

- Add an Asset Store package variant that omits Microsoft's redistributable DLLs and the manifest dependency declarations. The DirectStorage runtime is installed separately in-editor under Microsoft's license.
- Deploy both DirectStorage runtime DLLs beside the exported executable when the shipped manifest does not declare them. Windows executable exports keep a working DirectStorage runtime even when the addon cannot bundle Microsoft redistributables.

### Changed

- The runtime pair is staged in an architecture-specific directory. An install counts as present only when both DLLs are there, so a half install is no longer treated as usable.
- The runtime manager extracts and activates cached packages using the same architecture-specific layout, with a fallback for caches created before that layout existed.

### Fixed

- ZIP exports no longer try to deploy runtime DLLs beside the archive, where they would never sit next to an executable.
- A DLL already present in the export directory is never overwritten, so an engine-deployed or code-signed copy keeps its signature.
- Missing source DLLs are reported as warnings and copy failures as errors, without rejecting the export or its archive.

## [1.0.0] - 2026-11-28

### Added

- Initial release of the addon: DirectStorage-backed texture streaming, GPU texture decompression, software fallback, and export-time archive bundling.

[Unreleased]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.1...HEAD
[1.0.1]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.0.0
