# Benchmarks & Performance Analysis

This document summarizes the measured benchmark results behind the performance claims in this repository, using four 5-iteration exported release runs captured on 2026-12-22 (`arena_v3`, `arena_v4`, `bistro_v2`, and `dogwalk`, `2track` suite, `api_line=highlevel`, addon `1.2`, DirectStorage runtime `1.3.0`).

> [!NOTE]
> The standalone `dsgd-benchmark` harness repository used to generate these reports is currently a work in progress and will be published separately later.

---

## 1. Headline Claims Mapped to Measured Results

| Headline Claim | Measured Baseline | Measured DirectStorage (GPU GDeflate) | Ratio | Preset & Metric |
| :--- | ---: | ---: | :---: | :--- |
| **Up to 2.8x faster cold boots** | `2561.2 ms` (Stock Vanilla) | `897.3 ms` | **2.85x** | `arena_v3` Flow 1 True Cold Boot (`2.26x` vs. Tuned 16-Thread Vanilla at `2031.5 ms`) |
| **Up to 2.6x faster texture streaming** | `744.7 MiB/s` (Tuned 16-Thread Vanilla) | `1970.8 MiB/s` (`1989.6 MiB/s` DS Batch) | **2.65x** | `arena_v3` Flow 1 Phase 2 Logical Throughput (`2.60x-2.65x` across all four presets; see note below) |
| **Up to 1.9x smaller exported texture footprint** | `441.8 MiB` (uncompressed S3TC `.ctex`) | `231.4 MiB` (`textures.dspkg`) | **1.91x** | `dogwalk` `main` (100 textures; `zone_b` 60 textures: `263.8 -> 112.8 MiB`, `2.34x` smaller) |

> [!NOTE]
> **Why texture streaming uses `Vanilla Tuned` instead of `Vanilla Stock`:** `Vanilla Stock` (`load_threaded_request` on the `.tscn`) loads `.tscn`/`.res` meshes and materials inside `Ph 2 Stream` (leaving `Ph 3 Bind` near `0.0-0.1 ms`), so dividing texture payload bytes by `Vanilla Stock`'s `Ph 2` time mixes non-texture scene loading into texture throughput (`5.84x` on `bistro_v2`, `7.06x` on `dogwalk`). Comparing `DS GPU GDeflate` against `Vanilla Tuned` (16-thread texture prewarm, which separates `Ph 3 Bind` just like `highlevel` DS) gives an apples-to-apples **`2.60x-2.65x`** across all four presets (`arena_v3`: `2.65x`, `arena_v4`: `2.63x`, `bistro_v2`: `2.60x`, `dogwalk`: `2.62x`), and is slightly conservative because `highlevel` DS folds `Ph 1` discovery into `Ph 2`.

