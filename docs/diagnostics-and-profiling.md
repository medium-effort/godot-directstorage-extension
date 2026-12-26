# Diagnostics, Profiling & Benchmarking

This guide covers how to monitor DirectStorage performance at runtime, inspect hardware and loader fallbacks, read `DSRuntime` backpressure telemetry, and structure A/B benchmarks or archive tests.

---

## 1. Runtime Profiling (`DSProfiler` & `DSProfilerResult`)

`DSProfiler` is registered as an Engine singleton (`Engine.get_singleton("DSProfiler")`).

### Quick HUD / Debug Overlay Metrics

For an in-game debug label, combine `DSProfiler`, `DSContext`, and `DSTextureCache`:

```gdscript
if Engine.has_singleton("DSContext"):
	var ctx := Engine.get_singleton("DSContext")
	if ctx and ctx.is_initialized():
		var backend: String = ctx.get_active_backend_name()
		var gdeflate_tier: int = ctx.get_compression_support_tier(DSRequest.COMPRESSION_GDEFLATE)
		var zstd_tier: int = ctx.get_compression_support_tier(DSRequest.COMPRESSION_ZSTD)
		var staging_mb: int = ctx.get_staging_buffer_size_mb()

if Engine.has_singleton("DSProfiler"):
	var profiler := Engine.get_singleton("DSProfiler")
	var throughput: float = profiler.get_last_throughput_mbps()
	var last_bytes: int = profiler.get_last_bytes()
	var last_us: int = profiler.get_last_duration_us()
	var queue_depth: int = profiler.get_queue_depth()

if Engine.has_singleton("DSTextureCache"):
	var cache := Engine.get_singleton("DSTextureCache")
	var cached: int = cache.get_cached_count()
	var max_entries: int = cache.get_max_entries()
```

### Batch History (`get_last_result()` / `get_result_history()`)

`DSProfiler.get_last_result()` returns the most recent `DSProfilerResult`, and `DSProfiler.get_result_history()` returns up to 1024 `DSProfilerResult` objects in chronological order (oldest to newest):

- `get_compressed_bytes_read()` - physical bytes read from storage for the batch.
- `get_uncompressed_bytes_produced()` - logical uncompressed bytes produced after decompression.
- `get_request_count()` - number of storage requests in the batch.
- `get_physical_read_duration_usec()` - measured batch read/execution duration in microseconds.
- `get_decompression_duration_usec()` - decompression duration in microseconds (`-1` when not separately timed).
- `get_error_state()` - batch error code (`0` on success).
- `get_start_time_usec()` / `get_end_time_usec()` - monotonic wall-clock brackets in microseconds (`0` for legacy callers).
- `get_logical_throughput_mbps()` / `get_logical_throughput_mibps()` - logical throughput in MB/s (10^6) or MiB/s (2^20).
- `get_physical_throughput_mbps()` / `get_physical_throughput_mibps()` - physical throughput in MB/s (10^6) or MiB/s (2^20).

**Pipelined batch throughput pitfall**: When multiple async batches overlap in flight, summing `get_physical_read_duration_usec()` across every sample double-counts the overlapping time. Merge each sample's `[get_start_time_usec(), get_end_time_usec()]` interval (union of intervals) to compute effective wall-clock throughput across a multi-batch load.

### Frame-Time Impact Window (`get_frame_window_stats()`)

`DSRuntime` feeds `DSProfiler.record_frame(delta)` every frame and brackets active streaming loads with `begin_load_window()` / `end_load_window()` (capped at 36,000 frames so an abandoned load never freezes the idle baseline). Call `DSProfiler.get_frame_window_stats()` to compare frame times before and during a load:

- `active` (`bool`): whether a load window is currently open.
- `mean_frame_before_usec` (`float`): rolling idle baseline mean over up to 60 pre-load frames.
- `mean_frame_during_usec` (`float`): mean frame time during the current or last completed load window.
- `frame_count` (`int`): frames in the current or last completed window.
- `completed_windows` (`int`): total completed load windows.

### Godot Debugger Performance Monitors

