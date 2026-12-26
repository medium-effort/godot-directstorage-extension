# Runtime Texture Streaming, Prewarm & Caching

This guide covers how `dsgd` streams and decompresses textures at runtime (GPU vs. CPU fallback, render-thread affinity, volume I/O, and frame-cost trade-offs), how `DSPreloader` and `DSTextureCache` handle async prewarming and VRAM residency, and how the native runtime API and export archive discovery fit together.

---

## 1. Direct GPU Decompression & Fallbacks

When running on Windows with a Direct3D 12 `RenderingDevice` (`--rendering-driver d3d12`), DirectStorage decompresses GDeflate mip streams directly into GPU VRAM as `Texture2DRD` resources via compute shaders. If GPU decompression is disabled, unsupported, or if legacy version 1 assets are loaded, the system automatically falls back to multi-threaded CPU software decompression (`ImageTexture`).

- **GPU Zstd (DirectStorage 1.4, tier-aware default)**: The 1.4 runtime baseline creates an optional Zstd queue family when `dsgd_extension/enable_zstd_gpu_queues` is `true` (it allocates Zstd decompression/staging resources; measured at about 13 MiB host commit and 4 MiB dedicated VRAM on a GTX 1050 Ti with no Zstd assets; set it `false` to keep only NONE/GDeflate and force all Zstd payloads to CPU). `dsgd_extension/use_gpu_zstd_decompression` (default `true`) enables the GPU-capable Zstd tiers (`2` GPU shader fallback and `3` GPU optimized). The tier-aware default routes tier `3` (GPU optimized) to the GPU Zstd path and tier `2` (GPU shader fallback) to the DirectStorage CPU-worker path (`DESTINATION_MEMORY`, recorded as `zstd_tier2_cpu` in loader fallbacks), which is faster than the tier-2 shader fallback on the benchmark host. Explicit `dsgd_extension/codec_route_zstd = "gpu"` or `DSContext.set_codec_route(DSRequest.COMPRESSION_ZSTD, DSContext.CODEC_ROUTE_GPU)` opts tier `2` into the GPU shader fallback; `codec_route_zstd = "cpu"` or `CODEC_ROUTE_CPU` forces the DirectStorage CPU-worker path (`codec_route_cpu`). Set `use_gpu_zstd_decompression` to `false` to force libzstd CPU decode. Tier `1` (CPU fallback), tier `0`, and a 1.3 runtime stay on the libzstd CPU path and record `zstd_gpu_unavailable`. Zstd prewarm follows the same tier, route, and setting gate (`prewarm_gpu_async` applies the same per-payload routes); on a non-GPU-tier Win32 backend, Zstd prewarm entries are skipped (counted in `get_capability_report()["prewarm_skipped_unsupported_codec"]` with one warning per batch) and load on demand through the loader. `get_capability_report()["codecs"]` exposes canonical `gdeflate` and `zstd` records (tier, label, `gpu_available`, `enabled`, `route`, `effective_route`, `queue_type`, `backend`); legacy `zstd_support_tier` and `zstd_gpu_available` remain as Zstd queue-family projections and report `0`/`false` on `SoftwareFallback`, where the canonical Zstd tier is `1` (`CPU_FALLBACK`). `is_gpu_decompression_enabled_for(format)` is the codec-scoped gate; legacy `is_gpu_decompression_enabled()` remains GDeflate-only.
- **Render-thread affinity**: The GPU path requires the render thread. Under the default `rendering/driver/threads/thread_model` (`Safe`) the main thread *is* the render thread, so a `ResourceLoader.load()` on the main thread uploads straight to VRAM. Background loads (`load_threaded_request()`, `use_sub_threads`) always run on a worker thread and decompress on the CPU, and under the experimental `Separate` model every load does. Neither is silent: `DSContext.get_capability_report()` carries `loader_gpu_loads`, `loader_hits` (`loader_cache_hits` alias), `loader_double_loads`, and `loader_cpu_fallbacks` (per-reason counts), and the first thread-affinity fallback logs one warning per session naming the two ways to reach the GPU path - a main-thread load, or `DSPreloader.prewarm_gpu_async()`. A texture that was prewarmed is served from `DSTextureCache` on the next `ResourceLoader` load, so a worker-thread load of a prewarmed asset is a cache hit and pays no CPU decompression.
- **Texture-class difference (`Texture2DRD` vs. `ImageTexture`)**: On Windows D3D12 (default `Safe` thread model), **both** main-thread `.dspkg` drop-in `ResourceLoader.load()` calls and GPU prewarm (`DSPreloader.prewarm_gpu_async()`) take the GPU path and return `Texture2DRD` (a different class from Godot's `CompressedTexture2D` / `ImageTexture`). Off-render-thread `ResourceLoader.load_threaded_request()` loads without prior prewarm, `compatibility/as_image_texture`, PCK-embedded `.dstex` payloads, the `Separate` thread model, and non-D3D12 / software-fallback configurations fall back to CPU-uploaded `ImageTexture`.
- **Drop-in expectation**: Migrating textures to `.dstex` while keeping unmodified `ResourceLoader.load()` calls primarily delivers exported footprint reduction (for VRAM-compressed textures) and helps on slower or bandwidth-bound storage; it is not a general cold-boot speedup on NVMe because unbatched loads execute synchronously one texture at a time. Achieving real cold-boot or level-load speedups requires batched prewarming (`DSGD.request_load()`, `DSGD.load_and_mount_async()`, `DSGD.prewarm()`, or `DSPreloader`; see [Minimum Integration Guide](minimum-improvement-guide.md) and [Which API Should I Use?](dsgd-facade-guide.md#which-api-should-i-use)). For scene entry, `DSGD.mount_scene_async()` `budget_usec` slices node instantiation and attachment only, not `_ready()` cascades or first-frame shader/PSO compilation; smoothing a real mount frame also requires `warm_pso = true` and/or `staged_reveal = true` (plus light `_ready()` work). See [Scene Mounting & Progressive Attach](scene-mounting-and-progressive-attach.md).
- **Custom Godot Engine builds**: Direct GPU decompression requires Godot compiled with the D3D12 driver enabled (`d3d12=yes`). See [Custom Godot Builds](custom-godot-builds.md).
- **File I/O mode by volume**: By default (`dsgd_extension/allow_directstorage_without_bypassio = true`), DirectStorage initializes on any local Windows volume (UNC network shares are excluded). BypassIO is used on NVMe + NTFS volumes when allowed by the OS and drivers; other non-rotational local volumes (SATA/ATA/USB/SD/exFAT/RAID/virtual disks) use standard unbuffered I/O while keeping GPU GDeflate; rotational volumes automatically switch to buffered I/O (`ForceFileBuffering`) with BypassIO disabled. Setting `dsgd_extension/allow_directstorage_without_bypassio = false` restores the legacy NVMe/SATA/ATA + NTFS restriction. The choice is process-wide and is taken from the volume passed to `initialize_ds_for_path()`, or from `res://` for default startup. Initialize DirectStorage before querying capabilities; a capability probe that runs first fixes the I/O mode from `res://`.

### Frame cost on low-end GPUs (measured)

Compression buys disk bandwidth and spends GPU time. On a GTX 1050 Ti at 1920x1080, streaming 32 uncompressed 1024x1024 textures added about 0.02 ms to the median frame, while the same textures as GDeflate added about 0.36 ms at idle and about 1.06 ms while a synthetic GPU load was running; the 95th-percentile frame was 12–15 ms worse during the compressed stream. Throughput moved the other way: the compressed set delivered 2.06 GB/s of logical bytes versus 1.70 GB/s uncompressed at idle, and the two converged (about 1.4–1.5 GB/s) under load.

If you are frame-bound on a low-end or integrated GPU rather than bandwidth-bound, set `dsgd_extension/disable_gpu_decompression` so decoding happens on the CPU, and budget for the tail. Reproduce with [`project/benchmark/bench_gpu_contention.gd`](../project/benchmark/bench_gpu_contention.gd); these numbers are machine-specific and only comparable within one run set.

---

## 2. Async Texture Prewarm

For level transitions, textures can be streamed ahead of the scene bind with zero main-thread waits. The GDScript helpers live in [`ds_preloader.gd`](../project/addons/directstorage_accelerator/scripts/ds_preloader.gd) (`DSPreloader`), and the per-frame drain lives in the `DSRuntime` autoload (`collect` -> `flush_stream_async()` -> `poll_completed()` -> progress).

### Option A: One-Call Scene Prewarm (`prewarm_scene_async`)

For most level transitions, `DSPreloader.prewarm_scene_async()` handles both texture prewarming and threaded scene loading in one `await`:

```gdscript
var packed: PackedScene = await DSPreloader.prewarm_scene_async(
    "res://levels/level1.tscn",
    PackedStringArray(), # extra_scan_dirs
    16,                  # chunk_size
    true,                # prefer_gpu (auto-routed to System RAM on integrated GPUs)
    0,                   # max_chunk_bytes (0 = native 16 MiB cap; use DSPreloader.BACKGROUND_GPU_CHUNK_BYTES for background streaming)
    func(stage: String, progress: float) -> void:
        # stage is "textures" (0.0..0.5), "scene" (0.5..1.0), or "done" (1.0)
        progress_bar.value = progress * 100.0
)
```

- **Stage 1 (`"textures"`, `0.0..0.5`)**: collects scene texture dependencies (or uses `precollected_deps` if provided) and streams them into `DSTextureCache`.
- **Stage 2 (`"scene"`, `0.5..1.0`)**: loads the `PackedScene` in the background via Godot's threaded loader so dependencies bind from cache with zero CPU fallbacks, then emits `"done"` (`1.0`).
- Returns `null` on failure or cancellation; falls back to `ResourceLoader.load(..., CACHE_MODE_REUSE)` if the `DSRuntime` autoload is unavailable.
- For cancellable flows without `await`, use `DSPreloader.start_scene_prewarm()` (returns a `scene_tag`) and `DSPreloader.cancel_scene_prewarm(scene_tag)`.

If you also want a loading screen overlay handled for you, `DSPreloader.load_scene_with_loading_screen()` wraps `prewarm_scene_async()`, keeps the overlay visible across `instantiate()` + `add_child()` + one drawn frame so driver PSO/shader compilation finishes before gameplay is revealed, and falls back to a frame-budgeted sync `ResourceLoader.load()` loop (60 FPS) when async prewarm is unavailable.

### Option B: Manual Collect + Tag-Based Prewarm

When you need direct control over the texture list or want to manage a prewarm tag yourself:

1. **Collect** prewarmable engine paths (recursive `ResourceLoader.get_dependencies()` + `DirAccess` sweep, projector/EXR filtered; `DSPreloader` collects `.png`, `.jpg`, `.jpeg`, and `.webp` authoring paths, while `.tga` and `.dds` load through `ResourceLoader` and are not in `DSPreloader.PREWARMABLE_EXTENSIONS`):
   ```gdscript
   var deps: PackedStringArray = DSPreloader.collect_scene_textures("res://levels/level1.tscn")
   ```
2. **Prewarm** (non-blocking, returns a stream tag; `DSPreloader.prewarm_async()` and `DSPreloader.prewarm_gpu_async()` register progress tracking via `DSRuntime.track_prewarm(tag)` automatically, whereas manual `track_prewarm` opt-in is only needed when calling `DSTextureCache.prewarm_async()` directly), then **bind with `CACHE_MODE_REUSE`** so the scene resolver reuses the resident textures with zero disk re-reads:
   ```gdscript
   var tag: int = DSPreloader.prewarm_async(deps) # or DSPreloader.prewarm_gpu_async(deps) on Windows D3D12
   await DSPreloader.await_prewarm_finished(tag) # or poll DSPreloader.get_prewarm_progress(tag) for a bar
   var packed := ResourceLoader.load("res://levels/level1.tscn", "PackedScene", ResourceLoader.CACHE_MODE_REUSE) as PackedScene
   ```
   `CACHE_MODE_IGNORE` and `CACHE_MODE_REPLACE` bypass the cache and waste the prewarm - always use `CACHE_MODE_REUSE` for the post-prewarm scene load.

### Option C: Facade Batch Prewarm (`DSGD.prewarm`)

When calling through the high-level `DSGD` facade, `DSGD.prewarm()` accepts a mix of engine texture paths and `.tscn`/`.scn` scene paths (resolving `uid://` entries first) and returns a `DSPrewarmTask`:

```gdscript
var task: DSPrewarmTask = DSGD.prewarm(PackedStringArray([
	"res://levels/level1.tscn",
	"res://ui/hud_atlas.png",
]))
if not task.is_done():
	var result: Array = await task.finished # (completed, total, cancelled)
if task.is_failed():
	push_warning("Prewarm could not start: " + task.get_error())
```

- **Check `is_done()` before awaiting**: an empty, already-resident, unresolvable, or unavailable batch finishes synchronously.
- **Request counts, not input paths**: `total` is the number of enqueued stream requests. Resident textures are skipped natively, so `(0, 0)` with an empty `get_error()` means nothing needed streaming. `is_failed()` is only `true` when prewarm could not be started (for example when `DSRuntime` or the stream driver is unavailable).
- **`prefer_gpu` default**: leaving `prefer_gpu` as `null` inherits `DSGD.get_debug_prefer_gpu()`; passing `false` forces System RAM `ImageTexture` prewarm for that batch. The session-wide `DSGD.set_prefer_gpu(false)` is a hard gate, so an explicit `true` cannot re-enable GPU prewarm while the session preference is false.
- **Synchronous scene expansion**: scene paths expand through `DSPreloader.collect_scene_textures()` on the caller's thread (one archive open per scene in exported builds), unlike `DSGD.request_load()` which prepares scene dependencies off-thread.

### Cancellable Two-Stage Scene Prewarm (`start_scene_prewarm`)

When you want non-blocking progress polling and mid-load cancellation without awaiting `prewarm_scene_async()`, use `DSPreloader.start_scene_prewarm()` with `/root/DSRuntime` (see [`project/demo/loaders/ds_gpu_paced_loader.gd`](../project/demo/loaders/ds_gpu_paced_loader.gd)):

```gdscript
var scene_tag: int = DSPreloader.start_scene_prewarm(
	scene_path, PackedStringArray(), 16, true, 0, deps
)
while not DSRuntime.is_scene_prewarm_complete(scene_tag):
	var state: Dictionary = DSRuntime.get_scene_prewarm_state(scene_tag)
	# state["stage"] is "textures", "scene", "cancelling", or "done"
	# state["progress"] is 0.0..1.0; state["tex_tag"] holds the Stage 1 texture tag
	await get_tree().process_frame

var packed: PackedScene = DSRuntime.take_scene_prewarm_result(scene_tag)
```

- `DSRuntime` also emits `scene_prewarm_progress(scene_tag, stage, progress)` and `scene_prewarm_finished(scene_tag, scene_path, packed_scene)`.
- `take_scene_prewarm_result(scene_tag)` returns the loaded `PackedScene` and clears `DSRuntime`'s internal reference so the runtime does not retain it after handoff.
- `DSPreloader.cancel_scene_prewarm(scene_tag)` cancels Stage 1 texture streaming immediately; during Stage 2, it transitions to `"cancelling"` and drains `ResourceLoader.load_threaded_get()` safely on completion before emitting `scene_prewarm_finished(..., null)`.

### Active-Gameplay Background Streaming (`set_background_pacing`)

By default, `DSRuntime` runs in **loading-screen mode** (`DSRuntime.set_background_pacing(false)`), maximizing throughput (up to 8 GPU chunks per frame within a 5 ms budget). When streaming during **active gameplay or a live 3D menu**, switch to background pacing so frame pacing stays smooth:

```gdscript
DSRuntime.set_background_pacing(true)
var tag: int = DSPreloader.prewarm_gpu_async(
	deps,
	1,                                    # chunk_size = 1
	true,                                 # prefer_gpu
	DSPreloader.BACKGROUND_GPU_CHUNK_BYTES # 2 MiB per-frame D3D12 allocation cap
)
# ...
# When a loading screen takes over (e.g. player clicks Play):
DSRuntime.set_background_pacing(false)
```

- With `set_background_pacing(true)`, `DSRuntime` drives an adaptive sliding GPU window (`DSStreamDriver::step_gpu_window`), gates `pump_gpu_prewarm()` with a 4-chunk posted cap (and a `<= 4096 MiB` discrete GPU guardrail capped at 1 chunk, or 2 when warm), uses VSync/`Engine.max_fps`-aware frame-headroom thresholds on fast scenes, and runs an AIMD-paced CPU/RAM pump. Naturally slow scenes whose idle frame-time baseline exceeds the render target by more than 5% switch to baseline-relative thresholds: warm/mild/heavy sit at bounded regression above the measured baseline (+2/+5/+14 ms maximum headroom, baseline capped at 100 ms), hysteresis exits only at or below the target, frames over 250 ms are ignored for baseline calibration, configured mild/heavy GPU pump strides are scaled toward the 16.6 ms reference frame time when the baseline is slower than 60 FPS (never below stride 1), and the background GPU window is capped at 2 chunks. Both 2D and multi-layer `2D_ARRAY` `.dstex` textures (including `BC6H` HDR textures and `LightmapGI` atlases) are eligible for GPU prewarm.
- When GPU prewarm is unavailable and background pacing is active, `DSRuntime.start_scene_prewarm()` automatically selects `DSTextureCache.prewarm_cpu_paced_async(deps)`. Manual callers can also call `DSTextureCache.prewarm_cpu_paced_async(deps)` directly (remembering to call `DSRuntime.track_prewarm(tag)` if progress signals are needed).
- **Budget-aware prewarm admission**: `DSPreloader.prewarm_async()`, `DSPreloader.prewarm_gpu_async()`, and `DSTextureCache.prewarm_cpu_paced_async()` treat `paths` in priority order. Entry admission uses the configured `dsgd_extension/texture_cache_max_entries` cap; paths beyond it are deferred to normal on-demand load with one summary warning, and tag progress counts only admitted requests. The `dsgd_extension/texture_cache_max_vram_mb` byte budget is a retention/eviction target for ordinary evictable cache entries and does not truncate active-scene prewarm: deferred textures would still load into the same VRAM on demand and lose the render-thread GPU path. Unconsumed prewarm entries stay protected from retention eviction until consumed or cleared, then normal byte/LRU eviction applies. Scene dependency lists resolved from the index or crawl are sorted and carry no first-frame priority.

### Per-Device Streaming Presets

VRAM/UMA signals from `DSContext.get_gpu_adapter_info()` still govern cache and staging limits. Two GPUs with the same VRAM can differ sharply in GDeflate throughput, so `DSRuntime` also exposes live streaming presets for in-game Graphics menus:

```gdscript
DSRuntime.set_background_pacing(true)
DSRuntime.apply_streaming_profile(DSRuntime.StreamingProfile.PROFILE_SMOOTH)
# Partial overrides switch the profile to PROFILE_CUSTOM.
DSRuntime.set_pacing_config({"gpu_bg_budget_usec": 1500, "gpu_bg_max_window_chunks": 2})
var effective: Dictionary = DSRuntime.get_pacing_config()
DSPreloader.prewarm_gpu_async(deps)  # max_chunk_bytes = 0 auto-uses gpu_bg_default_chunk_bytes
```

`PROFILE_BALANCED` reproduces the previous hardcoded defaults exactly. The other presets are:

| Key | SMOOTH | BALANCED | FAST |
| :--- | :--- | :--- | :--- |
| `gpu_loading_max_chunks_per_frame` | 8 | 8 | 8 |
| `gpu_loading_budget_usec` | 5000 | 5000 | 5000 |
| `gpu_bg_max_window_chunks` | 1 | 4 | 8 |
| `gpu_bg_budget_usec` | 1000 | 2000 | 4000 |
| `gpu_bg_default_chunk_bytes` | 1 MiB | 2 MiB | 4 MiB |
| `gpu_pump_stride_mild` | 4 | 3 | 2 |
| `gpu_pump_stride_heavy` | 10 | 8 | 4 |
| `cpu_bg_max_items` | 16 | 32 | 64 |
| `cpu_bg_max_bytes` | 16 MiB | 32 MiB | 64 MiB |
| `cpu_bg_max_bytes_per_call` | 16 MiB | 16 MiB | 16 MiB |

Loading-screen throttles and the 16 MiB per-call CPU dispatch cap stay unchanged across presets because they protect the two-slot Win32 batch pipeline. Every value is clamped by `set_pacing_config()`; unknown keys are ignored with a warning. The native `DSContext.set_stream_pacing_config()` entry point applies the same range clamps at the C++ trust boundary, so a direct script call cannot bypass `DSRuntime` to push a degenerate value. Changing profile clamps the active windows immediately but preserves frame-time EMA and tracked tags.

### Streaming Pressure Signal & Health Snapshot

Same-VRAM GPUs of different generations finish GDeflate dispatches at very different rates. Instead of a GPU model table, react to the frame-time pressure `DSRuntime` already measures:

```gdscript
DSRuntime.set_background_pacing(true)
DSRuntime.streaming_pressure_changed.connect(_on_streaming_pressure)

func _on_streaming_pressure(label: String, ema_ms: float) -> void:
    if label == "heavy":
        DSRuntime.apply_streaming_profile(DSRuntime.StreamingProfile.PROFILE_SMOOTH)
    elif label == "warm":
        DSRuntime.apply_streaming_profile(DSRuntime.StreamingProfile.PROFILE_BALANCED)

var health: Dictionary = DSRuntime.get_streaming_health()
```

`streaming_pressure_changed` fires only when the adaptive slice label changes between `"warm"`, `"mild"`, and `"heavy"`, never per frame. `get_streaming_health()` returns a fresh dictionary with `label`, `ema_ms`, `baseline_ms`, `warm`, `mild`, `heavy`, `background_pacing`, `profile`, `gpu_decompression_enabled`, and `frame_window`. Treat it as a pull snapshot for a HUD timer (roughly once per second), not a per-frame poll. `frame_window` is empty on extension builds without `DSProfiler.get_frame_window_stats()`. VRAM/UMA signals still govern cache and staging limits, and the extension never changes `disable_gpu_decompression` on the game's behalf. The per-frame slice, AIMD and task state lives in the native `DSContext` stream coordinator; `DSRuntime` forwards one `tick_stream()` call per frame and emits Godot signals only on real transitions. `get_slice_stats()` and `get_streaming_health()` keep their existing keys and read from that native state.

### Off-Thread Discovery & Archive Fast Paths (`WorkerThreadPool`, v5 Scene Index, `extra_scan_dirs`)

On large scenes, `DSPreloader.collect_scene_textures()` and native prewarm enqueuing can hitch Frame 1/2 if run synchronously on the main thread:

- **Offload collection to `WorkerThreadPool`**: run `DSPreloader.collect_scene_textures(...)` inside `WorkerThreadPool.add_task(...)` and poll `is_task_completed()` per frame before starting the prewarm. `DSRuntime.start_scene_prewarm()` already offloads the native prewarm enqueue step onto `WorkerThreadPool` automatically; if you call `DSTextureCache.prewarm_gpu_async()` / `prewarm_async()` on a worker thread yourself, keep `DSRuntime.track_prewarm(tag)` on the main thread.
- **v5 prebuilt scene-dependency index & `extra_scan_dirs` TOC fast path**: in exported builds (or when `dsgd_extension/force_archive_resolution` is enabled), v5 archives ship a prebuilt O(1) scene-dependency index (`DSPkg.has_scene_dependencies()` / `get_scene_dependencies()`) that resolves a scene's `.dstex` dependencies without `extra_scan_dirs`. Passing non-empty `extra_scan_dirs` merges the Tier 1 index with a Tier 2 scan of the open `DSPkg` table of contents in under 0.5 ms instead of a 100+ ms recursive `ResourceLoader.get_dependencies()` walk. On v3+ archives, `as_image_texture` exclusion flags are read straight from the TOC with zero `.import` disk reads. (`dsgd_extension/skip_archive_import_check = true` bypasses the exclusion check for legacy v1/v2 archives when no excluded imports exist.)

### Speculative Preloading, Tag Adoption & Cancellation

For live menus or hub worlds that speculatively preload the next level:

- **Wait for the first rendered frame**: defer speculative preloads until after boot splash and `await RenderingServer.frame_post_draw`.
- **Adopt instead of restarting**: if the player starts the level while a speculative prewarm is already in flight, adopt the active tag (or `scene_tag`), flip `DSRuntime.set_background_pacing(false)` so the remaining assets finish at full loading-screen speed, and await completion.
- **Cancel and drain cleanly**: on Cancel, Quit, or Load Error, call `DSPreloader.cancel_prewarm(tag)` (or `DSPreloader.cancel_scene_prewarm(scene_tag)`). If your game also started its own `ResourceLoader.load_threaded_request()`, drain it with `ResourceLoader.load_threaded_get()` and drop the reference before calling `DSTextureCache.clear_unused()`. Textures already stored by a cancelled prewarm stay protected from the `texture_cache_max_vram_mb` retention budget and count against `texture_cache_max_entries` for subsequent prewarm batches until consumed or reclaimed with `DSTextureCache.clear_unused()` (or `DSGD.release_unused()`).

---

## 3. Cache Ownership & Residency

`DSPreloader` drives the streaming queue and reports its state; it deliberately does not make policy decisions for the game.

- **Residency is intentional.** `DSTextureCache` keeps prewarmed textures resident after a scene swap, so memory staying high (roughly one level's worth of textures) is the cache working, not a leak. Resident entries load again with no disk read. On 4-6 GB discrete GPUs (`3584`-`7167` MiB), `dsgd_extension/texture_cache_max_vram_mb=0` with both `auto_tune_for_low_vram_gpu=true` and `auto_tune_texture_cache_vram_budget=true` (the defaults) derives a `1280 MiB` retention byte budget in addition to `texture_cache_max_entries`. That budget is a retention/eviction target for ordinary evictable entries; active-scene prewarm and live/held textures are not deferred or evicted by it, so they may keep the cache temporarily over budget until consumed or released. Set `auto_tune_texture_cache_vram_budget=false` to keep `0` as disabled, or set a positive `texture_cache_max_vram_mb` / call runtime `DSTextureCache.set_max_vram_mb()` to override auto-tune. These cache and auto-tune project settings are read at startup when `DSTextureCache` is constructed during module initialization, so calling `ProjectSettings.set_setting()` after startup does not reconfigure the live cache; use runtime `DSTextureCache.set_max_vram_mb()` or `DSGD.set_vram_budget_mb()` for live budget changes.
- **Releasing a level's GPU resources is the game's job.** Drop the references the scene held (`PackedScene` and node references), `queue_free()` the old scene, wait for `process_frame` plus `RenderingServer.frame_post_draw`, and then call `DSTextureCache.clear_unused()`; entries that still have a live reference are kept. Judge the result by whether you are still hitting your session's own best throughput, not by a fixed millisecond budget - the same byte count is cheap with memory headroom and slow when the system is paging.
- **The addon will not warn you about scene teardown.** A slow quit is the engine freeing the scene graph plus the driver releasing memory; `DSPreloader` does not watch for it and emits nothing. Do not wait for a warning that will never come.
- **Eviction granularity is per call, not per microsecond.** There is no `clear_unused_budget()`, and none is planned: the call itself is not where the time goes. To spread the cost, release references in stages and call `clear_unused()` after each stage.

---

## 4. Stall Detection & Diagnostics

Use `stall_timeout_msec` in `await_prewarm_finished()` so a wedged load is one call instead of three pollers:

```gdscript
# Returns false (and cancels the tag) instead of polling forever.
var ok: bool = await DSPreloader.await_prewarm_finished(tag, on_progress, 8000, on_stall)
if not ok:
    # {"progress": Vector2i, "complete": bool, "pending": int, "unbuilt": int,
    #  "unbuilt_cpu": int, "unbuilt_gpu": int}
    push_warning("prewarm wedged: %s" % DSPreloader.get_prewarm_state(tag))
    # fall back to the synchronous load path here
```

`stall_timeout_msec = 0` keeps the historical "poll until done" behaviour, so existing callers need no change. The stall check watches progress *and* the pending/unbuilt counters, because a batch can finish every request and still be building textures.

---

## 5. Runtime API & Export Resolution

The native classes are documented in Godot's Editor Help (`doc_classes/`) and support Ctrl-click navigation from GDScript:

- `DSContext`: initialize DirectStorage hardware queues and staging buffers, enqueue `DSRequest` objects, execute synchronous (`flush_batch`) or asynchronous (`flush_batch_async`) batches, handle completion signals (`batch_completed`, `batch_failed`), and query drive/GPU capabilities.
- `DSRequest`: configure source file paths, byte ranges, compression format (`COMPRESSION_NONE`, `COMPRESSION_GDEFLATE`), destination target (`DESTINATION_MEMORY`, `DESTINATION_GPU_BUFFER`, `DESTINATION_GPU_TEXTURE`), subresource ranges, request priorities (`PRIORITY_LOW`, `PRIORITY_NORMAL`, `PRIORITY_HIGH`), and query execution status.
- `DSTex`: create or inspect `.dstex` (v1, v2, and v3) files and retrieve per-mip footprint metadata (`mip_offsets`, `mip_sizes`, `mip_uncompressed_sizes`, `mip_row_pitches`).
- `DSPkg`: build or read bundled `.dspkg` archives (v1–v5) with per-entry GPU mip tables, flags, and optional TOC encryption.
- `GDeflateCompressor` and `GDeflateDecompressor`: encode and decode GDeflate tile-compressed payloads with configurable thread pools.
- `DSTextureCache`: inspect or manage the runtime texture LRU cache.
- `DSErrorHandler` and `DSProfiler`: monitor asynchronous DirectStorage kernel errors, measure physical storage throughput, and inspect logical decompression metrics.

`DSContext`, `DSErrorHandler`, `DSProfiler`, and `DSTextureCache` are registered as Engine singletons (`Engine.get_singleton("DSContext")`, etc.).

### Per-Device CPU Budget (`DSContext.set_max_cpu_threads`)

Use `DSContext.get_gpu_adapter_info()` to learn the device family, then `DSContext.set_max_cpu_threads()` as a live "Streaming CPU" preset. `0` restores auto (logical processors capped at 16 and by the engine worker pool); `1`-`32` is clamped and bounded by that pool.

```gdscript
var ctx: Object = Engine.get_singleton("DSContext")
var adapter: Dictionary = ctx.get_gpu_adapter_info()
ctx.set_max_cpu_threads(2 if bool(adapter.get("is_uma", false)) else 0)
```

The budget applies immediately to preloader CPU offloads, GDeflate compression/decompression, and fallback-backend dispatch throttling. The Win32 DirectStorage CPU decompression pool and the fallback backend's worker-thread count are fixed when those backends initialize, so changing those needs `shutdown_ds()` + `initialize_ds()`. `DSContext.reset_runtime_overrides()` clears the setter's override and recomputes from `dsgd_extension/max_cpu_threads` immediately.

### Low-Level D3D12 GPU Destination State Contract

This note applies to developers calling the low-level `DSRequest` / `DSContext` GPU destination APIs directly (`DESTINATION_GPU_TEXTURE`, `DESTINATION_GPU_BUFFER`). Standard `ResourceLoader` and `DSPreloader` users do not need to manage D3D12 resource states.

DirectStorage requires destination textures to be in the D3D12 `COMMON` state. Godot only creates a fresh texture in `COMMON` when Enhanced Barriers are available (or cross-family relaxed casting applies). On adapters without either, a freshly created texture starts in `COPY_DEST` instead, and GPU destination behavior is unverified there; use a memory destination (`DESTINATION_MEMORY`) on those adapters when strict compliance matters. For exact method contracts, see the in-editor Help (`doc_classes/`) for `DSRequest.set_destination_resource()` and `DSContext.create_destination_texture()`.

### Export Packaging & Runtime Archive Discovery

During export, [`ds_export_plugin.gd`](../project/addons/directstorage_accelerator/scripts/ds_export_plugin.gd) intercepts `.dstex`-backed textures, indexes each entry under both its logical `res://` path and its `.godot/imported/*.dstex` remap path, calls `skip()` to strip texture payloads from the `.pck` (while preserving `.import` files), aligns multi-mip payloads to 512-byte D3D12 boundaries, and writes the archive (`textures.dspkg` by default, configurable via `dsgd_extension/archive_name`) beside the exported executable.

At runtime, `DSRuntime` discovers the archive (`dsgd_extension/archive_name`, `res://`, or `OS.get_executable_path().get_base_dir()`) with a 64-bit archive id pairing check, and `DSResourceFormatLoader` intercepts standard `ResourceLoader.load()` and `load_threaded_request()` calls transparently. For the full export decision table, fail-closed rules, and archive layout contract, see [Export & Archive Behaviour](for_developers/export-and-archive-behaviour.md).

---

## Related Documents

- [Diagnostics, Profiling & Benchmarking](diagnostics-and-profiling.md) - `DSProfiler`, `DSContext` capability/loader diagnostics, `DSRuntime` slice telemetry, and mode-switching
- [DSGD Facade Guide](dsgd-facade-guide.md) - High-level `DSGD.*` replacements for Godot loading, `add_child()`, mounting, and cache residency
- [Benchmarks & Performance Analysis](benchmarks.md) - Measured cold-boot, background-streaming, and memory-reclaim results (`arena_v2` and `bistro_v2`)
- [Texture Import & Compression (.dstex)](import-and-compression.md) - `.dstex` workflow, GDeflate level guidance, and chunked payloads
- [Addon Reference](../project/addons/directstorage_accelerator/README.md) - `texture_cache_enabled`, `texture_cache_max_entries`, `texture_cache_max_vram_mb`, `auto_tune_texture_cache_vram_budget`, and auto-tune settings
- [Custom Godot Builds](custom-godot-builds.md) - Building Godot from source with D3D12 enabled
- [Export & Archive Behaviour](for_developers/export-and-archive-behaviour.md) - Developer internals for export packaging and archive layout
- [Demo Project (`project/README.md`)](../project/README.md) - F5 A/B benchmark and 7-mode loading demo setup (EditorScript / headless CLI procedural asset generation)