The `1.76x-1.91x` `main` footprint reduction applies to VRAM-compressed S3TC `.ctex` datasets, not stock Godot Lossless WebP/PNG `.ctex` assets. See [Section 7](#7-scope-lossless-migration-caveat--benchmarking-your-game) for lossless migration behavior.

Across the remaining presets:
- **`arena_v4`**: Cold boot drops from `2666.4 ms` to `973.1 ms` (**2.74x** vs. Stock, **2.32x** vs. Tuned at `2257.8 ms`). Phase 2 logical streaming reaches `1955.6 MiB/s` (`1982.4 MiB/s` DS Batch, **2.63x** vs. Tuned's `744.8 MiB/s`), footprint shrinks `1337.7 -> 758.6 MiB` (**1.76x** smaller).
- **`bistro_v2`**: Cold boot drops from `2713.1 ms` to `1303.2 ms` (**2.08x** vs. Stock, **2.30x** vs. Tuned at `2996.1 ms`). Phase 2 logical streaming reaches `2029.8 MiB/s` (`2137.2 MiB/s` DS Batch, **2.60x** vs. Tuned's `781.1 MiB/s`). Footprint shrinks `917.4 -> 500.9 MiB` (**1.83x** smaller; `zone_b` `485.3 -> 242.1 MiB`, **2.00x** smaller).
- **`dogwalk`**: Cold boot drops from `1848.1 ms` to `1226.6 ms` (**1.51x** vs. Stock and Tuned at `1853.9 ms`). Phase 2 logical streaming reaches `1907.4 MiB/s` (`2082.8 MiB/s` DS Batch, **2.62x** vs. Tuned's `727.9 MiB/s`).

---

## 2. Test Environment, Configuration & Datasets

| Item | Configuration / Value |
| :--- | :--- |
| **Execution & Build** | `exported_release`, `dsgd_64.dll` (`template_release`, `is_dev_build=false`, commit `d36b56a`, addon `1.2`, DS runtime `1.3.0`, `api_line=highlevel`), Godot 4.7, 1080p exclusive fullscreen |
| **Extension Settings** | `staging_buffer_size_mb=64`, `queue_capacity=1024`, `texture_cache_max_entries=2048` |
| **CPU** | 12th Gen Intel Core i3-12100F (8 logical cores) |
| **GPU** | NVIDIA GeForce GTX 1050 Ti (4004 MiB dedicated VRAM, 16258 MiB shared, `UMA=false`, `d3d12`, GPU GDeflate `tier=2`, optimized compute queue) |
| **Storage (`res://`)** | `C:\` NVMe SSD, NTFS, Windows BypassIO `Enabled`, `directstorage_supported=true` |
| **Methodology** | 5 iterations per mode (median reported, min-max range shown); OS file cache purged between cold runs via `FILE_FLAG_NO_BUFFERING` (`--per-set-cleanup` on `arena_v3`/`arena_v4`/`dogwalk`, `--keep-artifacts` on `bistro_v2`) |
| **Host Contention Caveat** | Windows Defender (`MsMpEng`) active among top processes (~546-636 MiB RAM; pre-run idle CPU 4.4%-5.2%, GPU 0.0%); host uptime `23h 05m`-`25h 30m` (`>= 12h` warning); pre-run GPU pstate `P8` (`arena_v4`), `P5` (`arena_v3`), `P0` (`dogwalk`, `bistro_v2`) |
| **Self-Verification** | **2706 / 2706** assertions passed on all four presets (zero unexpected CPU fallbacks, zero draw-time PSO compilations, material texture-type validation) |

> [!NOTE]
> **Reporting metadata note on `bistro_v2`:** The raw `bistro_v2` report header prints `api_line=legacy` due to a known metadata overwrite bug (fixed later in the harness) triggered when `--keep-artifacts` runs Scenario C last without `--api-line`. All `scenario_a` and `scenario_b` rows in `benchmark_results.json` and all `140/140` `highlevel_path_used` assertions confirm `bistro_v2` ran `api_line=highlevel` cleanly.

### Datasets (All Four Presets)

- **`arena_v3`** (synthetic, texture-I/O dominated): Procedural TPS-style arena using 4 PBR shader permutations plus `Decal`/`SpotLight3D` `ImageTexture` compat assets. `main` has 330 textures (`1337.7 MiB` uncompressed S3TC -> `758.6 MiB` GDeflate, 682 checked material slots); `zone_b` has 93 textures (`280.3 MiB` raw -> `158.9 MiB` GDeflate). Light scene graph (`Ph 3 Bind` ~91-117 ms), isolating texture streaming throughput.
- **`arena_v4`** (synthetic, Bistro-density kitbash): Procedural kitbash arena built from 14 seeded archetype recipes (\~279 distinct `.res` `ArrayMesh`es across \~1,100-1,300 `MeshInstance3D` nodes per zone, unwrapped for `LightmapGI`). `main` uses 330 textures (`1337.7 MiB` -> `758.6 MiB` GDeflate, 2870 checked material slots); `zone_b` is larger at 147 textures (`391.0 MiB` -> `222.0 MiB` GDeflate). Tests DirectStorage with heavier geometry and node binding than `arena_v3`.
- **`bistro_v2`** (real-world FBX geometry): Amazon Lumberyard Bistro (`main` = `BistroExterior`, `zone_b` = `BistroInterior_Wine`). `main` has 274 textures (`917.4 MiB` -> `500.9 MiB` GDeflate, 3284 checked material slots); `zone_b` has 137 textures (`485.3 MiB` -> `242.1 MiB` GDeflate). Heavy real-world geometry and material graph (`Ph 3 Bind` ~710-896 ms), showing behavior when non-texture scene loading (`.res` meshes and node construction) dominates total boot time.
- **`dogwalk`** (real-world Blender Studio glTF game scene): Extracted from `SE-world.gltf` with custom paper/wind shaders (`main` = creek, pond, bridges, fence, hub; `zone_b` = clearing). `main` has 100 textures (`441.8 MiB` -> `231.4 MiB` GDeflate, 51189 checked material slots); `zone_b` has 60 textures (`263.8 MiB` -> `112.8 MiB` GDeflate, 67386 checked material slots). Very heavy geometry/material bind (`Ph 3 Bind` \~773-809 ms) and GPU-render-bound on GTX 1050 Ti (\~`31.2 FPS` baseline in Scenario B).

> [!TIP]
> **Synthetic Zstd note (`arena_v3` / `arena_v4`):** Both synthetic arena presets contain cross-tile redundancy that favors CPU Zstd decompression ratios and throughput relative to real-world photography/PBR textures (`bistro_v2` and `dogwalk`).

### Reading the Tables & Terminology

- **Load Phases (`Ph 1`-`Ph 4`)**:
  - `Ph 1 Disc = 0.0 ms` on `highlevel` DirectStorage modes does **not** mean discovery is skipped. The `highlevel` API folds dependency discovery into `Ph 2 Stream` (`request_load_traced()`).
  - `Vanilla Tuned` times discovery separately in `Ph 1 Disc` before streaming.
  - `Vanilla Stock` (`load_threaded_request`) parses the `.tscn` inside `Ph 2 Stream` (leaving `Ph 1` and `Ph 3` near `0.0 ms`).
  - Always use **`Total (ms)`** (time to first frame) as the primary cross-mode comparison metric.
- **Modes & Baselines**: `Vanilla Stock` (`Mode 1`) uses standard `ResourceLoader.load_threaded_request()` on the `.tscn` with Godot's weak `ResourceCache`. `Vanilla Tuned` (`Mode 2`) is a best-effort GDScript baseline using 16-thread `load_threaded_request()` texture prewarming plus a strong reference cache. `DS CPU Fallback` (`Mode 3`) uses `SoftwareFallback`; `DS RAM/UMA` (`Mode 4`) uses DirectStorage to stage into system RAM (`ImageTexture`); `DS GPU` (`Mode 5`) streams directly into `Texture2DRD` VRAM.
- **Tracks (`T1` / `T2`)**: `T1` (Track 1) uses uncompressed S3TC payloads (`0%` compression, equal disk size) to isolate I/O and transport; `T2` (Track 2) compresses `.dspkg` payloads with GDeflate or Zstd.
- **Throughput**: `Ph 2 Logical (MiB/s)` = uncompressed S3TC payload divided by `Ph 2 Stream` wall time (which on `highlevel` includes folded discovery). `DS Batch (MiB/s)` = native DirectStorage queue/decompression throughput reported by `DSProfiler` (`-` for Vanilla modes).
- **Scenario B (`settled` vs. Mount Window)**:
  - **`B1 Stream`**: Frames while `zone_b` assets/scene are loaded or prewarmed in the background.
  - **`B2 Inst`**: Frames covering `zone_b` scene mounting (`instantiate` + `add_child`) plus one `process_frame` and `frame_post_draw`. On `arena_v3`, `arena_v4`, and `bistro_v2`, `B2 Inst` has only `2-22` frames (order statistics, not a percentile distribution).
  - **`Mount (ms) [frame_idx]`**: Worst frame across the entire mount window (including background streaming ticks and mount/PSO load) with its 0-based frame index, reported separately from steady-state gameplay tails.
  - **`settled` frames**: `60` frames per iteration (`300` pooled over 5) recorded after `mount_end_idx` plus 1 discarded guard frame. `1% Low FPS` and `Worst ms` are the **median of per-iteration settled values** with `[min-max]` spread; `1% Low (p99, pooled)` is the pooled single-frame order statistic.
  - **`Slices (W/M/H)`**: `DSRuntime` adaptive pacing frames classified as **W**arm / **M**ild / **H**eavy.
  - **`Dropped`**: Frames exceeding the 60 Hz budget (`16.6 ms` uncapped in B1, `18.3 ms` paced in B2) during the settled window.
  - **Comparison note vs. earlier 1.1 reports**: Earlier reports pooled the entire mount window into Scenario B headline FPS/worst-frame columns. In these 1.2 reports, Scenario B isolates `Mount (ms)` from steady-state `settled` gameplay frames, so `1% Low FPS` and `Worst ms` are not directly apples-to-apples with pre-settled runs.
- **Other Shorthand**: `compat` = `ImageTexture` compatibility assets required by `Decal`/`SpotLight3D`; `RID Drain` = waiting for `RenderingDevice` to free evicted GPU texture RIDs; `api_line=highlevel` = benchmark harness API path.

---

## 3. Cold Boot & Size vs. Speed Comparison (Flow 1: OS Cache Purged)

Track 1 uses uncompressed S3TC payloads (`0%` compression, equal disk size) to isolate pure I/O and transport differences. Track 2 compresses `.dspkg` payloads with GDeflate or Zstd. In all tables, the Vanilla `.ctex` baseline stores uncompressed S3TC blocks on disk; stock Godot Lossless WebP/PNG `.ctex` is a separate baseline not included in these datasets.

### `arena_v3` Cold Boot (5-Iteration Median)

| Pipeline | Disk (MiB) | Size vs. Vanilla | Ph 1 Disc (ms) | Ph 2 Stream (ms) | Ph 3 Bind (ms) | Ph 4 Inst+PSO (ms) | Total (ms) | Ph 2 Logical (MiB/s) | DS Batch (MiB/s) | vs. Vanilla Stock |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| T1 Vanilla Stock (`load_threaded_request`, `.ctex`) | 1337.7 | 1.00x | 0.0 | 2433.1 | 0.0 | 128.1 | 2561.2 (2495.4-2628.0) | 549.8 | - | 1.00x |
| T1 Vanilla Tuned (16-Thread + Cache, `.ctex`) | 1337.7 | 1.00x | 36.3 | 1796.3 | 79.5 | 119.5 | 2031.5 (2023.6-2065.4) | 744.7 | - | 1.26x |
| T1 DS CPU Fallback (`SoftwareFallback`, Raw) | 1339.0 | 1.00x | 0.0 | 1231.8 | 108.4 | 115.6 | 1455.8 (1412.6-1466.4) | 1086.0 | 1185.5 | 1.76x |
| T1 DS RAM/UMA (D3D12 Queue -> CPU, Raw) | 1339.0 | 1.00x | 0.0 | 1239.1 | 91.4 | 120.5 | 1451.0 (1443.2-1550.0) | 1079.5 | 1185.8 | 1.77x |
| T1 DS GPU Raw (DirectStorage DMA, Raw) | 1339.0 | 1.00x | 0.0 | 1151.5 | 96.2 | 114.9 | 1362.5 (1338.2-1374.3) | 1161.7 | 1162.0 | 1.88x |
| T2 DS CPU Fallback (`SoftwareFallback`, GDeflate) | 758.6 | 1.76x smaller | 0.0 | 1377.6 | 117.1 | 119.7 | 1614.3 (1587.3-1699.6) | 971.0 | 1063.1 | 1.59x |
| T2 DS CPU Fallback (`SoftwareFallback`, Zstd) | 758.6 | 1.76x smaller | 0.0 | 734.1 | 116.2 | 122.7 | 973.0 (955.6-981.5) | 1822.3 | 3107.5 | 2.63x |
| T2 DS RAM/UMA (D3D12 Queue + CPU GDeflate) | 758.6 | 1.76x smaller | 0.0 | 1543.1 | 108.2 | 123.7 | 1775.0 (1753.4-1799.5) | 866.9 | 1301.6 | 1.44x |
| **T2 DS GPU GDeflate (DirectStorage DMA + Compute)** | **758.6** | **1.76x smaller** | **0.0** | **678.7** | **107.5** | **111.1** | **897.3 (892.1-912.8)** | **1970.8** | **1989.6** | **2.85x** |

### `arena_v4` Cold Boot (5-Iteration Median)

| Pipeline | Disk (MiB) | Size vs. Vanilla | Ph 1 Disc (ms) | Ph 2 Stream (ms) | Ph 3 Bind (ms) | Ph 4 Inst+PSO (ms) | Total (ms) | Ph 2 Logical (MiB/s) | DS Batch (MiB/s) | vs. Vanilla Stock |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| T1 Vanilla Stock (`load_threaded_request`, `.ctex`) | 1337.7 | 1.00x | 0.0 | 2525.6 | 0.0 | 140.8 | 2666.4 (2629.2-2712.1) | 529.6 | - | 1.00x |
| T1 Vanilla Tuned (16-Thread + Cache, `.ctex`) | 1337.7 | 1.00x | 215.5 | 1796.1 | 108.1 | 138.1 | 2257.8 (2246.8-2306.4) | 744.8 | - | 1.18x |
| T1 DS CPU Fallback (`SoftwareFallback`, Raw) | 1339.0 | 1.00x | 0.0 | 1213.8 | 162.0 | 132.6 | 1508.4 (1499.9-1582.3) | 1102.1 | 1213.8 | 1.77x |
| T1 DS RAM/UMA (D3D12 Queue -> CPU, Raw) | 1339.0 | 1.00x | 0.0 | 1240.3 | 155.1 | 134.1 | 1529.5 (1500.0-1862.1) | 1078.5 | 1185.6 | 1.74x |
| T1 DS GPU Raw (DirectStorage DMA, Raw) | 1339.0 | 1.00x | 0.0 | 1144.3 | 146.8 | 135.3 | 1426.4 (1419.4-1440.4) | 1168.9 | 1183.5 | 1.87x |
| T2 DS CPU Fallback (`SoftwareFallback`, GDeflate) | 758.6 | 1.76x smaller | 0.0 | 1357.2 | 176.3 | 137.7 | 1671.2 (1630.1-1695.9) | 985.6 | 1073.3 | 1.60x |
| T2 DS CPU Fallback (`SoftwareFallback`, Zstd) | 758.6 | 1.76x smaller | 0.0 | 734.4 | 167.8 | 133.9 | 1036.1 (1025.8-1086.7) | 1821.4 | 3236.0 | 2.57x |
| T2 DS RAM/UMA (D3D12 Queue + CPU GDeflate) | 758.6 | 1.76x smaller | 0.0 | 1610.2 | 157.2 | 125.7 | 1893.1 (1766.8-1927.4) | 830.7 | 1105.5 | 1.41x |
| **T2 DS GPU GDeflate (DirectStorage DMA + Compute)** | **758.6** | **1.76x smaller** | **0.0** | **684.0** | **153.4** | **135.6** | **973.1 (958.0-1009.0)** | **1955.6** | **1982.4** | **2.74x** |

### `bistro_v2` Cold Boot (5-Iteration Median)

| Pipeline | Disk (MiB) | Size vs. Vanilla | Ph 1 Disc (ms) | Ph 2 Stream (ms) | Ph 3 Bind (ms) | Ph 4 Inst+PSO (ms) | Total (ms) | Ph 2 Logical (MiB/s) | DS Batch (MiB/s) | vs. Vanilla Stock |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| T1 Vanilla Stock (`load_threaded_request`, `.ctex`) | 917.4 | 1.00x | 0.0 | 2637.5 | 0.0 | 75.6 | 2713.1 (2541.0-2750.7) | 347.8 | - | 1.00x |
| T1 Vanilla Tuned (16-Thread + Cache, `.ctex`) | 917.4 | 1.00x | 955.8 | 1174.4 | 779.4 | 86.4 | 2996.1 (2963.6-3048.8) | 781.1 | - | 0.91x |
| T1 DS CPU Fallback (`SoftwareFallback`, Raw) | 918.3 | 1.00x | 0.0 | 776.8 | 710.3 | 75.9 | 1562.9 (1524.5-1621.1) | 1181.0 | 1296.1 | 1.74x |
| T1 DS RAM/UMA (D3D12 Queue -> CPU, Raw) | 918.3 | 1.00x | 0.0 | 781.2 | 833.3 | 74.5 | 1688.9 (1542.5-1849.7) | 1174.4 | 1281.9 | 1.61x |
| T1 DS GPU Raw (DirectStorage DMA, Raw) | 918.3 | 1.00x | 0.0 | 740.4 | 806.4 | 73.8 | 1620.5 (1487.4-1792.5) | 1239.1 | 1019.3 | 1.67x |
| T2 DS CPU Fallback (`SoftwareFallback`, GDeflate) | 500.9 | 1.83x smaller | 0.0 | 1150.2 | 780.3 | 74.6 | 2005.2 (1928.6-2015.2) | 797.5 | 854.1 | 1.35x |
| T2 DS CPU Fallback (`SoftwareFallback`, Zstd) | 500.9 | 1.83x smaller | 0.0 | 615.5 | 809.8 | 72.1 | 1497.4 (1391.8-1802.7) | 1490.5 | 1654.3 | 1.81x |
| T2 DS RAM/UMA (D3D12 Queue + CPU GDeflate) | 500.9 | 1.83x smaller | 0.0 | 1140.9 | 895.7 | 71.7 | 2108.2 (1953.5-2213.4) | 804.1 | 775.6 | 1.29x |
| **T2 DS GPU GDeflate (DirectStorage DMA + Compute)** | **500.9** | **1.83x smaller** | **0.0** | **451.9** | **780.6** | **70.7** | **1303.2 (1202.8-1496.4)** | **2029.8** | **2137.2** | **2.08x** |

### `dogwalk` Cold Boot (5-Iteration Median)

| Pipeline | Disk (MiB) | Size vs. Vanilla | Ph 1 Disc (ms) | Ph 2 Stream (ms) | Ph 3 Bind (ms) | Ph 4 Inst+PSO (ms) | Total (ms) | Ph 2 Logical (MiB/s) | DS Batch (MiB/s) | vs. Vanilla Stock |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| T1 Vanilla Stock (`load_threaded_request`, `.ctex`) | 441.8 | 1.00x | 0.0 | 1635.4 | 0.1 | 212.6 | 1848.1 (1808.2-1914.9) | 270.1 | - | 1.00x |
| T1 Vanilla Tuned (16-Thread + Cache, `.ctex`) | 441.8 | 1.00x | 457.4 | 606.9 | 513.2 | 276.4 | 1853.9 (1492.9-1886.0) | 727.9 | - | 1.00x |
| T1 DS CPU Fallback (`SoftwareFallback`, Raw) | 443.3 | 1.00x | 0.0 | 388.3 | 793.5 | 202.6 | 1384.4 (1323.6-1416.2) | 1137.8 | 1255.4 | 1.33x |
| T1 DS RAM/UMA (D3D12 Queue -> CPU, Raw) | 443.3 | 1.00x | 0.0 | 394.6 | 773.4 | 212.1 | 1380.2 (1344.0-1387.9) | 1119.7 | 1581.9 | 1.34x |
| T1 DS GPU Raw (DirectStorage DMA, Raw) | 443.3 | 1.00x | 0.0 | 255.8 | 786.7 | 207.7 | 1250.3 (1209.9-1264.5) | 1726.9 | 1845.2 | 1.48x |
| T2 DS CPU Fallback (`SoftwareFallback`, GDeflate) | 231.4 | 1.91x smaller | 0.0 | 543.5 | 797.3 | 202.9 | 1543.6 (1523.2-1592.2) | 812.9 | 879.5 | 1.20x |
| T2 DS CPU Fallback (`SoftwareFallback`, Zstd) | 231.4 | 1.91x smaller | 0.0 | 318.9 | 780.7 | 207.6 | 1307.2 (1250.0-1374.6) | 1385.4 | 1582.3 | 1.41x |
| T2 DS RAM/UMA (D3D12 Queue + CPU GDeflate) | 231.4 | 1.91x smaller | 0.0 | 612.4 | 809.3 | 207.0 | 1628.6 (1614.4-1634.4) | 721.4 | 978.3 | 1.13x |
| **T2 DS GPU GDeflate (DirectStorage DMA + Compute)** | **231.4** | **1.91x smaller** | **0.0** | **231.6** | **789.6** | **205.3** | **1226.6 (1199.1-1262.1)** | **1907.4** | **2082.8** | **1.51x** |

### Key Takeaways

- **Pure transport win (Track 1)**: Even at equal disk size, `DS GPU Raw` cuts cold boot by **1.88x** on `arena_v3`, **1.87x** on `arena_v4`, **1.67x** on `bistro_v2`, and **1.48x** on `dogwalk`.
- **GPU vs. CPU decompression tradeoff**: On GPU, reading ~43-48% fewer bytes from NVMe plus compute decompression beats uncompressed reads on every preset (`1362.5 -> 897.3 ms` on `arena_v3`; `1426.4 -> 973.1 ms` on `arena_v4`; `1620.5 -> 1303.2 ms` on `bistro_v2`; `1250.3 -> 1226.6 ms` on `dogwalk`). On CPU-only paths (`DS CPU Fallback`), Zstd is much faster than CPU GDeflate across all four presets, which is why Linux/macOS exports default to Zstd recompression.
- **Scene-bind ceiling on real-world scenes**: On `bistro_v2` and `dogwalk`, `Ph 2 Stream` shrinks to `451.9 ms` and `231.6 ms` respectively (`2029.8` and `1907.4 MiB/s`), while `Ph 3 Bind` stays ~`710-896 ms` across prewarmed modes. DirectStorage accelerates texture streaming, not non-texture scene loading (external `.res` mesh I/O/upload and material/node construction).

---

## 4. Player Lifecycle Flows (Cold Boot, Warm OS Cache, Level Swap, Respawn)

| Player Flow | Preset | Vanilla Stock | Vanilla Tuned | DS GPU Raw | DS CPU GDeflate | DS CPU Zstd | DS GPU GDeflate |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Flow 1: True Cold Boot** (Cold OS Cache) | `arena_v3` | 2561.2 ms (1337.7 MiB) | 2031.5 ms (1337.7 MiB) | 1362.5 ms (1339.0 MiB) | 1614.3 ms (758.6 MiB) | 973.0 ms (758.6 MiB) | **897.3 ms** (758.6 MiB) |
| **Flow 1: True Cold Boot** (Cold OS Cache) | `arena_v4` | 2666.4 ms (1337.7 MiB) | 2257.8 ms (1337.7 MiB) | 1426.4 ms (1339.0 MiB) | 1671.2 ms (758.6 MiB) | 1036.1 ms (758.6 MiB) | **973.1 ms** (758.6 MiB) |
| **Flow 1: True Cold Boot** (Cold OS Cache) | `bistro_v2` | 2713.1 ms (917.4 MiB) | 2996.1 ms (917.4 MiB) | 1620.5 ms (918.3 MiB) | 2005.2 ms (500.9 MiB) | 1497.4 ms (500.9 MiB) | **1303.2 ms** (500.9 MiB) |
| **Flow 1: True Cold Boot** (Cold OS Cache) | `dogwalk` | 1848.1 ms (441.8 MiB) | 1853.9 ms (441.8 MiB) | 1250.3 ms (443.3 MiB) | 1543.6 ms (231.4 MiB) | 1307.2 ms (231.4 MiB) | **1226.6 ms** (231.4 MiB) |
| **Flow 2: Quit & Relaunch** (Warm OS Cache) | `arena_v3` | 1120.5 ms (1337.7 MiB) | **822.2 ms** (1337.7 MiB) | 1338.9 ms (1339.0 MiB) | 1605.2 ms (758.6 MiB) | 906.6 ms (758.6 MiB) | 906.1 ms (758.6 MiB) |
| **Flow 2: Quit & Relaunch** (Warm OS Cache) | `arena_v4` | 1160.0 ms (1337.7 MiB) | **864.2 ms** (1337.7 MiB) | 1385.3 ms (1339.0 MiB) | 1606.4 ms (758.6 MiB) | 953.4 ms (758.6 MiB) | 946.5 ms (758.6 MiB) |
| **Flow 2: Quit & Relaunch** (Warm OS Cache) | `bistro_v2` | 1253.2 ms (917.4 MiB) | 1034.3 ms (917.4 MiB) | 1277.0 ms (918.3 MiB) | 1632.2 ms (500.9 MiB) | 1093.7 ms (500.9 MiB) | **976.3 ms** (500.9 MiB) |
| **Flow 2: Quit & Relaunch** (Warm OS Cache) | `dogwalk` | 1208.8 ms (441.8 MiB) | **1075.0 ms** (441.8 MiB) | 1259.4 ms (443.3 MiB) | 1434.5 ms (231.4 MiB) | 1242.1 ms (231.4 MiB) | 1167.5 ms (231.4 MiB) |
| **Flow 3: Level Swap** (Cold `zone_b`, cleared cache) | `arena_v3` | 567.2 ms (280.3 MiB) | 461.0 ms (280.3 MiB) | 347.7 ms (280.7 MiB) | 382.5 ms (158.9 MiB) | **256.0 ms** (158.9 MiB) | 269.7 ms (158.9 MiB) |
| **Flow 3: Level Swap** (Cold `zone_b`, cleared cache) | `arena_v4` | 860.4 ms (391.0 MiB) | 717.0 ms (391.0 MiB) | 482.7 ms (391.6 MiB) | 574.3 ms (222.0 MiB) | 373.3 ms (222.0 MiB) | **370.8 ms** (222.0 MiB) |
| **Flow 3: Level Swap** (Cold `zone_b`, cleared cache) | `bistro_v2` | 2055.8 ms (485.3 MiB) | 2744.2 ms (485.3 MiB) | 1408.1 ms (485.8 MiB) | 1412.0 ms (242.1 MiB) | 1431.9 ms (242.1 MiB) | **1323.9 ms** (242.1 MiB) |
| **Flow 3: Level Swap** (Cold `zone_b`, cleared cache) | `dogwalk` | 1528.0 ms (263.8 MiB) | 1476.7 ms (263.8 MiB) | 1228.5 ms (264.6 MiB) | 1341.6 ms (112.8 MiB) | 1223.3 ms (112.8 MiB) | **1174.9 ms** (112.8 MiB) |
| **Flow 4: Same-Level Respawn** (`zone_b` -> `zone_b`) | `arena_v3` | 279.6 ms (280.3 MiB) | 91.7 ms (0.0 MiB) | 79.6 ms (0.0 MiB) | 82.5 ms (0.0 MiB) | 80.6 ms (0.0 MiB) | **78.9 ms** (0.0 MiB) |
| **Flow 4: Same-Level Respawn** (`zone_b` -> `zone_b`) | `arena_v4` | 407.5 ms (391.0 MiB) | 156.3 ms (0.0 MiB) | **136.8 ms** (0.0 MiB) | 141.0 ms (0.0 MiB) | 138.8 ms (0.0 MiB) | 139.4 ms (0.0 MiB) |
| **Flow 4: Same-Level Respawn** (`zone_b` -> `zone_b`) | `bistro_v2` | 1007.8 ms (485.3 MiB) | 646.0 ms (0.0 MiB) | 590.5 ms (0.0 MiB) | 568.4 ms (0.0 MiB) | **566.2 ms** (0.0 MiB) | 633.0 ms (0.0 MiB) |
| **Flow 4: Same-Level Respawn** (`zone_b` -> `zone_b`) | `dogwalk` | 1148.6 ms (263.8 MiB) | **860.4 ms** (0.0 MiB) | 966.6 ms (0.0 MiB) | 927.3 ms (0.0 MiB) | 950.6 ms (0.0 MiB) | 956.0 ms (0.0 MiB) |

- **Flow 2 (Warm OS Cache)**: Vanilla `.ctex` stores uncompressed S3TC on disk, so when the dataset fits in Windows Standby RAM, Vanilla copies uncompressed blocks straight from memory with zero decompression. DirectStorage Mode 5 executes unbuffered NVMe DMA (`BypassIO`) + GPU GDeflate compute decompression on every launch, yet still beats Tuned Vanilla on `bistro_v2` (`976.3 ms` vs. `1034.3 ms`) thanks to fast `DSPkg` discovery and `451.9 ms` streaming.
- **Flow 4 (Same-Level Respawn)**: Stock Vanilla relies on Godot's weak `ResourceCache`, so freeing `zone_b` drops its textures (`263.8-485.3 MiB` re-read on respawn). `DSTextureCache` keeps strong references (`0.0 MiB` disk read), cutting `arena_v3` respawn from `279.6 ms` to `78.9 ms` (**3.54x**) and `arena_v4` from `407.5 ms` to `139.4 ms` (**2.92x**).

---

## 5. Open-World Background Zone Streaming Under Active 3D Gameplay (Scenario B)

Streams `zone_b` into a live orbiting 3D scene (`arena_v3` and `arena_v4` also run a deterministic CPU gameplay simulation).

- **B1 (Uncapped `Engine.max_fps = 0`)**: Both Vanilla Tuned (`concurrency=16`) and DS Mode 5 (`background_pacing=false`, `chunk_size=16`) run unthrottled for maximum background throughput.
- **B2 (60 FPS Paced `Engine.max_fps = 60`)**: Both Vanilla Tuned (`concurrency=4`, `2 ms` harvest budget) and DS Mode 5 (`DSRuntime.set_background_pacing(true)`, `chunk_size=1`, `2 MiB` cap) pace work to protect 60 FPS.

All `1% Low FPS`, `Worst ms`, and `Dropped` columns below use the post-mount **`settled` window** (`60` frames per iteration, `300` pooled over 5), separate from **`Mount (ms) [frame_idx]`** (the worst frame across the mount window).

### `arena_v3` Background Streaming

| Scenario & Mode | Base FPS | Stream FPS | 1% Low FPS (median [min-max]) | Worst ms (median) | Mount (ms) [idx] | B1 Stream / B2 Inst (ms) | Dropped | Stream Wall (ms) | Proc CPU (ms) | Slices (W/M/H) |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | :---: |
| **B1** Vanilla Stock | 83.4 | 88.1 | 85.4 [84.6-86.6] | 11.7 | 20.0 [158] | 12.1 / 19.9 | 0 (>16.6ms) | 502.7 | 1468.8 | - |
| **B1** Vanilla Tuned | 82.2 | 87.5 | 84.0 [80.1-84.8] | 11.9 | 180.5 [33] | 161.9 / 19.6 | 0 (>16.6ms) | 465.8 | 2015.6 | - |
| **B1** DS GPU Raw | 82.5 | 86.8 | 82.9 [53.5-83.3] | 12.1 | 23.2 [22] | 15.5 / 20.3 | 1 (>16.6ms) | 358.7 | 1875.0 | 20 / 0 / 0 |
| **B1** DS CPU GDeflate | 82.4 | 86.8 | 79.8 [63.7-83.9] | 12.5 | 37.7 [62] | 37.7 / 11.4 | 0 (>16.6ms) | 376.1 | 10578.1 | 14 / 3 / 0 |
| **B1** DS CPU Zstd | 82.6 | 86.6 | 82.2 [81.0-83.5] | 12.2 | 51.0 [64] | 47.0 / 10.5 | 0 (>16.6ms) | 273.5 | 2437.5 | 4 / 5 / 0 |
| **B1** DS GPU GDeflate | 82.9 | 86.7 | 82.5 [72.0-83.2] | 12.1 | 43.0 [54] | 34.9 / 23.0 | 0 (>16.6ms) | 315.8 | 1328.1 | 3 / 4 / 2 |
| **B2 (60 FPS)** Vanilla Stock | 60.7 | 61.0 | 59.6 [59.1-59.7] | 16.8 | 26.2 [82] | 16.7 / 26.2 | 0 (>18.3ms) | 500.1 | 1562.5 | - |
| **B2 (60 FPS)** Vanilla Tuned | 60.7 | 61.0 | 59.5 [58.4-59.7] | 16.8 | 47.3 [50] | 47.3 / 24.6 | 0 (>18.3ms) | 531.1 | 1578.1 | - |
| **B2 (60 FPS)** DS GPU Raw | 60.7 | 61.0 | 58.8 [52.0-59.7] | 17.0 | 27.9 [193] | 19.8 / 25.8 | 1 (>18.3ms) | 689.9 | 1468.8 | 32 / 0 / 0 |
| **B2 (60 FPS)** DS CPU GDeflate | 60.9 | 61.0 | 59.4 [59.2-59.6] | 16.8 | 25.2 [225] | 25.2 / 15.2 | 0 (>18.3ms) | 1292.0 | 8281.3 | 35 / 0 / 0 |
| **B2 (60 FPS)** DS CPU Zstd | 60.7 | 61.0 | 59.2 [49.2-59.6] | 16.9 | 25.1 [57] | 24.5 / 15.7 | 1 (>18.3ms) | 1062.4 | 2109.4 | 28 / 0 / 0 |
| **B2 (60 FPS)** DS GPU GDeflate | 60.7 | 61.0 | 59.4 [58.9-59.7] | 16.8 | 27.2 [34] | 19.8 / 26.6 | 0 (>18.3ms) | 705.5 | 1671.9 | 32 / 0 / 0 |

### `arena_v4` Background Streaming

| Scenario & Mode | Base FPS | Stream FPS | 1% Low FPS (median [min-max]) | Worst ms (median) | Mount (ms) [idx] | B1 Stream / B2 Inst (ms) | Dropped | Stream Wall (ms) | Proc CPU (ms) | Slices (W/M/H) |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | :---: |
| **B1** Vanilla Stock | 91.2 | 87.2 | 73.6 [56.6-75.0] | 13.6 | 27.1 [341] | 14.2 / 26.6 | 1 (>16.6ms) | 786.0 | 1890.6 | - |
| **B1** Vanilla Tuned | 96.6 | 87.1 | 65.4 [62.0-75.8] | 15.3 | 179.8 [22] | 176.1 / 23.3 | 0 (>16.6ms) | 741.4 | 2265.6 | - |
| **B1** DS GPU Raw | 96.8 | 88.1 | 68.6 [61.6-78.8] | 14.6 | 45.4 [36] | 18.1 / 18.1 | 0 (>16.6ms) | 488.6 | 2109.4 | 27 / 0 / 0 |
| **B1** DS CPU GDeflate | 96.6 | 87.4 | 69.2 [62.1-76.4] | 14.5 | 42.6 [42] | 35.8 / 23.0 | 0 (>16.6ms) | 555.4 | 10921.9 | 11 / 11 / 0 |
| **B1** DS CPU Zstd | 95.7 | 87.6 | 69.0 [58.3-74.2] | 14.5 | 49.2 [5] | 43.2 / 21.5 | 1 (>16.6ms) | 421.3 | 2984.4 | 10 / 5 / 0 |
| **B1** DS GPU GDeflate | 96.2 | 87.2 | 67.4 [57.2-70.8] | 14.8 | 44.3 [59] | 44.3 / 19.4 | 1 (>16.6ms) | 472.0 | 1625.0 | 2 / 8 / 3 |
| **B2 (60 FPS)** Vanilla Stock | 60.7 | 61.0 | 59.0 [55.8-59.7] | 17.0 | 23.7 [175] | 16.7 / 22.7 | 0 (>18.3ms) | 773.8 | 1921.9 | - |
| **B2 (60 FPS)** Vanilla Tuned | 60.7 | 61.0 | 59.4 [54.8-59.8] | 16.8 | 79.1 [84] | 79.1 / 25.6 | 0 (>18.3ms) | 904.5 | 1781.3 | - |
| **B2 (60 FPS)** DS GPU Raw | 60.7 | 61.0 | 53.1 [44.0-59.4] | 18.8 | 38.3 [210] | 20.0 / 38.3 | 5 (>18.3ms) | 1208.8 | 1750.0 | 55 / 0 / 0 |
| **B2 (60 FPS)** DS CPU GDeflate | 60.7 | 61.0 | 59.0 [58.4-59.3] | 17.0 | 25.6 [459] | 18.5 / 23.6 | 0 (>18.3ms) | 1970.3 | 8703.1 | 54 / 0 / 0 |
| **B2 (60 FPS)** DS CPU Zstd | 60.7 | 61.0 | 58.3 [57.3-59.6] | 17.1 | 24.0 [414] | 17.9 / 23.7 | 0 (>18.3ms) | 1779.7 | 2593.8 | 48 / 0 / 0 |
| **B2 (60 FPS)** DS GPU GDeflate | 60.7 | 60.9 | 58.7 [54.0-59.7] | 17.0 | 65.0 [334] | 19.7 / 45.5 | 1 (>18.3ms) | 1208.7 | 1781.3 | 55 / 0 / 0 |

### `bistro_v2` Background Streaming

| Scenario & Mode | Base FPS | Stream FPS | 1% Low FPS (median [min-max]) | Worst ms (median) | Mount (ms) [idx] | B1 Stream / B2 Inst (ms) | Dropped | Stream Wall (ms) | Proc CPU (ms) | Slices (W/M/H) |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | :---: |
| **B1** Vanilla Stock | 126.8 | 76.9 | 69.2 [63.0-71.7] | 14.4 | 80.0 [1081] | 9.5 / 71.1 | 0 (>16.6ms) | 1920.1 | 1968.8 | - |
| **B1** Vanilla Tuned | 126.5 | 69.2 | 57.8 [56.4-62.8] | 17.3 | 77.7 [1575] | 10.2 / 76.7 | 5 (>16.6ms) | 2851.7 | 2640.6 | - |
| **B1** DS GPU Raw | 126.3 | 86.7 | 75.6 [72.5-82.1] | 13.2 | 70.4 [529] | 14.9 / 60.5 | 0 (>16.6ms) | 1178.8 | 1843.8 | 56 / 0 / 0 |
| **B1** DS CPU GDeflate | 126.0 | 84.6 | 76.5 [71.0-78.7] | 13.1 | 81.6 [404] | 41.5 / 81.6 | 0 (>16.6ms) | 1240.9 | 12171.9 | 67 / 0 / 0 |
| **B1** DS CPU Zstd | 126.2 | 83.6 | 76.4 [73.9-77.1] | 13.1 | 75.1 [284] | 44.3 / 73.3 | 0 (>16.6ms) | 1357.0 | 3953.1 | 22 / 0 / 0 |
| **B1** DS GPU GDeflate | 126.1 | 83.0 | 72.6 [59.8-76.9] | 13.8 | 73.2 [684] | 34.0 / 72.5 | 1 (>16.6ms) | 1370.6 | 1531.3 | 6 / 9 / 1 |
| **B2 (60 FPS)** Vanilla Stock | 60.7 | 61.0 | 58.5 [54.9-59.5] | 17.1 | 83.5 [108] | 16.8 / 78.8 | 0 (>18.3ms) | 1925.7 | 2125.0 | - |
| **B2 (60 FPS)** Vanilla Tuned | 60.7 | 61.0 | 59.7 [54.0-59.9] | 16.8 | 93.5 [337] | 16.9 / 86.3 | 1 (>18.3ms) | 2916.8 | 2046.9 | - |
| **B2 (60 FPS)** DS GPU Raw | 60.7 | 60.9 | 59.5 [53.4-59.9] | 16.8 | 77.2 [370] | 19.8 / 77.2 | 1 (>18.3ms) | 2125.9 | 2000.0 | 71 / 0 / 0 |
| **B2 (60 FPS)** DS CPU GDeflate | 60.7 | 61.0 | 56.8 [53.0-58.7] | 17.6 | 91.4 [740] | 17.8 / 84.5 | 1 (>18.3ms) | 3200.4 | 9500.0 | 63 / 0 / 0 |
| **B2 (60 FPS)** DS CPU Zstd | 60.7 | 60.9 | 56.4 [41.0-59.6] | 17.7 | 91.0 [181] | 17.5 / 86.1 | 3 (>18.3ms) | 3166.4 | 2906.3 | 63 / 0 / 0 |
| **B2 (60 FPS)** DS GPU GDeflate | 60.7 | 60.9 | 59.5 [55.2-59.7] | 16.8 | 82.4 [626] | 24.9 / 72.0 | 0 (>18.3ms) | 2156.9 | 1890.6 | 71 / 0 / 0 |

### `dogwalk` Background Streaming

> [!NOTE]
> `dogwalk` is heavily GPU-render-bound on a GTX 1050 Ti (`~31.2 FPS` baseline, ~`32 ms/frame`), so `Dropped` is `300/300` across **every** mode in both B1 and B2. This reflects baseline render cost, not a streaming regression.

| Scenario & Mode | Base FPS | Stream FPS | 1% Low FPS (median [min-max]) | Worst ms (median) | Mount (ms) [idx] | B1 Stream / B2 Inst (ms) | Dropped | Stream Wall (ms) | Proc CPU (ms) | Slices (W/M/H) |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | :---: |
| **B1** Vanilla Stock | 31.0 | 28.6 | 25.2 [25.0-25.3] | 39.7 | 107.0 [98] | 34.9 / 107.0 | 300 (>16.6ms) | 1265.4 | 3546.9 | - |
| **B1** Vanilla Tuned | 31.2 | 28.4 | 25.1 [25.0-25.1] | 39.9 | 117.2 [36] | 35.6 / 114.4 | 300 (>16.6ms) | 1454.0 | 4062.5 | - |
| **B1** DS GPU Raw | 31.2 | 28.5 | 23.8 [23.5-24.3] | 42.1 | 46.0 [119] | 38.7 / 43.5 | 300 (>16.6ms) | 2257.9 | 3781.3 | 0 / 5 / 4 |
| **B1** DS CPU GDeflate | 31.4 | 28.7 | 25.4 [25.2-25.6] | 39.4 | 112.7 [154] | 42.4 / 108.7 | 300 (>16.6ms) | 1161.9 | 8640.6 | 8 / 0 / 0 |
| **B1** DS CPU Zstd | 31.4 | 28.7 | 25.7 [25.4-25.9] | 39.0 | 113.7 [148] | 34.9 / 104.8 | 300 (>16.6ms) | 1126.7 | 4750.0 | 7 / 0 / 0 |
| **B1** DS GPU GDeflate | 31.2 | 28.6 | 23.7 [23.5-23.8] | 42.1 | 48.5 [147] | 48.5 / 41.8 | 300 (>16.6ms) | 2768.7 | 3718.8 | 0 / 1 / 18 |
| **B2 (60 FPS)** Vanilla Stock | 31.2 | 28.6 | 25.4 [25.0-25.6] | 39.4 | 112.8 [164] | 34.7 / 105.1 | 300 (>18.3ms) | 1237.9 | 3656.3 | - |
| **B2 (60 FPS)** Vanilla Tuned | 31.4 | 28.7 | 25.0 [24.7-25.2] | 39.9 | 116.4 [226] | 36.8 / 106.6 | 300 (>18.3ms) | 1665.9 | 3875.0 | - |
| **B2 (60 FPS)** DS GPU Raw | 31.2 | 28.5 | 23.4 [23.1-23.5] | 42.7 | 45.8 [432] | 36.6 / 44.8 | 300 (>18.3ms) | 3082.5 | 3500.0 | 33 / 0 / 0 |
| **B2 (60 FPS)** DS CPU GDeflate | 31.4 | 28.7 | 23.7 [23.6-24.0] | 42.1 | 127.4 [140] | 37.4 / 114.4 | 300 (>18.3ms) | 2623.5 | 7171.9 | 25 / 0 / 0 |
| **B2 (60 FPS)** DS CPU Zstd | 31.4 | 28.7 | 23.7 [23.3-23.8] | 42.2 | 118.2 [69] | 37.1 / 116.0 | 300 (>18.3ms) | 2611.4 | 4468.8 | 25 / 0 / 0 |
| **B2 (60 FPS)** DS GPU GDeflate | 31.2 | 28.4 | 21.5 [21.2-21.6] | 46.5 | 53.9 [133] | 46.0 / 51.4 | 300 (>18.3ms) | 5961.6 | 3578.1 | 17 / 78 / 1 |

### Key Takeaways

- **Mount-spike reduction with sliced mounting**: On `arena_v3`, `arena_v4`, and `dogwalk`, `DS GPU GDeflate` keeps `Mount (ms)` dramatically lower than `Vanilla Tuned` (`27.2` vs. `47.3 ms` on `arena_v3` B2; `44.3` vs. `179.8 ms` on `arena_v4` B1; `48.5` vs. `117.2 ms` on `dogwalk` B1 and `53.9` vs. `116.4 ms` on `dogwalk` B2).
- **CPU offload during gameplay**: In `B2`, `DS GPU GDeflate` uses **4.95x less** process CPU time than `DS CPU GDeflate` on `arena_v3` (`1671.9` vs. `8281.3 ms`), **4.89x less** on `arena_v4` (`1781.3` vs. `8703.1 ms`), **5.02x less** on `bistro_v2` (`1890.6` vs. `9500.0 ms`), and **2.00x less** on `dogwalk` (`3578.1` vs. `7171.9 ms`).
- **Track 2 summary table vs. Scenario B settled table**: In the raw `dsgd-benchmark` Track 2 summary table, the `B1 Worst Spike` and `B2 60 FPS Worst / Dropped` columns pull from the pooled **mount window** across all 5 iterations (including streaming ticks and the mount/PSO frame), not the post-mount `settled` window reported above.

---

## 6. Cache Residency & Memory Reclamation Verification (Scenario C, Mode 5)

| Metric | `arena_v3` | `arena_v4` | `bistro_v2` | `dogwalk` |
| :--- | ---: | ---: | ---: | ---: |
| Expected / Cached Textures After Prewarm | 330 / 330 | 330 / 330 | 274 / 274 | 100 / 100 |
| Warm Same-Scene Re-Bind Total / Bind (ms) | 177.26 / 66.75 ms | 210.25 / 92.30 ms | 536.74 / 460.60 ms | 917.62 / 721.75 ms |
| Warm Same-Scene Disk Bytes Read | 0 B | 0 B | 0 B | 0 B |
| `DSTextureCache.clear_unused()` Evicted / Duration | 330 / 1604 usec | 330 / 1500 usec | 274 / 1285 usec | 100 / 540 usec |
| Render-Thread RID Drain Duration (10 frames + `frame_post_draw`) | 13.47 ms | 13.76 ms | 11.80 ms | 7.71 ms |
| `DSTextureCache.get_cached_count()` After Eviction | 0 | 0 | 0 | 0 |
| Texture VRAM Baseline / Loaded / Post-Evict (MiB) | 44.7 / 1975.4 / 591.2 MiB | 44.7 / 1976.8 / 591.2 MiB | 44.7 / 1038.5 / 76.8 MiB | 44.7 / 584.1 / 115.6 MiB |
| Texture VRAM Delta / Reclaimed (MiB) | +1930.8 / -1384.3 MiB | +1932.1 / -1385.6 MiB | +993.9 / -961.7 MiB | +539.4 / -468.5 MiB |
| Total Device VRAM Baseline / Loaded / Post-Evict (MiB) | 78.2 / 2058.1 / 663.1 MiB | 78.2 / 2107.8 / 663.1 MiB | 78.2 / 1477.0 / 136.5 MiB | 78.2 / 815.4 / 173.6 MiB |
| Total Device VRAM Delta / Reclaimed (MiB) | +1979.8 / -1395.0 MiB | +2029.6 / -1444.7 MiB | +1398.8 / -1340.6 MiB | +737.2 / -641.8 MiB |

`DSTextureCache.get_cached_count()` returns cleanly to `0` on all four presets; Godot's `RenderingDevice` retains a baseline working-set pool after eviction.

---

## 7. Scope, Lossless Migration Caveat & Benchmarking Your Game

### Lossless Migration Caveat

The `arena_v3`, `arena_v4`, `bistro_v2`, and `dogwalk` benchmarks measure **VRAM-compressed** S3TC/BPTC `.ctex` datasets against GDeflate `.dspkg`. Stock Godot **Lossless** `.ctex` is a different baseline: it uses image-oriented WebP lossless or PNG compression, whereas `VRAM Uncompressed` `.dstex` stores raw pixels plus GDeflate (`textures.dspkg` is a package container, not a second general-purpose image compressor).

As a result, migrating Lossless textures to `VRAM Uncompressed` can increase net export size (shrinking the `.pck` by less than `textures.dspkg` grows) while also holding uncompressed pixels in VRAM and cache. Because of this tradeoff, medium Lossless textures stay skipped by default in the migration tool. See the [Migration Guide](migration-guide.md) for per-row override options and quality warnings.

### Benchmarking Your Game

When evaluating `dsgd` on your own project:

1. **Measure boot milestones separately**: record **pre-script**, **menu-ready**, and **playable** individually. Do not collapse them into one "boot time" when a splash screen or main menu overlaps loading.
2. **Isolate each delta**: compare **renderer** (Vulkan vs. D3D12), **extension drop-in** (`.ctex` vs. `.dstex` with existing `load()`), and **batched prewarm / sliced mount** (`DSGD.request_load()` / `DSGD.load_and_mount_async()` / `DSPreloader` / `DSGD.mount_scene_async()`) as separate measurements. On NVMe, drop-in `.dstex` alone is primarily a footprint and bandwidth-bound storage optimization rather than a cold-boot speedup.
3. **Separate metrics**: report **disk/package size**, **resident VRAM**, **wall-clock load time**, and **frame spikes** during mount/reveal independently rather than extrapolating one from another. When evaluating `mount_scene_async()` spikes, test `warm_pso=true` and/or `staged_reveal=true` separately: `budget_usec` alone slices instantiation and attachment, not `_ready()` cascades or first-frame shader/PSO compilation.

---

## Related Documents

- [Runtime Texture Streaming, Prewarm & Caching](runtime-streaming-and-prewarm.md) - `DSPreloader`, `set_background_pacing()`, and `DSTextureCache` residency
- [Diagnostics, Profiling & Benchmarking](diagnostics-and-profiling.md) - `DSProfiler`, `DSContext` diagnostics, `DSRuntime` slice telemetry, and mode-switching
- [GDeflate Compression Level Benchmarks](for_developers/gdeflate-compression-benchmarks.md) - Per-asset GDeflate level 1-12 ratios and import timings
- [Demo Project (`project/README.md`)](../project/README.md) - F5 A/B benchmark and 7-mode loading demo setup