`DSProfiler` automatically registers five custom monitors at startup under Godot's **Debugger > Monitors** tab (and exposes `register_performance_monitors()` / `unregister_performance_monitors()` for manual control):

- `DirectStorage/Throughput (MB/s)`
- `DirectStorage/Requests/Second`
- `DirectStorage/Avg Latency (ms)`
- `DirectStorage/Queue Depth`
- `DirectStorage/GPU Decompression Active`

---

## 2. Capability, Hardware & Loader Diagnostics (`DSContext`)

### Full Snapshot (`get_capability_report()`)

`DSContext.get_capability_report()` returns a `Dictionary` combining runtime, GPU, and loader telemetry:

- **SDK vs. installed runtime**: `directstorage_version` (the SDK version the extension was built against) vs. `runtime_version`, `runtime_loaded`, and `runtime_capabilities` (the `dstoragecore.dll` actually present/loaded on Windows).
- **Canonical per-codec capabilities**: `codecs` is a `Dictionary` with `gdeflate` and `zstd` entries. Each entry carries `tier` (`0` unsupported/absent, `1` CPU fallback, `2` GPU shader fallback, `3` GPU optimized; capability only), `label` (`"NONE"`, `"CPU_FALLBACK"`, `"GPU_FALLBACK"`, `"GPU_OPTIMIZED"`), `gpu_available` (`tier >= 2`), `enabled` (per-codec GPU routing enabled by settings and backend state), `route` (resolved explicit or default route: `0` default, `1` gpu, `2` cpu), `effective_route` (resolved `1` gpu or `2` cpu after context gates), `queue_type` (`"none"`, `"compute"`, or `"copy"`), and `backend`. `DSContext.get_compression_support_tier(DSRequest.CompressionFormat)` returns the same tier; `is_gpu_decompression_enabled_for(format)` returns the same per-codec enabled state. On `SoftwareFallback`, both tiers are `1` (`"CPU_FALLBACK"`) with `gpu_available` and `enabled` false.
- **Legacy GPU decompression keys** (kept for compatibility): `gpu_decompression_available`, `gpu_decompression_enabled`, `gpu_decompression_tier` (legacy 0-2 GDeflate scale), `gpu_decompression_queue_type` (`"compute"`, `"copy"`, or `"none"`), `gpu_decompression_optimized`, `gpu_decompression_shader_fallback`, `cpu_decompression_fallback_available`, `zstd_support_tier` (legacy Zstd queue-family tier, `0` on `SoftwareFallback`), and `zstd_gpu_available` (`zstd_support_tier >= 2`). These legacy fields intentionally keep their old values and GDeflate-only / queue-family semantics; prefer `codecs` for new code.
- **Adapter & backend**: `active_backend`, `adapter_name`, `adapter_vendor`, `dedicated_vram_mb`, `shared_system_mb`, `software_adapter`, `is_uma`, `is_cache_coherent_uma`, `integrated_gpu_guess`, `supported_destination_types`, and optional `destination_handoff` diagnostics when present.
- **Loader outcome counters**: `loader_gpu_loads`, `loader_hits` (`loader_cache_hits` remains as an alias), `loader_double_loads`, and `loader_cpu_fallbacks`.

**Diffing loader counters around a scene load**: `loader_gpu_loads`, `loader_hits`, `loader_double_loads`, and `loader_cpu_fallbacks` are process-lifetime atomics with no reset API. Snapshot `get_capability_report()` before and after a scene load and diff the values. `loader_double_loads` counts a texture path that was submitted to prewarm in this session and was then decoded again by the loader (for example after a pending-texture wait timed out or the cache entry was evicted). Prewarm entries are not pre-registered in Godot's `ResourceCache`, so their first `ResourceLoader.load(..., CACHE_MODE_REUSE)` goes through `DSResourceFormatLoader::_load()`'s cache-hit branch without decoding and increments `loader_hits` once; later loads hit Godot's `ResourceCache` directly and bypass `_load()`. An exact `prewarm_origin_served` counter is still not observable because `loader_hits` does not attribute hits to prewarm origin; use `loader_hits` plus `loader_double_loads` instead, and the diagnostics report prints `prewarm_origin_served` as unavailable for that reason. `loader_cpu_fallbacks` is a `Dictionary` keyed by fallback reason (only non-zero reasons are present):

