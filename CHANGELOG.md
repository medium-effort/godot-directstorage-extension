# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

This file covers the repository as a whole. The distributable addon also carries its own
CHANGELOG.md with the user-facing entries for the version it ships.

## [Unreleased]

### Added

- Per-scene prewarm sequence records in the v5 `.dspkg` header, `DSPkg.set_prewarm_sequence()` / `has_prewarm_sequence(s)` / `get_prewarm_sequence()`, the `dsgd_extension/prewarm_resolution` runtime selector, and `DSTextureCache.get_last_prewarm_source()` / `get_scene_prewarm_boot_info()` diagnostics.
- Two-phase boot-prefix scene prewarm: `DSRuntime.start_scene_prewarm()` prewarms the sequence's boot prefix before the threaded scene load and streams the tail without blocking completion.
- Export boot-prefix sources: manual `dsgd_extension/prewarm_boot_set`, export option `dsgd_extension/prewarm_boot_manifest` (or the local `.godot/dsgd/prewarm_boot.json` capture cache), the `dsgd_extension/prewarm_boot_source` selector, and a scene-state heuristic capped by `dsgd_extension/prewarm_boot_max_textures`.
- Opt-in loader first-touch capture via `DSPreloader.start_prewarm_boot_capture()` / `take_prewarm_boot_capture()`.

## [1.1.0] - 2026-12-09

### Added

- Zstd `1.5.7` texture compression across `DSRequest` (`COMPRESSION_ZSTD`), `DSTex` repack API, `DSResourceFormatLoader`, and export-time `.dspkg` repacking (`dsgd_extension/export_texture_compression`), defaulting to Zstd on Linux/macOS and Keep Source on Windows, with parallel export repacking and a source-level fast path.
- End-to-end layered `2D_ARRAY` DirectStorage streaming for baked `LightmapGI` atlases, plus GPU prewarm support for layered BC6H HDR atlases and 2D BC6H textures.
- Embedded PCK (`Embed PCK`) desktop export support with `textures.dspkg` kept as a standalone archive beside the executable.
- Windows on ARM (`arch=arm64`) build support, architecture-specific runtime staging, and CI WARP D3D12 smoke verification.
- Prebuilt v5 `.dspkg` scene-dependency index for O(1) texture discovery (merged with `extra_scan_dirs` when provided), pack-time GDeflate header validation (`DSPKG_FLAG_GDEFLATE_VALIDATED`), and `DSPkg.get_archive_info()`.
- Native stream coordinator in `DSContext`, live streaming presets (`DSRuntime.StreamingProfile`: `PROFILE_SMOOTH`, `PROFILE_BALANCED`, `PROFILE_FAST`, `PROFILE_CUSTOM`) via `apply_streaming_profile()`, `set_pacing_config()`, and `get_pacing_config()`, `streaming_pressure_changed` signal, `get_streaming_health()` snapshot, and a live `max_cpu_threads` runtime budget API.
- Optional VRAM byte budget (`dsgd_extension/texture_cache_max_vram_mb`) for `DSTextureCache`, latched explicit `DSContext` runtime setting overrides, and recoverable SDK-locked GPU decompression.
- In-editor **Diagnostics...** `EditorDock` (overview cards, 6-section details report, baseline diffing) and opt-in `DSDebugOverlay` in-game HUD (`F3`/`F4`), plus no-prewarm load modes in the loading demo.
- Smart migration presets and footprint estimation in the texture migration dialog, and automatic tracking/restoration of `dsgd` imports after disabling the addon.
- Tooling:
  - Rewrote DirectStorage fetcher as a standalone Python script (`tools/fetch_directstorage.py`).
  - Added batch addon version snapshot builder, release-config compile preflight, headless scene load verification, DLL provenance embedding (`commit_count` and cleanliness in `build_manifest`), and `gdextest` cross-worktree serialization.

### Changed

- Updated pinned DirectStorage runtime/SDK from `1.4.0` preview to `1.4.0` stable.
- Eliminated per-mip disk probes, trimmed scene prewarm frame gaps, ramped CPU loading-mode pump bursts to curb UI frame spikes, and tightened low-VRAM background pacing windows.
- Cached the native context in `DSRuntime` with reload invalidation, unregistered demo classes from the global class list, and relocated benchmark fixtures.

### Fixed

- Fixed live `DSRuntime.archive_name` observation in loader/preloader, stream task joining before texture cache teardown, and first-terminal-entry poll budget handling.
- Sealed encrypted `.dspkg` TOCs once after final flags, wiped DSPkg key nodes and un-ended scopes at teardown, rejected oversized request-declared sizes before allocation, instantiated repack decompressors on fallback to `NONE`, and handled variant-only `.import` sidecars across migration, export, and prewarm.
- Made the backend the sole DirectStorage error record reader to avoid duplicate/missed error reads.
- Tooling:
  - Marked x64 DLLs CET shadow-stack compatible and hardened `gdextest`/D3D12 windowed tests.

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

[Unreleased]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.1.0...HEAD
[1.1.0]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.1...v1.1.0
[1.0.1]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.0.0
