# Benchmarks & Performance Analysis

This document summarizes the measured benchmark results behind the headline claims in the [repository README](../README.md), using two 5-iteration exported release runs (`arena_v2` captured 2026-12-09 and `bistro_v2` captured 2026-12-08, `2track` suite, `api_line=1.1`).

> [!NOTE]
> The standalone `dsgd-benchmark` harness repository used to generate these reports is currently a work in progress and will be published separately later.

---

## 1. Headline Claims Mapped to Measured Results

| Headline Claim | Measured Baseline | Measured DirectStorage (GPU GDeflate) | Ratio | Preset & Metric |
| :--- | ---: | ---: | :---: | :--- |
| **Up to 2.8x faster cold boots** | `2502.7 ms` (Stock Vanilla) | `879.7 ms` | **2.85x** | `arena_v2` Flow 1 True Cold Boot (`2.26x` vs. Tuned 16-Thread Vanilla at `1985.2 ms`) |
| **Up to 5.2x faster texture streaming** | `368.9 MiB/s` (Stock Vanilla) | `1948.8 MiB/s` (`2063.7 MiB/s` DS Batch) | **5.28x** | `bistro_v2` Flow 1 Phase 2 Logical Throughput (`2.38x` vs. Tuned Vanilla at `819.7 MiB/s`) |
| **Up to 1.8x smaller exported texture footprint** | `917.4 MiB` (uncompressed S3TC `.ctex`) | `500.9 MiB` (`textures.dspkg`) | **1.83x** | `bistro_v2` `main` (274 textures; `zone_b` 137 textures: `485.3 -> 242.1 MiB`, `2.00x` smaller) |