- `image_texture_opt_in` (expected for `Decal` or `Light3D.light_projector` textures imported with `compatibility/as_image_texture = true`)
- `embedded_in_pck`, `gpu_disabled`, `prefer_gpu_disabled`, `legacy_v1`, `sub_threads`, `worker_thread`, `separate_thread`, `no_d3d12`, `no_rendering_device`, `no_mips`, `chunk_layout`, `queue_budget`, `gpu_failed`, `single_layer_array`, `zstd_gpu_unavailable`, `codec_route_cpu`, `zstd_tier2_cpu`

`codec_route_cpu` records an explicit `CODEC_ROUTE_CPU` runtime or `dsgd_extension/codec_route_gdeflate` / `codec_route_zstd` setting. `zstd_tier2_cpu` records the tier-aware default sending a Tier 2 (`GPU_FALLBACK`) Zstd payload to the DirectStorage CPU-worker path (`DESTINATION_MEMORY`). Tier 3 (`GPU_OPTIMIZED`) uses GPU Zstd by default; `codec_route_zstd = "gpu"` or `DSContext.set_codec_route(DSRequest.COMPRESSION_ZSTD, DSContext.CODEC_ROUTE_GPU)` explicitly opts Tier 2 into the GPU shader fallback, while `use_gpu_zstd_decompression = false` forces libzstd CPU decode and records `zstd_gpu_unavailable`. `prefer_gpu = false` wins over codec-route reasons in loader telemetry and records `prefer_gpu_disabled`.

### Focused Single-Purpose Queries

When you do not need the full capability report (which queries D3D12 adapter/compression state):

- `get_init_status()` - returns `DSContext.InitStatus`: `INIT_STATUS_UNINITIALIZED` (`0`), `INIT_STATUS_DIRECTSTORAGE_D3D12` (`1`), `INIT_STATUS_SOFTWARE_FALLBACK` (`2`), or `INIT_STATUS_FAILED` (`3`).
- `get_compression_support_tier(format)` and `is_gpu_decompression_enabled_for(format)` - unified per-codec capability tier (`0`-`3`) and per-codec GPU-routing gate for `DSRequest.COMPRESSION_GDEFLATE` and `DSRequest.COMPRESSION_ZSTD` across both backends. `DSRequest.COMPRESSION_NONE` and unknown formats return `0` / `false`.
- `get_drive_info(path = "res://")`, `is_current_drive_supported()`, `is_path_supported(path)` - inspect Windows volume bus type, filesystem, and DirectStorage support for a path.
- `get_gpu_adapter_info()`, `is_integrated_gpu()`, `is_uma()` - query D3D12 adapter identity and UMA/VRAM details.
- `get_runtime_info()` - returns installed Windows DirectStorage runtime details (returns `{}` off Windows).

### DirectStorage Error Inspection (`DSErrorHandler`)

`DSErrorHandler` is registered as an Engine singleton (`Engine.get_singleton("DSErrorHandler")`) and records asynchronous DirectStorage queue errors:

```gdscript
if Engine.has_singleton("DSErrorHandler"):
	var err_handler := Engine.get_singleton("DSErrorHandler")
	err_handler.process_queue_errors() # Windows only: drains IDStorageQueue error records
	if err_handler.has_error():
		push_warning("DirectStorage error: %s" % err_handler.get_last_error())
		err_handler.clear_error()
```

- Static helpers: `DSErrorHandler.describe_hresult(hresult)` and `DSErrorHandler.describe_command_type(command_type)` format Windows `HRESULT` values and DirectStorage command types into readable strings.

---

## 3. Backpressure Slice Telemetry (`DSRuntime`)

While `DSRuntime` drains async prewarm batches, it classifies each CPU/GPU ingestion slice as `"warm"`, `"mild"`, or `"heavy"` using a frame-time EMA and the device's idle baseline. Fast scenes use frame-headroom thresholds anchored to the VSync/`Engine.max_fps` target; naturally slow scenes (idle baseline more than 5% above target, exiting at or below target) use bounded baseline-relative thresholds (+2/+5/+14 ms maximum headroom, baseline capped at 100 ms), scale the configured mild/heavy GPU pump strides toward the 16.6 ms reference frame time when the baseline is slower than 60 FPS, and cap the background GPU window at 2 chunks. Idle frames over 250 ms are excluded from baseline calibration.

