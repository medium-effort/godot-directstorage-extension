# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

This file covers the repository as a whole. The distributable addon also carries its own
CHANGELOG.md with the user-facing entries for the version it ships.

## [Unreleased]

### Added

- Opt-in, lossy import-time BLER conditioning via `compression/bler_reduction` (`0` = Off default, `10` = Conservative, `25` = Aggressive) in both the 2D and layered importers, applied after block compression on BC1/BC3/BC4/BC5/BC7 only and skipped safely on unsupported or uncompressed paths. Added `DSTex.bler_condition()` (portable GACL 1.2.0 BLER pass; no runtime transform) and lossy warnings/docs noting that PSNR is not a sufficient perceptual metric. Disabled imports remain byte-identical and existing `.import` files keep their stored values.
- Project-wide `dsgd_extension/default_import_disk_compression` setting (`0` = None, `1` = GDeflate, `2` = Zstd; default `1`) for new imports and migration-tool sidecars, with import-time Zstd encoding in `DSTex::write_to_file()` / `write_layered_to_file()` and `compression/zstd_level` (`1`-`19`, default `3`). Import-time Zstd requires an editor/debug build and emits ~256 KiB row-aligned frames; existing `.import` files keep their stored values.
- DirectStorage 1.4 GPU Zstd support: optional Zstd queue family in `Win32Backend` (`dsgd_extension/enable_zstd_gpu_queues`, default `true`; measured about 13 MiB host commit and 4 MiB dedicated VRAM with no Zstd assets; old `enable_zstd_gpu` migrates) with clean 1.3 degradation, `DSContext.get_zstd_support_tier()` / capability report `zstd_support_tier` + `zstd_gpu_available`, GPU-tier-gated Zstd loader and prewarm decompression (`dsgd_extension/use_gpu_zstd_decompression`, default `true`; set `false` to force CPU decode; old `loader_zstd_gpu` migrates), chunked Zstd DSTex/DSPkg output (~256 KiB frames), GPU Zstd prewarm eligibility, and a counted Zstd prewarm skip (`prewarm_skipped_unsupported_codec`) on non-GPU-tier Win32 backends.

## [1.2.0] - 2026-12-22

### Added

- `DSGD` high-level facade (`DSGD`, `DSLoadTask`, `DSMountOptions`, `DSPrewarmTask`) covering async scene loading, progressive scene mounting, typed loads, public `prefer_gpu` toggles, prewarming, cache residency controls, and capability snapshots.
- Three-phase `DSSceneSlicer` for frame-budgeted scene attachment (including `free_previous_scene`, `current_scene` retargeting, and opt-in `slice_scripted_containers`) and offscreen `DSPsoWarmer` shader/PSO warmup integrated into `DSGD` scene mounts.
- Prewarm batch budget truncation against soft cache limits.
- Native scene-dependency resolution using the v5 `.dspkg` scene-dependency index by default, with offloaded discovery during scene preparation.
- Texture migration enhancements: automatic normal-map detection, coverage reporting, lossy-format warnings, up-to-date texture actions, and embedded glTF container filtering.
- In-editor update checker dialog and manifest rebuild progress dialog (`ds_update_checker.gd`, `ds_update_dialog.tscn`, `ds_rebuild_manifest_dialog.tscn`).
- Read-only VRAM budget and cache residency probes, recent loader GPU load tracing, startup initialization timing diagnostics, prewarm attribution/timings/task errors, and a 4-6 GB texture-cache auto-tier.
- Tooling:
  - Added GitHub release-notes generator from `CHANGELOG.md` (`tools/release_notes.py` and `tools/test_release_notes.py`), workflow pin verification (`tools/test_workflow_pins.py`), disk preflight (`tools/run_disk_preflight.py`), and staging verification (`tools/verify_staging.py`).
  - Added Godot 4.8 GUT CI probe with per-version JUnit names, improved CI failure summaries and setup-log uploads, and pinned third-party GitHub Actions to immutable commit SHAs.
  - Added summarized GUT output by default with verbose opt-in and quiet import suppression, plus `build_addon_versions.py` install mirroring and `optimize=speed_trace` default for `dev_build` targets.

### Changed

- Widened slow-scene baseline headroom, scaled GPU pump strides and pacing thresholds against slow-scene baselines, and streamlined boot logs.
- Routed main-checkout SCons object files to `build/obj` and tolerated offline sync drives.

### Fixed

- Defaulted Zstd `.dspkg` repack to non-chunked output and re-chunked chunked sources during Zstd repack.
- Rejected Zstd dictionary frames using the correct descriptor bits.
- Protected active prewarm entries from byte-cap eviction, decoupled active prewarm from retention byte caps, refused prewarm stores for already engine-resident paths, cleared prewarm protection on `ResourceLoader` consumption, and aligned admission budgets to soft cache limits with bounded headroom.
- Kept explicit staging and queue overrides across auto-tune reinit and treated non-positive values as defaults.
- Serialized stream ticks against driver deletion, staged pacing and slice requests on the tick thread, prevented cooldown livelock during slow background prewarm, clamped native pacing config values to `DSRuntime` bounds, parked the backend if stream task join times out, and published scene-prep task IDs before job visibility.
- Recorded profiler metrics when `poll_batch_status` retires a batch.
- Identified the primary `DSRuntime` by node identity and repaired `.dstex` sidecars reimported before importer registration.
- Export: resolved `uid://` dependency paths from `get_dependencies` and indexed textures reached through script `preload()` references.
- Tooling:
  - Fixed Windows/Linux CI archive extraction, submodule retries, DLL-locked verify copy staging, and architecture-specific `gdextest` runtime DLL staging.
  - Failed fast when the Godot `user://` drive is full or when the editor library is missing in verification scripts.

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

[Unreleased]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.2.0...HEAD
[1.2.0]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.1...v1.1.0
[1.0.1]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.0.0
