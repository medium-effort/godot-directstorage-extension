# Texture Import & Compression (.dstex)

This guide covers how `dsgd` imports `.dstex` textures, handles non-multiple-of-4 dimensions, tunes GDeflate compression levels, and splits large mips into chunked payloads.

For full tables of **DSTexture Import Settings** and **Project Settings (`dsgd_extension/*`)**, see the [Addon Reference](../project/addons/directstorage_accelerator/README.md).

---

## 1. Editor Workflow & `.dstex` Format

When `dsgd` plugin is enabled, it registers the `DSRuntime` autoload, the `DirectStorage Texture` (`2D`) and `DirectStorage Texture2DArray` (`2D_ARRAY`) importers, and the `dsgd Extension` export plugin.

The autoload entry is written to `project.godot` when the plugin is enabled and removed only when you disable the plugin again - commit it with the rest of your project settings. Closing the editor keeps it, because standalone and exported builds need that node to drive the asynchronous prewarm queue. With `dsgd_extension/track_imports` enabled (default), the plugin also records a manifest of `.dstex` `.import` sidecars; if the addon is disabled across an editor restart and Godot overwrites those sidecars, re-enabling the plugin can detect and restore them (controlled by `dsgd_extension/auto_restore_imports_on_enable`, or manually via **Project > Tools > dsgd Tools... (DirectStorage) > Rebuild DirectStorage import manifest...**).

On Windows, enabling the plugin automatically opens the Runtime Manager dialog if `dstoragecore.dll` is not installed yet; on startup the plugin also checks `.gdextension` manifest health and warns in the Output panel if the native library is missing, duplicated, or loaded from an unexpected path. Whenever you open a scene in the editor, the plugin scans `Light3D.light_projector` and `Decal` nodes and prints a yellow Output warning listing any textures bound to `Texture2DRD` that should be re-imported with `compatibility/as_image_texture`.

The 2D importer converts `.png`, `.jpg`, `.jpeg`, `.webp`, `.tga`, and `.dds` sources into `.dstex` (version 2, or version 3 when the source is not a multiple of 4 pixels, a mip is split into chunks, `compression/disk_compression` is `None`/Zstd or GDeflate does not shrink the payload, or `depth_or_layers > 0`) resources with D3D12-aligned footprints (256-byte row pitch alignment and 512-byte mip placement alignment) for direct hardware decompression. The **DirectStorage Texture2DArray** (`directstorage_texture_2d_array`) importer handles `.exr` and layered `LightmapGI` atlases as v3 `2D_ARRAY` `.dstex` assets (governed by `dsgd_extension/auto_convert_baked_lightmaps`, `dsgd_extension/warn_on_non_dsgd_lightmaps`, and `dsgd_extension/skip_compression_on_single_layer_lightmap`). Non-multiple-of-4 sources keep their authoring dimensions as the logical size in the v3 header while the payload stores the 4-pixel-aligned footprint; the loader applies a size override so the texture reports and renders at its logical size on the CPU/`ImageTexture` path. GPU-decoded textures wrap the padded storage footprint in `Texture2DRD`, which has no size setter and therefore reports the storage size (for example `100x52`); enable `compatibility/as_image_texture` when the authoring size must be reported. Both 2D and layered `2D_ARRAY` `BC6H` (`BPTC_RGBF` / `BPTC_RGBFU`) HDR textures are eligible for GPU prewarm.

Three presets are provided: **3D (Streaming)** (the default), **CPU / ImageTexture (2D, UI, Decals)** (uncompressed, no mipmaps, CPU-loaded), and **Project Default**, which follows `dsgd_extension/default_import_profile`. The on-disk codec (`compression/disk_compression`, `0` = None, `1` = GDeflate, `2` = Zstd) defaults to `dsgd_extension/default_import_disk_compression` (default `1`); new imports and migration-tool sidecars without an explicit stored value follow it, while existing `.import` files keep their stored values on reimport. Zstd import writes independent row-aligned frames of about 256 KiB (`compression/zstd_level`, `1`-`19`, default `3`) and requires an editor/debug build; template_release game runtimes only carry the decoder. A pure 2D project should normally use Godot's own `Texture2D` importer instead of this addon.