On `/root/DSRuntime`:

- `set_slice_debug(enabled: bool)` - enables transition and drain-summary prints (`DSRuntime prewarm drained: warm=... mild=... heavy=...`). Off by default.
- `reset_slice_stats()` - clears the per-batch `warm`/`mild`/`heavy` counters while preserving the learned idle frame-time baseline.
- `get_slice_stats()` - returns `{"warm": int, "mild": int, "heavy": int, "label": String}`.
- `streaming_pressure_changed(label: String, ema_ms: float)` - emitted only when that label changes, not per frame. Connect it in game code to switch `apply_streaming_profile()`; the extension never flips `disable_gpu_decompression` on its own.
- `get_streaming_health()` - pull snapshot for a HUD timer: `label`, `ema_ms`, `baseline_ms`, `warm`, `mild`, `heavy`, `background_pacing`, `profile`, `gpu_decompression_enabled`, and `frame_window`. `frame_window` is the `DSProfiler.get_frame_window_stats()` dictionary (see section 1) or `{}` on builds without that method.

### In-Editor and Runtime Diagnostics UI

Open **Project > Tools > dsgd Tools... (DirectStorage) > Diagnostics...** for a point-in-time, read-only snapshot of the **Editor process** (it does not inspect a separate Play/F5 game process; use the runtime HUD below for game telemetry). It captures state when the window opens and on each Refresh click (`F5` / `Ctrl+R`); it does not poll continuously. Four status chips show the backend, GPU decompression, `res://` I/O mode, and texture-cache usage at a glance: green means the expected accelerated configuration, slate means unconfigured/non-applicable (such as no VRAM byte budget or non-Windows), amber means a fallback or cache nearing its limit, and red means uninitialized, failed, or an active error. A warnings panel below the chips lists actionable findings or "No issues detected".

The **Overview** tab shows texture-cache residency gauges (cached bytes against `dsgd_extension/texture_cache_max_vram_mb` and cached entries against effective `max_entries`) alongside summary cards for Hardware & Runtime, Queues & Frame Pacing, and Loader Outcomes. Use **Mark baseline** to record current loader and cache counters and display `+N` deltas on subsequent refreshes. The **Details** tab keeps the full seven-section plain-text report:

1. Backend and runtime (SDK version versus the installed `dstoragecore.dll`, init status, GPU decompression tier and queue type).
2. Adapter, UMA and `res://` drive status (`bypassio_supported`, `force_file_buffering`, bus type and filesystem).
3. Texture cache and auto-tune (configured versus effective `max_entries`, `max_vram_mb`, `get_cached_count()` and `get_cached_bytes()` from item 1.1).
4. Queues and pacing (staging size, queue depth, frame-window means in milliseconds and `DSRuntime.get_slice_stats()` when available).
5. Loader outcome counters (`DSResourceFormatLoader::_load()` only; `DSPreloader` GPU prewarms are not counted here). These are process-lifetime, so use **Mark baseline** or diff two snapshots around a scene load.
6. The last `DSErrorHandler` error. Only the last error is retained; **Clear error** is enabled when an error is pending and acknowledges it.
7. Startup timings (`DSContext.get_startup_timings()`): per-stage initialization microseconds for settings, adapter auto-tune, VRAM guard, Win32 backend stages (renderer gate, drive probe, DLL load, configuration/factory, staging/queue setup, thread start, ready log), and fallback. Recorded once at init and queried on demand (not printed at startup).

The dialog also has **Copy report** (copies the raw plain-text snapshot to the clipboard). On Godot 4.7+, it opens as a floating `EditorDock` with a **Dock to Right / Make Floating** toggle (and remembers its docked state across editor restarts); on Godot 4.3-4.6, it opens as a standalone `Window` with **Close** (`Esc`). The Details tab text is read-only, selectable with the mouse, and right-click copyable. It never changes engine state other than acknowledging an error on an explicit button press.

