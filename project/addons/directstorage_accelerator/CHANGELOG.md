# Changelog

All notable changes to this addon will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Opt-in, lossy import-time BLER conditioning via `compression/bler_reduction` (`0` = Off default, `10` = Conservative, `25` = Aggressive) for the 2D and layered importers, applied after block compression on BC1/BC3/BC4/BC5/BC7 only and skipped safely on unsupported or uncompressed paths. Added `DSTex.bler_condition()` (no runtime transform) and lossy warnings/docs noting that PSNR is not a sufficient perceptual metric. Disabled imports remain byte-identical and existing `.import` files keep their stored values.
- Project-wide `dsgd_extension/default_import_disk_compression` setting (`0` = None, `1` = GDeflate, `2` = Zstd; default `1`) for new imports and migration-tool sidecars, plus import-time Zstd encoding with `compression/zstd_level` (`1`-`19`, default `3`) and ~256 KiB row-aligned frames.
- DirectStorage 1.4 GPU Zstd support: optional Zstd queue family (`dsgd_extension/enable_zstd_gpu_queues`, default `true`; measured about 13 MiB host commit and 4 MiB dedicated VRAM with no Zstd assets; old `enable_zstd_gpu` migrates; 1.3 runtimes continue without it), Zstd support tier reporting, GPU-tier-gated Zstd loader/prewarm decompression (`dsgd_extension/use_gpu_zstd_decompression`, default `true`; set `false` to force CPU decode; old `loader_zstd_gpu` migrates), chunked ~256 KiB Zstd payloads, and GPU Zstd prewarm eligibility with counted fallback on non-GPU tiers.

## [1.2.0] - 2026-12-22

### Added

- `DSGD` high-level facade (`DSGD`, `DSLoadTask`, `DSMountOptions`, `DSPrewarmTask`) covering async scene loading, progressive scene mounting, typed loads, public `prefer_gpu` toggles, prewarming, cache residency controls, and capability snapshots.
- Three-phase `DSSceneSlicer` for frame-budgeted scene attachment (including `free_previous_scene`, `current_scene` retargeting, and opt-in `slice_scripted_containers`) and offscreen `DSPsoWarmer` shader/PSO warmup integrated into `DSGD` scene mounts.
- Prewarm batch budget truncation against soft cache limits.
- Native scene-dependency resolution using the v5 `.dspkg` scene-dependency index by default, with offloaded discovery during scene preparation.
- Texture migration enhancements: automatic normal-map detection, coverage reporting, lossy-format warnings, up-to-date texture actions, and embedded glTF container filtering.
- In-editor update checker dialog and manifest rebuild progress dialog.
- Read-only VRAM budget and cache residency probes, recent loader GPU load tracing, startup initialization timing diagnostics, prewarm attribution/timings/task errors, and a 4-6 GB texture-cache auto-tier.

### Changed

- Widened slow-scene baseline headroom, scaled GPU pump strides and pacing thresholds against slow-scene baselines, and streamlined boot logs.

### Fixed

- Defaulted Zstd `.dspkg` repack to non-chunked output and re-chunked chunked sources during Zstd repack.
- Rejected Zstd dictionary frames using the correct descriptor bits.
- Protected active prewarm entries from byte-cap eviction, decoupled active prewarm from retention byte caps, refused prewarm stores for already engine-resident paths, cleared prewarm protection on `ResourceLoader` consumption, and aligned admission budgets to soft cache limits with bounded headroom.
- Kept explicit staging and queue overrides across auto-tune reinit and treated non-positive values as defaults.
- Serialized stream ticks against driver deletion, staged pacing and slice requests on the tick thread, prevented cooldown livelock during slow background prewarm, clamped native pacing config values to `DSRuntime` bounds, parked the backend if stream task join times out, and published scene-prep task IDs before job visibility.
- Recorded profiler metrics when `poll_batch_status` retires a batch.
- Identified the primary `DSRuntime` by node identity and repaired `.dstex` sidecars reimported before importer registration.
- Export: resolved `uid://` dependency paths from `get_dependencies` and indexed textures reached through script `preload()` references.

## [1.1.0] - 2026-12-09

### Added

- Zstd `1.5.7` texture compression across `DSRequest` (`COMPRESSION_ZSTD`), `DSTex` repack API, `DSResourceFormatLoader`, and export-time `.dspkg` repacking (`dsgd_extension/export_texture_compression`, `dsgd_extension/texture_recompress_level`), defaulting to Zstd on Linux/macOS and Keep Source on Windows.
- End-to-end layered `2D_ARRAY` DirectStorage streaming for baked `LightmapGI` atlases, plus GPU prewarm support for layered BC6H HDR atlases and 2D BC6H textures.
- Embedded PCK (`Embed PCK`) desktop export support with `textures.dspkg` kept as a standalone archive beside the executable.
- Windows on ARM (`arch=arm64`) support and architecture-specific runtime staging.
- Prebuilt v5 `.dspkg` scene-dependency index for O(1) texture discovery (merged with `extra_scan_dirs` when provided), pack-time GDeflate header validation (`DSPKG_FLAG_GDEFLATE_VALIDATED`), and `DSPkg.get_archive_info()`.
- Live streaming presets (`DSRuntime.StreamingProfile`: `PROFILE_SMOOTH`, `PROFILE_BALANCED`, `PROFILE_FAST`, `PROFILE_CUSTOM`) via `apply_streaming_profile()`, `set_pacing_config()`, and `get_pacing_config()`, `streaming_pressure_changed` signal, `get_streaming_health()` snapshot, and a live `max_cpu_threads` runtime budget API.
- Optional VRAM byte budget (`dsgd_extension/texture_cache_max_vram_mb`) for `DSTextureCache`, latched explicit `DSContext` runtime setting overrides, and recoverable SDK-locked GPU decompression.
- In-editor **Diagnostics...** `EditorDock` (overview cards, 6-section details report, baseline diffing) and opt-in `DSDebugOverlay` in-game HUD (`F3`/`F4`).
- Smart migration presets and footprint estimation in the texture migration dialog, and automatic tracking/restoration of `dsgd` imports after disabling the addon.

### Changed

- Updated pinned DirectStorage runtime/SDK from `1.4.0` preview to `1.4.0` stable.
- Eliminated per-mip disk probes, trimmed scene prewarm frame gaps, ramped CPU loading-mode pump bursts to curb UI frame spikes, and tightened low-VRAM background pacing windows.
- Cached the native context in `DSRuntime` with reload invalidation.

### Fixed

- Fixed live `DSRuntime.archive_name` observation in loader/preloader, stream task joining before texture cache teardown, and first-terminal-entry poll budget handling.
- Sealed encrypted `.dspkg` TOCs once after final flags, wiped DSPkg key nodes and un-ended scopes at teardown, rejected oversized request-declared sizes before allocation, instantiated repack decompressors on fallback to `NONE`, and handled variant-only `.import` sidecars across migration, export, and prewarm.
- Made the backend the sole DirectStorage error record reader to avoid duplicate/missed error reads.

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

[Unreleased]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.2.0...HEAD
[1.2.0]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.1...v1.1.0
[1.0.1]: https://github.com/medium-effort/godot-directstorage-extension/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.0.0