> [!NOTE]
> **Godot 4.8 opt-in texture streaming:** Textures imported as `.dstex` cannot use Godot 4.8's opt-in texture streaming until `dsgd` adds mip-level streaming support. Keep textures on Godot's built-in `.ctex` importer if you need that feature today.

---

## 2. GDeflate Compression Level

`compression/gdeflate_level` (`1–12`, default `3`) trades **import time** for a smaller `.dstex` file on disk. It does **not** affect runtime decompression speed - GPU and CPU decode cost is identical per byte at every level.

As a rule of thumb:

- **Level `3` (Default)**: Virtually the same import speed as level `1`, while capturing a free size win:
  - **Photographic 3D textures (S3TC/BC1/BC5)**: ~1–2% smaller than level 1 (albedo gains most, ORM/masks gain least).
  - **Stylized / flat-color 3D art (S3TC)**: ~3–15% smaller than level 1.
  - **Large uncompressed textures (`compression/mode = 1`)**: ~6–27% smaller than level 1 (tiny UI icons only save a few bytes).
- **Level `6`**: Roughly **1.5–2x slower** to import for another **2–10%** size reduction. Worth considering for release-only packaging of large stylized or uncompressed assets.
- **Levels `9–12`**: **6–12x slower** to import (the libdeflate cliff) for only a few extra percent. Avoid these for day-to-day work or CI reimports unless distribution size is critical.

For full per-asset measurement tables and timings, see [GDeflate Compression Level Benchmarks](for_developers/gdeflate-compression-benchmarks.md).

**Size expectations:** GDeflate compression ratios are content-dependent and measured against raw GPU-ready payloads (S3TC/BPTC blocks or raw RGBA8). Stock Godot Lossless `.ctex` uses WebP lossless or PNG and can be smaller on disk than `VRAM Uncompressed` raw+GDeflate `.dstex`; GDeflate is chosen for fast DirectStorage GPU decompression rather than maximum lossless image compression. Newly adopted migration sidecars share the importer's default `compression/gdeflate_level = 3`, while existing sidecars preserve their stored level on Upgrade/Repair.

### Export-Time Zstd Recompression

On export, `dsgd_extension/export_texture_compression` can recompress `.dspkg` payloads to **Zstd 1.5.7** (`2 = Recompress to Zstd`, the default on Linux and macOS) or GDeflate/Uncompressed (`0 = Keep Source` by default on Windows), tuned by `dsgd_extension/texture_recompress_level` (`1-19`, default `3`; clamped to `12` for GDeflate). Zstd uses independent row-aligned frames of about `256 KiB` per GPU request; both `.dstex` and `.dspkg` repacks re-chunk to that geometry regardless of the source chunk size. The shipped DirectStorage 1.4 runtime supports a GPU Zstd path (`dsgd_extension/enable_zstd_gpu_queues` creates the 1.4 queue family; `dsgd_extension/use_gpu_zstd_decompression` enables the GPU-capable tiers and defaults to `true`). The tier-aware default routes Zstd tier `3` (GPU optimized) to the GPU path and tier `2` (GPU shader fallback) to the DirectStorage CPU-worker path (`DESTINATION_MEMORY`), which is faster than the tier-2 GPU fallback on the project benchmark host; set `dsgd_extension/codec_route_zstd` to `gpu` or call `DSContext.set_codec_route(DSRequest.COMPRESSION_ZSTD, DSContext.CODEC_ROUTE_GPU)` to opt in to the tier-2 GPU path, or set `use_gpu_zstd_decompression` to `false` to force libzstd CPU decode on all tiers. On a 1.3 runtime, a non-D3D12 renderer, or the software fallback, Zstd decodes on the CPU via `DSResourceFormatLoader`/`SoftwareFallback`. The capability report exposes canonical `codecs` records for `gdeflate` and `zstd` (`tier` 0-3, `label`, `gpu_available`, `enabled`, `route`, `effective_route`, `queue_type`, `backend`), and legacy `zstd_support_tier` (queue-family tier: `0` absent, `1` CPU fallback, `2` GPU fallback, `3` GPU optimized) and `zstd_gpu_available`. On `SoftwareFallback`, canonical `codecs["zstd"]["tier"]` is `1` (`CPU_FALLBACK`) while legacy `zstd_support_tier` stays `0` because there is no Zstd queue family.