For an in-game HUD inside the **game process**, either add the `DSGDDebugOverlay` node via **Create New Node (`Ctrl+A`)** or instance `res://addons/directstorage_accelerator/tools/ds_debug_overlay.tscn` (`Ctrl+Shift+A`). It is opt-in, starts in compact HUD mode anchored to the bottom-right, and refreshes on a 1 second Timer (not per frame) with no log spam. Press `F3` to show/hide, `F4` to toggle between Compact HUD and scrollable Full Details, and drag the title bar to reposition it. Runtime tuning knobs and streaming-pressure signals remain separate GDScript APIs on `DSRuntime`; the overlay deliberately does not subscribe to them.

---

## 4. Benchmarking & A/B Mode-Switching Patterns

### Switching Backends in One Process

Benchmark harnesses can compare `SoftwareFallback` (CPU), D3D12 CPU-memory, and D3D12 GPU decompression in a single process by shutting down and re-initializing `DSContext`:

```gdscript
var ctx := Engine.get_singleton("DSContext")
if ctx.is_initialized():
	ctx.shutdown_ds()

# Keep ProjectSettings in sync: dsgd_extension/force_software_fallback overrides the setter if set.
ProjectSettings.set_setting("dsgd_extension/force_software_fallback", use_software_fallback)
ProjectSettings.set_setting("dsgd_extension/disable_gpu_decompression", disable_gpu)
ProjectSettings.set_setting("dsgd_extension/auto_tune_for_integrated_gpu", false)

ctx.set_force_software_fallback(use_software_fallback)
ctx.set_disable_gpu_decompression(disable_gpu)
ctx.set_auto_tune_for_integrated_gpu(false)
ctx.initialize_ds()
```

Verify the resulting state with `ctx.get_init_status()`, `ctx.is_gpu_decompression_enabled_for(DSRequest.COMPRESSION_GDEFLATE)`, and `ctx.is_gpu_decompression_enabled_for(DSRequest.COMPRESSION_ZSTD)` (the legacy `ctx.is_gpu_decompression_enabled()` remains GDeflate-only).

### Testing `.dspkg` Archives Without Exporting

By default, editor runs (`OS.has_feature("editor")`) crawl loose `.dstex` files instead of opening `textures.dspkg`. For local archive benchmarks or testing:

- `dsgd_extension/force_archive_resolution` (`bool`, default `false`) - enables `.dspkg` resolution during editor/dev runs.
- `dsgd_extension/archive_name` (`String`, default `"textures.dspkg"`) - selects a specific archive filename (for example switching between `textures.dspkg` and `textures_raw.dspkg`).

### Measuring Cache Eviction & VRAM Cleanly

To measure a clean eviction pass after freeing a benchmark scene:

1. Clear `PackedScene` / node references, call `queue_free()`, and wait two `process_frame`s plus `RenderingServer.frame_post_draw`.
2. Call `DSTextureCache.clear_unused()`.
3. Wait several frames (for example 10 `process_frame`s + `RenderingServer.frame_post_draw`) so the D3D12 fence ring drains.

Assert `DSTextureCache.get_cached_count() == 0` to verify cache eviction. Godot's `RenderingDevice` retains a baseline working-set allocation after eviction, so process-wide `RENDER_VIDEO_MEM_USED` will not return all the way to its pre-load baseline.

---

## Related Documents

- [Benchmarks & Performance Analysis](benchmarks.md) - Measured cold-boot, background-streaming, and memory-reclaim results (`arena_v2` and `bistro`)
- [Runtime Texture Streaming, Prewarm & Caching](runtime-streaming-and-prewarm.md) - `DSPreloader` streaming patterns, background pacing, and `DSTextureCache` residency
- [Verifying an Exported Build](verifying-an-exported-build.md) - `DSPKG_BOOT` sentinel and pack verification for exported builds
- [Addon Reference](../project/addons/directstorage_accelerator/README.md) - `dsgd_extension/*` Project Settings and export options
- [Export & Archive Behaviour](for_developers/export-and-archive-behaviour.md) - Developer internals for export packaging and `DSPkg` builder options