The `1.8x` footprint reduction applies to VRAM-compressed S3TC `.ctex` datasets (`arena_v2` and `bistro_v2`), not stock Godot Lossless WebP/PNG `.ctex` assets. See [Section 7](#7-scope-lossless-migration-caveat--benchmarking-your-game) for lossless migration behavior.

On `bistro_v2`, total cold boot drops from `2557.3 ms` to `1314.8 ms` (**1.95x** vs. Stock Vanilla, **2.21x** vs. Tuned Vanilla at `2901.1 ms`). On `arena_v2`, Phase 2 logical streaming reaches `1940.7 MiB/s` (`1964.8 MiB/s` DS Batch) vs. `554.3 MiB/s` Stock (**3.50x**) and `751.4 MiB/s` Tuned (**2.58x**), and exported texture footprint shrinks from `1337.7 MiB` to `758.6 MiB` (**1.76x** smaller vs. uncompressed S3TC `.ctex`).

---

## 2. Test Environment, Configuration & Datasets

| Item | Configuration / Value |
| :--- | :--- |
| **Execution & Build** | `exported_release`, `dsgd_64.dll` (`template_release`, `is_dev_build=false`, commit `5096a86`, `api_line=1.1`), Godot 4.7, 1080p exclusive fullscreen |
| **Extension Settings** | `staging_buffer_size_mb=64`, `queue_capacity=1024`, `texture_cache_max_entries=2048` |
| **CPU** | 12th Gen Intel Core i3-12100F (8 logical cores) |
| **GPU** | NVIDIA GeForce GTX 1050 Ti (4004 MiB dedicated VRAM, 16258 MiB shared, `UMA=false`, `d3d12`, GPU GDeflate `tier=2`, optimized compute queue) |
| **Storage (`res://`)** | `C:\` NVMe SSD, NTFS, Windows BypassIO `Enabled`, `directstorage_supported=true` |
| **Methodology** | 5 iterations per mode (median reported, min-max range shown); OS file cache purged between cold runs via `FILE_FLAG_NO_BUFFERING` (`--per-set-cleanup`) |
| **Host Contention Caveat** | Windows Defender (`MsMpEng`) active among top processes (~428-616 MiB RAM; pre-run idle CPU 1.2%-1.3%, GPU 0.0%) |
| **Self-Verification** | **2441 / 2441** assertions passed on both `arena_v2` and `bistro_v2` (zero unexpected CPU fallbacks, zero draw-time PSO compilations, material texture-type validation) |

### Datasets

- **`arena_v2`**: `main` has 329 textures (`1337.7 MiB` uncompressed S3TC -> `758.6 MiB` GDeflate, including 5 `Decal`/`SpotLight3D` `ImageTexture` compat assets and 682 checked material slots); `zone_b` has 93 textures (`280.3 MiB` raw -> `158.9 MiB` GDeflate). Light scene graph (`Ph 3 Bind` ~65-100 ms), so total load time is texture-I/O dominated.
- **`bistro_v2`**: `main` has 274 textures (`917.4 MiB` uncompressed S3TC -> `500.9 MiB` GDeflate, 3284 checked material slots); `zone_b` has 137 textures (`485.3 MiB` raw -> `242.1 MiB` GDeflate). Heavy real-world geometry and material scene graph (`Ph 3 Bind` ~725-947 ms), showing how DirectStorage behaves when non-texture scene loading (loading/uploading external `.res` `ArrayMesh` geometry plus building the material/node graph) is a major share of total boot time.

### Reading the Tables & Terminology

- **Load Phases**: `Ph 1 Disc` = dependency discovery (`.tscn` or `.dspkg` TOC scan); `Ph 2 Stream` = texture I/O, decompression, and upload (`Vanilla Stock` also parses the `.tscn` in `Ph 2`, leaving `Ph 1` and `Ph 3` near `0 ms`); `Ph 3 Bind` = loading the `.tscn`/`.res` meshes and binding prewarmed textures; `Ph 4 Inst+PSO` = scene instantiation and initial draw/PSO setup.
- **Modes & Baselines**: `Vanilla Stock` (`Mode 1`) uses standard `ResourceLoader.load_threaded_request()` on the `.tscn` with Godot's weak `ResourceCache`. `Vanilla Tuned` (`Mode 2`) is a best-effort GDScript baseline using 16-thread `load_threaded_request()` texture prewarming plus a strong reference cache. `DS CPU Fallback` (`Mode 3`) uses `SoftwareFallback`; `DS RAM/UMA` (`Mode 4`) uses DirectStorage to stage into system RAM (`ImageTexture`); `DS GPU` (`Mode 5`) streams directly into `Texture2DRD` VRAM.
- **Tracks (`T1` / `T2`)**: `T1` (Track 1) uses uncompressed S3TC payloads (`0%` compression, equal disk size) to isolate I/O and transport; `T2` (Track 2) compresses `.dspkg` payloads with GDeflate or Zstd.
- **Throughput**: `Ph 2 Logical (MiB/s)` = uncompressed S3TC payload divided by `Ph 2 Stream` wall time (end-to-end effective speed); `DS Batch (MiB/s)` = native DirectStorage queue/decompression throughput reported by `DSProfiler`.
- **Background Streaming Columns**: `Slices (W/M/H)` = `DSRuntime` adaptive pacing frames classified as **W**arm / **M**ild / **H**eavy; `B1 Stream / B2 Inst` = worst frame spike during background streaming vs. main-thread scene instantiation; `Dropped` = frames exceeding the 60 Hz budget (`16.6 ms` uncapped in B1, `18.3 ms` paced in B2).
- **Other Shorthand**: `compat` = `ImageTexture` compatibility assets required by `Decal`/`SpotLight3D`; `RID Drain` = waiting for `RenderingDevice` to free evicted GPU texture RIDs; `api_line=1.1` = benchmark harness API version.

---

## 3. Cold Boot & Size vs. Speed Comparison (Flow 1: OS Cache Purged)

Track 1 uses uncompressed S3TC payloads (`0%` compression, equal disk size) to isolate pure I/O and transport differences. Track 2 compresses `.dspkg` payloads with GDeflate or Zstd (CPU Fallback Zstd). In both tables, the Vanilla `.ctex` baseline stores uncompressed S3TC blocks on disk; stock Godot Lossless WebP/PNG `.ctex` is a separate baseline not included in these datasets.

### `arena_v2` Cold Boot (5-Iteration Median)

| Pipeline | Disk (MiB) | Size vs. Vanilla | Ph 1 Disc (ms) | Ph 2 Stream (ms) | Ph 3 Bind (ms) | Ph 4 Inst+PSO (ms) | Total (ms) | Ph 2 Logical (MiB/s) | DS Batch (MiB/s) | vs. Vanilla Stock |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| T1 Vanilla Stock (`load_threaded_request`, `.ctex`) | 1337.7 | 1.00x | 0.0 | 2413.4 | 0.0 | 89.3 | 2502.7 (2486.7-2557.4) | 554.3 | - | 1.00x |
| T1 Vanilla Tuned (16-Thread + Cache, `.ctex`) | 1337.7 | 1.00x | 42.8 | 1780.3 | 64.6 | 97.6 | 1985.2 (1973.3-2345.3) | 751.4 | - | 1.26x |
| T1 DS CPU Fallback (`SoftwareFallback`, Raw) | 1339.0 | 1.00x | 7.4 | 1211.0 | 87.8 | 100.0 | 1406.1 (1392.4-2653.3) | 1104.6 | 1175.7 | 1.78x |
| T1 DS RAM/UMA (D3D12 Queue -> CPU, Raw) | 1339.0 | 1.00x | 7.8 | 1232.8 | 78.0 | 95.0 | 1413.7 (1408.5-1421.3) | 1085.1 | 1176.3 | 1.77x |
| T1 DS GPU Raw (DirectStorage DMA, Raw) | 1339.0 | 1.00x | 7.7 | 1136.9 | 70.3 | 93.1 | 1308.0 (1302.0-1327.5) | 1176.6 | 1190.3 | 1.91x |
| T2 DS CPU Fallback (`SoftwareFallback`, GDeflate) | 758.6 | 1.76x smaller | 7.6 | 1355.3 | 99.3 | 91.0 | 1553.3 (1548.3-1651.2) | 987.0 | 1050.8 | 1.61x |
| T2 DS CPU Fallback (`SoftwareFallback`, Zstd) | 758.6 | 1.76x smaller | 7.2 | 690.3 | 99.8 | 94.6 | 891.9 (881.1-898.8) | 1937.8 | 3294.5 | 2.81x |
| T2 DS RAM/UMA (D3D12 Queue + CPU GDeflate) | 758.6 | 1.76x smaller | 7.7 | 1522.1 | 87.0 | 90.8 | 1707.7 (1645.3-1758.7) | 878.8 | 1102.9 | 1.47x |
| **T2 DS GPU GDeflate (DirectStorage DMA + Compute)** | **758.6** | **1.76x smaller** | **7.6** | **689.3** | **94.1** | **88.8** | **879.7 (873.0-882.9)** | **1940.7** | **1964.8** | **2.85x** |

### `bistro_v2` Cold Boot (5-Iteration Median)

| Pipeline | Disk (MiB) | Size vs. Vanilla | Ph 1 Disc (ms) | Ph 2 Stream (ms) | Ph 3 Bind (ms) | Ph 4 Inst+PSO (ms) | Total (ms) | Ph 2 Logical (MiB/s) | DS Batch (MiB/s) | vs. Vanilla Stock |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| T1 Vanilla Stock (`load_threaded_request`, `.ctex`) | 917.4 | 1.00x | 0.0 | 2486.7 | 0.1 | 70.6 | 2557.3 (2550.1-2579.4) | 368.9 | - | 1.00x |
| T1 Vanilla Tuned (16-Thread + Cache, `.ctex`) | 917.4 | 1.00x | 941.3 | 1119.1 | 764.7 | 75.9 | 2901.1 (2854.9-3020.7) | 819.7 | - | 0.88x |
| T1 DS CPU Fallback (`SoftwareFallback`, Raw) | 918.3 | 1.00x | 10.6 | 805.1 | 912.7 | 71.3 | 1799.7 (1703.9-1896.0) | 1139.5 | 1225.3 | 1.42x |
| T1 DS RAM/UMA (D3D12 Queue -> CPU, Raw) | 918.3 | 1.00x | 7.3 | 840.5 | 851.7 | 69.9 | 1769.4 (1670.5-1894.8) | 1091.4 | 1079.9 | 1.45x |
| T1 DS GPU Raw (DirectStorage DMA, Raw) | 918.3 | 1.00x | 6.7 | 795.9 | 945.0 | 76.8 | 1824.3 (1695.8-2362.9) | 1152.6 | 1177.6 | 1.40x |
| T2 DS CPU Fallback (`SoftwareFallback`, GDeflate) | 500.9 | 1.83x smaller | 7.0 | 1154.9 | 725.4 | 73.3 | 1960.6 (1931.7-1993.8) | 794.3 | 843.4 | 1.30x |
| T2 DS CPU Fallback (`SoftwareFallback`, Zstd) | 500.9 | 1.83x smaller | 7.0 | 630.8 | 772.0 | 82.0 | 1491.8 (1382.1-2123.8) | 1454.2 | 1590.2 | 1.71x |
| T2 DS RAM/UMA (D3D12 Queue + CPU GDeflate) | 500.9 | 1.83x smaller | 7.9 | 1178.8 | 946.8 | 72.8 | 2206.3 (2173.0-2315.8) | 778.2 | 753.5 | 1.16x |
| **T2 DS GPU GDeflate (DirectStorage DMA + Compute)** | **500.9** | **1.83x smaller** | **6.7** | **470.7** | **766.2** | **71.1** | **1314.8 (1285.4-1569.3)** | **1948.8** | **2063.7** | **1.95x** |

> [!NOTE]
> Stock Vanilla (`load_threaded_request`) parses the `.tscn` inside `Ph 2 Stream` (leaving `Ph 3 Bind` near `0.0 ms`), so use `Total (ms)` for cross-mode comparison.

### Key Takeaways

- **Pure transport win (Track 1)**: Even at equal disk size, `DS GPU Raw` cuts cold boot by **1.91x** on `arena_v2` and **1.40x** on `bistro_v2`. `DSPkg` TOC discovery also drops `Ph 1 Disc` on `bistro_v2` from `941.3 ms` (Tuned Vanilla) to `6.7-10.6 ms`.
- **GPU vs. CPU decompression tradeoff**: On GPU, reading ~43-45% fewer bytes from NVMe plus compute decompression beats uncompressed reads (`1308.0 -> 879.7 ms` on `arena_v2`; `1824.3 -> 1314.8 ms` on `bistro_v2`). On CPU-only paths (`DS CPU Fallback`), Zstd is dramatically faster than CPU GDeflate (`891.9 ms` vs. `1553.3 ms` on `arena_v2`; `1491.8 ms` vs. `1960.6 ms` on `bistro_v2`), which is why Linux/macOS exports default to Zstd recompression.
- **Scene-bind ceiling on `bistro_v2`**: `Ph 2 Stream` drops from `1119.1 ms` (Tuned Vanilla) / `2486.7 ms` (Stock Vanilla) to `470.7 ms`, while `Ph 3 Bind` remains ~`725-947 ms` across prewarmed modes. DirectStorage accelerates texture streaming, not non-texture scene loading (external `.res` mesh I/O/upload and material/node construction).

---

## 4. Player Lifecycle Flows (Cold Boot, Warm OS Cache, Level Swap, Respawn)

| Player Flow | Preset | Vanilla Stock | Vanilla Tuned | DS GPU Raw | DS CPU GDeflate | DS CPU Zstd | DS GPU GDeflate |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Flow 1: True Cold Boot** (Cold OS Cache) | `arena_v2` | 2502.7 ms (1337.7 MiB) | 1985.2 ms (1337.7 MiB) | 1308.0 ms (1339.0 MiB) | 1553.3 ms (758.6 MiB) | 891.9 ms (758.6 MiB) | **879.7 ms** (758.6 MiB) |
| **Flow 1: True Cold Boot** (Cold OS Cache) | `bistro_v2` | 2557.3 ms (917.4 MiB) | 2901.1 ms (917.4 MiB) | 1824.3 ms (918.3 MiB) | 1960.6 ms (500.9 MiB) | 1491.8 ms (500.9 MiB) | **1314.8 ms** (500.9 MiB) |
| **Flow 2: Quit & Relaunch** (Warm OS Cache) | `arena_v2` | 1077.2 ms (1337.7 MiB) | **763.4 ms** (1337.7 MiB) | 1299.2 ms (1339.0 MiB) | 1419.4 ms (758.6 MiB) | 852.4 ms (758.6 MiB) | 866.2 ms (758.6 MiB) |
| **Flow 2: Quit & Relaunch** (Warm OS Cache) | `bistro_v2` | 1211.1 ms (917.4 MiB) | 989.9 ms (917.4 MiB) | 1317.8 ms (918.3 MiB) | 1606.8 ms (500.9 MiB) | 1090.1 ms (500.9 MiB) | **976.4 ms** (500.9 MiB) |
| **Flow 3: Level Swap** (Cold `zone_b`, cleared cache) | `arena_v2` | 562.4 ms (280.3 MiB) | 447.0 ms (280.3 MiB) | 339.4 ms (280.7 MiB) | 379.8 ms (158.9 MiB) | **241.5 ms** (158.9 MiB) | 245.1 ms (158.9 MiB) |
| **Flow 3: Level Swap** (Cold `zone_b`, cleared cache) | `bistro_v2` | 1989.7 ms (485.3 MiB) | 2686.9 ms (485.3 MiB) | 1376.4 ms (485.8 MiB) | 1612.1 ms (242.1 MiB) | 1371.5 ms (242.1 MiB) | **1306.3 ms** (242.1 MiB) |
| **Flow 4: Same-Level Respawn** (`zone_b` -> `zone_b`) | `arena_v2` | 263.8 ms (280.3 MiB) | 79.3 ms (0.0 MiB) | 74.8 ms (0.0 MiB) | **71.9 ms** (0.0 MiB) | 73.1 ms (0.0 MiB) | 73.0 ms (0.0 MiB) |
| **Flow 4: Same-Level Respawn** (`zone_b` -> `zone_b`) | `bistro_v2` | 929.7 ms (485.3 MiB) | 575.7 ms (0.0 MiB) | 563.6 ms (0.0 MiB) | 550.6 ms (0.0 MiB) | **543.9 ms** (0.0 MiB) | 570.0 ms (0.0 MiB) |

- **Flow 2 (Warm OS Cache)**: Vanilla `.ctex` stores uncompressed S3TC on disk, so when the dataset fits in Windows Standby RAM, Vanilla copies uncompressed blocks straight from memory with zero decompression. DirectStorage Mode 5 executes unbuffered NVMe DMA (`BypassIO`) + GPU GDeflate compute decompression on every launch, yet still edges out Tuned Vanilla on `bistro_v2` (`976.4 ms` vs. `989.9 ms`) thanks to fast `DSPkg` discovery and `470.7 ms` streaming.
- **Flow 4 (Same-Level Respawn)**: Stock Vanilla relies on Godot's weak `ResourceCache`, so freeing `zone_b` drops its textures (`280.3` / `485.3 MiB` re-read on respawn). `DSTextureCache` keeps strong references (`0.0 MiB` disk read), cutting `arena_v2` respawn from `263.8 ms` to `73.0 ms` (**3.61x**).

---

## 5. Open-World Background Zone Streaming Under Active 3D Gameplay (Scenario B)

Streams `zone_b` into a live orbiting 3D scene (`arena_v2` also runs a deterministic CPU gameplay simulation).

- **B1 (Uncapped `Engine.max_fps = 0`)**: Both Vanilla Tuned (`concurrency=16`) and DS Mode 5 (`background_pacing=false`, `chunk_size=16`) run unthrottled for maximum background throughput.
- **B2 (60 FPS Paced `Engine.max_fps = 60`)**: Both Vanilla Tuned (`concurrency=4`, `2 ms` harvest budget) and DS Mode 5 (`DSRuntime.set_background_pacing(true)`, `chunk_size=1`, `2 MiB` cap) pace work to protect 60 FPS.

### `arena_v2` Background Streaming

| Scenario & Mode | Base FPS | Stream FPS | 1% Low FPS | Worst Spike (B1 Stream / B2 Inst) | Dropped | Stream Wall (ms) | Proc CPU (ms) | Slices (W/M/H) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| **B1** Vanilla Stock | 85.5 | 90.5 | 53.2 | 18.8 ms (`11.8 / 18.8`) | 1 (>16.6ms) | 465.3 | 1531.3 | - |
| **B1** Vanilla Tuned | 85.0 | 23.8 | 6.0 | 167.4 ms (`167.4 / 18.6`) | 5 (>16.6ms) | 436.0 | 1671.9 | - |
| **B1** DS GPU Raw | 85.7 | 87.7 | 55.6 | 18.0 ms (`18.0 / 10.0`) | 1 (>16.6ms) | 297.0 | 1718.8 | 20 / 0 / 0 |
| **B1** DS CPU GDeflate | 85.1 | 72.0 | 35.0 | 28.6 ms (`28.6 / 18.9`) | 4 (>16.6ms) | 332.4 | 9671.9 | 15 / 2 / 0 |
| **B1** DS CPU Zstd | 85.5 | 69.5 | 20.7 | 48.4 ms (`48.4 / 10.5`) | 4 (>16.6ms) | 228.6 | 2234.4 | 5 / 4 / 0 |
| **B1** DS GPU GDeflate | 84.8 | 55.3 | 29.1 | 34.4 ms (`34.4 / 10.1`) | 7 (>16.6ms) | 265.2 | 1046.9 | 2 / 5 / 2 |
| **B2 (60 FPS)** Vanilla Stock | 60.7 | 62.2 | 40.8 | 24.5 ms (`16.8 / 24.5`) | 1 (>18.3ms) | 462.6 | 1578.1 | - |
| **B2 (60 FPS)** Vanilla Tuned | 60.7 | 47.4 | 21.9 | 45.6 ms (`45.6 / 24.6`) | 10 (>18.3ms) | 499.4 | 1859.4 | - |
| **B2 (60 FPS)** DS GPU Raw | 61.0 | 60.8 | 43.4 | 23.1 ms (`23.1 / 15.8`) | 4 (>18.3ms) | 1240.2 | 1453.1 | 71 / 0 / 0 |
| **B2 (60 FPS)** DS CPU GDeflate | 61.1 | 60.8 | 42.0 | 23.8 ms (`23.8 / 15.7`) | 1 (>18.3ms) | 1224.2 | 7875.0 | 34 / 0 / 0 |
| **B2 (60 FPS)** DS CPU Zstd | 60.7 | 61.0 | 42.1 | 23.7 ms (`23.7 / 15.7`) | 2 (>18.3ms) | 1057.4 | 2078.1 | 29 / 0 / 0 |
| **B2 (60 FPS)** DS GPU GDeflate | 60.7 | 60.8 | 42.5 | 23.5 ms (`23.5 / 15.7`) | 4 (>18.3ms) | 1224.8 | 1515.6 | 70 / 0 / 0 |

### `bistro_v2` Background Streaming

| Scenario & Mode | Base FPS | Stream FPS | 1% Low FPS | Worst Spike (B1 Stream / B2 Inst) | Dropped | Stream Wall (ms) | Proc CPU (ms) | Slices (W/M/H) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| **B1** Vanilla Stock | 117.3 | 112.6 | 103.1 | 68.5 ms (`9.7 / 68.5`) | 2 (>16.6ms) | 1892.5 | 2046.9 | - |
| **B1** Vanilla Tuned | 124.6 | 111.3 | 97.9 | 73.6 ms (`10.3 / 73.6`) | 2 (>16.6ms) | 2823.3 | 2140.6 | - |
| **B1** DS GPU Raw | 125.6 | 113.2 | 55.1 | 76.4 ms (`16.8 / 76.4`) | 3 (>16.6ms) | 1325.3 | 1546.9 | 53 / 0 / 0 |
| **B1** DS CPU GDeflate | 125.4 | 112.9 | 32.0 | 74.0 ms (`31.3 / 74.0`) | 3 (>16.6ms) | 1461.0 | 12078.1 | 71 / 0 / 0 |
| **B1** DS CPU Zstd | 125.7 | 112.0 | 34.1 | 65.8 ms (`29.4 / 65.8`) | 3 (>16.6ms) | 1338.3 | 3015.6 | 24 / 0 / 0 |
| **B1** DS GPU GDeflate | 124.1 | 98.0 | 20.2 | 67.8 ms (`49.4 / 67.8`) | 11 (>16.6ms) | 1334.4 | 1390.6 | 6 / 10 / 1 |
| **B2 (60 FPS)** Vanilla Stock | 60.7 | 58.5 | 38.7 | 71.9 ms (`16.9 / 71.9`) | 2 (>18.3ms) | 1900.1 | 1828.1 | - |
| **B2 (60 FPS)** Vanilla Tuned | 58.4 | 58.8 | 26.8 | 79.7 ms (`37.3 / 79.7`) | 3 (>18.3ms) | 2931.3 | 2328.1 | - |
| **B2 (60 FPS)** DS GPU Raw | 60.7 | 58.9 | 39.0 | 83.6 ms (`20.1 / 83.6`) | 10 (>18.3ms) | 3199.6 | 2078.1 | 138 / 0 / 0 |
| **B2 (60 FPS)** DS CPU GDeflate | 60.7 | 58.9 | 38.2 | 81.5 ms (`17.6 / 81.5`) | 2 (>18.3ms) | 3178.4 | 8718.8 | 65 / 0 / 0 |
| **B2 (60 FPS)** DS CPU Zstd | 60.7 | 59.0 | 38.7 | 79.0 ms (`17.6 / 79.0`) | 2 (>18.3ms) | 3245.7 | 2593.8 | 66 / 0 / 0 |
| **B2 (60 FPS)** DS GPU GDeflate | 60.7 | 58.9 | 38.9 | 83.6 ms (`22.7 / 83.6`) | 11 (>18.3ms) | 3163.6 | 1968.8 | 138 / 0 / 0 |

### Key Takeaways

- **Why background pacing matters**: Uncapped `DS GPU GDeflate` (`B1`) finishes quickly (`265.2 ms` on `arena_v2`), but GPU compute decompression competes with 3D rendering on a GTX 1050 Ti (`84.8 -> 55.3 FPS`, 1% low `29.1 FPS`). Enabling `DSRuntime.set_background_pacing(true)` with `chunk_size = 1` and a `2 MiB` cap (`B2`) keeps `arena_v2` locked at `60.8 FPS` (`42.5 FPS` 1% low, `23.5 ms` worst spike, `70 / 0 / 0` slices), compared to Tuned Vanilla's `47.4 FPS` / `21.9 FPS` 1% low / `45.6 ms` spike.
- **CPU offload during gameplay**: In `B2`, `DS GPU GDeflate` uses **5.2x less** process CPU time than `DS CPU GDeflate` on `arena_v2` (`1515.6 ms` vs. `7875.0 ms`) and **4.4x less** on `bistro_v2` (`1968.8 ms` vs. `8718.8 ms`).
- **Isolating streaming vs. instantiation spikes**: On `bistro_v2` `B2`, the ~`72-84 ms` worst frame across all modes occurs in `B2 Inst` (main-thread scene instantiation), while the `B1 Stream` phase stays at `17.6-22.7 ms` across DirectStorage modes vs. `37.3 ms` for Tuned Vanilla.

---

## 6. Cache Residency & Memory Reclamation Verification (Scenario C, Mode 5)

| Metric | `arena_v2` | `bistro_v2` |
| :--- | ---: | ---: |
| Expected / Cached Textures After Prewarm | 329 / 329 | 274 / 274 |
| Warm Same-Scene Re-Bind Total / Bind (ms) | 130.79 ms / 55.76 ms | 494.07 ms / 417.36 ms |
| Warm Same-Scene Disk Bytes Read | 0 B | 0 B |
| `DSTextureCache.clear_unused()` Evicted / Duration | 329 entries / 1912 usec | 274 entries / 1359 usec |
| Render-Thread RID Drain Duration (10 frames + `frame_post_draw`) | 13.37 ms | 13.11 ms |
| `DSTextureCache.get_cached_count()` After Eviction | 0 | 0 |
| Texture VRAM Baseline / Loaded / Post-Evict (MiB) | 44.7 / 1975.3 / 591.2 MiB | 44.7 / 1038.5 / 76.8 MiB |
| Texture VRAM Delta / Reclaimed (MiB) | +1930.6 MiB / -1384.1 MiB | +993.9 MiB / -961.7 MiB |
| Total Device VRAM Baseline / Loaded / Post-Evict (MiB) | 78.2 / 2057.7 / 663.1 MiB | 78.2 / 1476.8 / 136.2 MiB |
| Total Device VRAM Delta / Reclaimed (MiB) | +1979.5 MiB / -1394.7 MiB | +1398.6 MiB / -1340.6 MiB |

`DSTextureCache.get_cached_count()` returns cleanly to `0` on both presets; Godot's `RenderingDevice` retains a baseline working-set pool after eviction.

---

## 7. Scope, Lossless Migration Caveat & Benchmarking Your Game

### Lossless Migration Caveat

The `arena_v2` and `bistro_v2` benchmarks measure **VRAM-compressed** S3TC/BPTC `.ctex` datasets against GDeflate `.dspkg`. Stock Godot **Lossless** `.ctex` is a different baseline: it uses image-oriented WebP lossless or PNG compression, whereas `VRAM Uncompressed` `.dstex` stores raw pixels plus GDeflate (`textures.dspkg` is a package container, not a second general-purpose image compressor).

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