---

## 3. Lossy BLER Conditioning (Opt-in)

`compression/bler_reduction` (default `0` = Off) enables import-time Block-Level Entropy Reduction on VRAM-compressed BCn payloads: `10` = Conservative, `25` = Aggressive. BLER runs after block compression on supported formats (BC1, BC3, BC4, BC5, BC7) and merges similar 4x4 blocks into identical encodings so GDeflate, Zstd, or None finds more matches. The output is ordinary BCn data, so runtime loading needs no reverse transform or DirectStorage 1.4 feature; unsupported formats (such as BC2 or BC6H) and VRAM Uncompressed imports are skipped safely. Both the 2D and layered `Texture2DArray` importers expose the option, and existing `.import` sidecars keep their stored value (missing means Off). Mip chains whose largest mip exceeds 4096x4096 texels (1,048,576 BCn blocks) are returned unchanged; the importer still reports the configured lossy value because the returned byte size is unchanged.

BLER is lossy and permanent for the imported asset. Start with `10` when enabling it and review the affected textures on the target content before using `25`. PSNR is not a sufficient perceptual metric for BLER output; check normal maps, masks, gradients, and small details visually. In the importer log the enabled result is reported as `BLER: 10% (lossy)` (or `25% (lossy)`), and the importer emits a warning when conditioning is applied.

---

## 4. Chunked Payloads

`compression/chunk_size_kb` (default `8192`) splits each mip into independent GDeflate chunks of at most that many uncompressed KiB; `0` restores the legacy one-stream-per-mip layout, which forces the Windows backend to split each mip at load time and to size the staging buffer for a whole mip.

DirectStorage requires every request to fit the staging buffer, so one stream per mip forced `staging_buffer_size_mb` to grow with the largest mip (a 4096x4096 RGBA8 mip is 64 MiB; an 8192x8192 mip is 256 MiB). Chunks decouple the two: the staging floor becomes the largest chunk (8 MiB by default), and the importer warns with the exact number when an asset still exceeds the configured staging size.

Chunk count also spends the queue budget: each chunk is one request, and each submitted batch appends one signal and one set-event, so at most `queue_capacity - 2` requests fit in a batch. The CPU-path loader submits chunked and layered plans in waves bounded by the per-flush request budget (`per_flush_request_budget` on the current queue capacity) instead of falling back above the budget, waiting for each wave to finish before staging the next. Chunked textures are stored in v3 `.dstex` files and v5 `.dspkg` archives; the GPU path uploads each chunk as a row-range texture request and the CPU path reassembles the per-chunk streams. Prewarm supports chunked payloads on both paths: the System RAM path expands one request per chunk, and direct-to-VRAM GPU prewarm emits per-chunk row-range requests in the same shape (`GDeflate`, `NONE` raw slices, and Zstd when the backend reports a GPU-capable Zstd tier; textures whose fan-out exceeds `queue_capacity - 2` stay on the System RAM path). On a Win32 backend without a GPU-capable Zstd tier, Zstd prewarm payloads are skipped and counted in `prewarm_skipped_unsupported_codec`, then loaded on demand through the loader.

---

## Related Documents

- [Runtime Texture Streaming, Prewarm & Caching](runtime-streaming-and-prewarm.md) - GPU/CPU fallback, volume I/O, `DSPreloader`, `DSTextureCache`, and Runtime API
- [Diagnostics, Profiling & Benchmarking](diagnostics-and-profiling.md) - `DSProfiler`, `DSContext` capability/loader diagnostics, `DSRuntime` slice telemetry, and mode-switching
- [Addon Reference](../project/addons/directstorage_accelerator/README.md) - Full `.dstex` import settings, `dsgd_extension/*` Project Settings, and export preset options
- [Binary Format Version History](for_developers/format-versions.md) - `.dstex` (v1–v3) and `.dspkg` (v1–v5) container layouts
- [GDeflate Compression Level Benchmarks](for_developers/gdeflate-compression-benchmarks.md) - Per-asset measurement tables and timings
