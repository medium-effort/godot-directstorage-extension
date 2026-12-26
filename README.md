<div align="center">
  <img src="./.github/images/dsgd_icon.jpg" alt="dsgd_icon" width="128" />

## dsgd
### Unofficial DirectStorage Binding for Godot 4

#### Up to:<br/>2.8x faster cold boots · 2.6x faster texture streaming · 1.9x smaller 3D texture footprint<sup><a href="#note-1">*</a></sup><br/>in Windows 10/11<sup><a href="#note-2">**</a></sup>
</div>
<br/>

To quote from [Microsoft's readme](https://github.com/microsoft/DirectStorage) about DirectStorage,

> DirectStorage is a feature intended to allow games to make full use of high-speed storage (such as NVMe SSDs) that can can deliver multiple gigabytes a second of small (eg 64kb) data reads with minimal CPU overhead.

`dsgd` brings DirectStorage direct-to-VRAM texture streaming to Godot 4 on Windows (D3D12), using GDeflate compression by default for a smaller exported texture footprint than uncompressed VRAM-compressed `.ctex` (stock Lossless WebP/PNG `.ctex` can be smaller), with a transparent multi-threaded CPU fallback on Linux, macOS, and non-D3D12 Windows renderers.

## Features

- **Hardware-Accelerated Texture Streaming**: Streams D3D12-aligned `.dstex` textures directly into VRAM on Windows D3D12 with minimal CPU overhead.
- **GDeflate Texture Compression**: Uses Godot's import pipeline to encode `.png`, `.jpg`, `.jpeg`, `.webp`, `.tga`, and `.dds` textures into GDeflate-compressed `.dstex` payloads (instead of `.ctex`, leaving source files untouched) for a smaller footprint than uncompressed S3TC `.ctex` and fast GPU decompression. See the [Migration Guide](docs/migration-guide.md) and [Benchmarks](docs/benchmarks.md) for lossless `.ctex` tradeoffs.
- **Automatic Export Packaging**: Packs `.dstex` assets into a single `textures.dspkg` archive for low-overhead DirectStorage offset streaming (with optional basic TOC encryption), and deploys DirectStorage DLLs and license notices beside exported binaries.
- **Cross-Platform Software Fallback**: Runs the exact same `.dstex` and `.dspkg` assets on Linux, macOS, and non-D3D12 Windows via `SoftwareFallback` (multi-threaded CPU Zstd/GDeflate decompression).
- **Drop-in `ResourceLoader` Integration**: Hooks Godot's `load()` transparently via `DSResourceFormatLoader` so existing scenes and scripts load `.dstex` and `.dspkg` assets with no code changes.<sup><a href="#note-3">***</a></sup>
- **Async Texture Prewarming**: Provides `DSTextureCache` and `DSPreloader` for tagged, stutter-free background texture streaming and VRAM budget management.
- **Texture Migration Tool**: Includes an editor dialog (**Project > Tools > dsgd Tools... (DirectStorage) > Migrate textures to DirectStorage...**) to batch-convert existing project textures to `.dstex`.
- **LightmapGI Layered Streaming**: A `DirectStorage Texture2DArray` importer converts baked lightmap atlases into layered 2D_ARRAY `.dstex` assets that stream through DirectStorage. Re-bakes can restore the importer automatically, and existing `.ctexarray` sidecars can be migrated while keeping their slice grid and UID.

## Who Is This For?

`dsgd` is built primarily for **texture-heavy 3D desktop games** targeting Windows (D3D12) where loading or streaming hundreds of megabytes (or gigabytes) of VRAM textures is a measurable bottleneck.

**Best fit:**
- **Texture-heavy 3D games (PBR, high-res stylized, or large worlds)**: Projects shipping large S3TC/BPTC (`VRAM Compressed`) texture libraries that want faster cold boots, faster level swaps, and up to 1.9x smaller exported texture footprints against uncompressed S3TC `.ctex` on the measured 3D datasets without switching to Basis Universal.
- **Open-world and seamless zone-streaming games**: Games that stream textures during active gameplay and need paced background GPU uploads (`DSPreloader` + `DSTextureCache`) with much lower CPU overhead than multi-threaded CPU decompression.
- **Cross-platform desktop games with a primary Windows D3D12 target**: Projects that want DirectStorage hardware acceleration on Windows while keeping the exact same asset pipeline running on Linux and macOS via `SoftwareFallback`.

**Probably not worth it (use Godot's built-in `Texture2D` importer instead):**
- **Pure 2D, pixel-art, or UI-heavy games**: Godot's built-in importer already supports Lossless/Lossy PNG and WebP `.ctex` compression (which is usually smaller for 2D art and can also be smaller than raw+GDeflate `.dstex` for medium lossless assets in 3D projects) and avoids `.dstex` GPU padding and compatibility caveats. Choose `VRAM Uncompressed` `.dstex` only when you need exact pixels plus the DirectStorage GPU prewarm path and have VRAM and package-size headroom, not for disk savings.
- **Lightweight or low-asset 3D games**: If your project only ships tens of megabytes of textures, load times are already short enough that adding a separate `textures.dspkg` archive, D3D12 requirement, and runtime DLL deployment brings little practical gain. Even for disk size, GDeflate/Zstd mainly shrink large `VRAM Compressed` S3TC/BPTC or large uncompressed RGBA8 textures; savings on small textures are minimal.
- **Geometry- or shader-bound scenes**: `dsgd` accelerates texture I/O and upload, not `.res` mesh loading, node instantiation, or PSO/shader compilation.
- **Projects relying on Godot 4.8's opt-in texture streaming**: Textures imported as `.dstex` cannot use Godot 4.8's opt-in texture streaming until `dsgd` adds mip-level streaming support (see [Texture Import & Compression](docs/import-and-compression.md)).
- **Non-D3D12, mobile, or web projects**: DirectStorage hardware DMA only runs on Windows D3D12 (x64); mobile and web are unsupported. Embed PCK exports are supported on desktop, but `textures.dspkg` must stay a standalone file beside the executable (embedding the archive inside the PCK disables DirectStorage DMA).

## Supported Platforms

| Platform | Target Architectures | Backend | Notes |
| :--- | :--- | :--- | :--- |
| Windows 10/11 | `x86_64` | DirectStorage + GPU GDeflate (D3D12) | BypassIO on NVMe + NTFS; standard I/O on other local volumes. Falls back to `SoftwareFallback` on non-D3D12 renderers. |
| Windows 10/11 | `arm64` | DirectStorage + GPU GDeflate (D3D12) | Supported but hardware-untested: native ARM64 builds, per-architecture runtime DLL staging, and D3D12/Win32DirectStorage backend initialization are CI-smoked under WARP. GPU GDeflate decompression and real NVMe/BypassIO behavior have not been verified on ARM64 hardware; `SoftwareFallback` remains available on non-D3D12 renderers. |
| Linux | `x86_64` | `SoftwareFallback` (CPU Zstd / GDeflate) | Recompresses texture payloads in `.dspkg` to Zstd by default for fast CPU decompression and smaller installs than uncompressed texture payloads (not guaranteed smaller than stock Lossless WebP/PNG `.ctex`). |
| macOS | Universal (`x86_64`, `arm64`) | `SoftwareFallback` (CPU Zstd / GDeflate) | Recompresses texture payloads in `.dspkg` to Zstd by default for fast CPU decompression and smaller installs than uncompressed texture payloads (not guaranteed smaller than stock Lossless WebP/PNG `.ctex`). |

Requires **Godot 4.7** (tested on Godot 4.7.2).

## Installation & Quick Start

1. **Switch to D3D12 (Windows)**: If your project is not already using Direct3D 12, set **Project Settings > General > Rendering > Rendering Device > Driver.windows** (`rendering/rendering_device/driver.windows`) to `d3d12` and restart the editor.
2. **Install the Addon**: Place `directstorage_accelerator/` in your project's `addons/` directory and enable **dsgd - Unofficial DirectStorage binding** in **Project Settings > Plugins** (this registers the `DSRuntime` autoload).
3. **Install DirectStorage Runtime (Windows)**: Open **Project > Tools > dsgd Tools... (DirectStorage) > Manage DirectStorage Runtime...** to download, review Microsoft's license, and install `dstorage.dll` and `dstoragecore.dll` (the dialog opens automatically on Windows when you enable the plugin if the runtime DLLs are not installed yet). The runtime DLLs are not bundled in this repository and must be installed before exporting on Windows.
4. **Import & Export**: Newly imported textures use the `.dstex` importer (`3D (Streaming)` preset by default) and load transparently through `ResourceLoader.load()`. On export, the `dsgd` export plugin (`dsgd Extension`) packs them into `textures.dspkg` automatically.

## Documentation

- [Migration Guide](docs/migration-guide.md) - Batch-converting existing project textures to `.dstex` and rolling back
- [Texture Import & Compression](docs/import-and-compression.md) - `.dstex` workflow, NPOT sizing, GDeflate level guidance, and chunked payloads
- [Runtime Streaming, Prewarm & Caching](docs/runtime-streaming-and-prewarm.md) - GPU/CPU fallback, volume I/O, `DSPreloader` streaming, `DSTextureCache` ownership, stall diagnostics, and Runtime API
- [DSGD Facade Guide](docs/dsgd-facade-guide.md) - Advanced / all-in `DSGD.*` API replacing Godot's `load_threaded_*`, async scene loading, `add_child()`, and cache residency controls
- [Scene Mounting & Progressive Attach](docs/scene-mounting-and-progressive-attach.md) - Designing game scenes for frame-budgeted mounting, deferred-call ordering, `current_scene` handoff, and safe shell teardown
- [Diagnostics, Profiling & Benchmarking](docs/diagnostics-and-profiling.md) - `DSProfiler`, `DSContext` capability/loader diagnostics, `DSRuntime` slice telemetry, and mode-switching
- [Benchmarks & Performance Analysis](docs/benchmarks.md) - Full cold-boot, background-streaming, and footprint breakdown for `arena_v3`, `arena_v4`, `bistro_v2`, and `dogwalk`
- [Addon Reference](project/addons/directstorage_accelerator/README.md) - `.dstex` import settings, `dsgd_extension/*` Project Settings, export preset options, and the LightmapGI layered-texture workflow
- [Layered Format Reference](docs/for_developers/format-versions.md#layered-texture-layout) - v3 `.dstex` and v5 `.dspkg` layered subresource layout for developers
- [Exporting Your Project](docs/exporting-guide.md) - Standard export walkthrough, shipped files across Windows/Linux/macOS, and common export options
- [Encryption Guide](docs/encryption-guide.md) - `.dspkg` archive encryption and PCK key delivery
- [Verifying an Exported Build](docs/verifying-an-exported-build.md) - Checking exported archives, runtime DLLs, and license outputs
- [Custom Godot Builds](docs/custom-godot-builds.md) - Building Godot from source with D3D12 enabled
- [Demo Project (`project/README.md`)](project/README.md) - F5 A/B benchmark and 7-mode loading demo (`loading_demo_menu.tscn`, procedural asset generator setup via EditorScript or headless CLI)

### For Developers
- [Building & Testing from Source](docs/for_developers/building-and-testing.md) - Prerequisites, DirectStorage SDK fetch, `gdextest` suites, `.env` remote builds, artifact sync, and GDExtension hot-reload
- [Worktrunk Setup](docs/for_developers/worktrunk-setup.md) - Parallel agent worktree workflow, shared SCons cache, and prebuilt `godot-cpp` setup
- [Binary Format Version History](docs/for_developers/format-versions.md) - `.dstex` (v1–v3) and `.dspkg` (v1–v5) layouts, defaults, and capability bits
- [GDeflate Compression Level Benchmarks](docs/for_developers/gdeflate-compression-benchmarks.md) - Per-asset S3TC, stylized, and RGBA8 compression tables and timings
- [Export & Archive Behaviour](docs/for_developers/export-and-archive-behaviour.md) - Developer internals for export packaging and archive layout

## Building from Source

**Prerequisites**: Git, Python 3.8+, SCons `>= 4.11`, and (on Windows) Visual Studio 2022/2026 Build Tools with the C++ workload and Windows 10/11 SDK. Native Windows ARM64 builds also need the C++ ARM64/ARM64EC build tools and the ARM64 Spectre-mitigated libraries.

```powershell
git submodule update --init --recursive
python -m pip install --upgrade "scons>=4.11"
python tools/fetch_directstorage.py

scons platform=windows target=template_debug
scons platform=windows target=template_release
```

On Linux or macOS, pass `platform=linux` or `platform=macos` (no DirectStorage SDK fetch needed; builds `SoftwareFallback`). Compiled binaries are placed in `project/addons/directstorage_accelerator/bin/`.

For Windows ARM64, pass `arch=arm64` (cross-compiles from an x64 host, builds natively on an ARM64 host):

```powershell
scons platform=windows arch=arm64 target=template_debug
scons platform=windows arch=arm64 target=template_release
```

The DirectStorage runtime DLLs are installed under `bin/x64/` or `bin/arm64/` to match the host architecture, and extension binaries use the `dsgd_64*` or `dsgd_arm64*` stem.

## Roadmap
- [x] Windows on ARM support (build, CI, and a WARP backend-init smoke are in place; GPU decompression and hardware behavior on ARM64 remain untested)
- [x] Support Embed PCK binary format (desktop; `textures.dspkg` stays a standalone file beside the executable; the pack scan reports `status=unverified` when the executable cannot be resolved)
- [x] Zstd asset compression export for MacOS/Linux for faster CPU decompression
- [ ] Support mip-level texture streaming (Godot 4.8.x) - until then, `.dstex` textures cannot use Godot 4.8's opt-in texture streaming
- [ ] Full on GPU Zstd decompression support (DirectStorage 1.4)

## Contributing

Contributions are welcome! Please read [CONTRIBUTING.md](CONTRIBUTING.md) for SPDX header conventions, build/test checks, and our [Contributor License Agreement (CLA.md)](CLA.md).

## Trademarks and Attribution

### License

`dsgd` is licensed under the **Mozilla Public License, v. 2.0 (MPL-2.0)** (`LICENSE`), except for the eight shipped runtime GDScript helpers (`ds_runtime.gd`, `ds_preloader.gd`, `ds_batch_manager.gd`, `ds_dspkg_static.gd`, `dsgd.gd`, `ds_load_task.gd`, `ds_mount_options.gd`, and `ds_prewarm_task.gd`), which are licensed under the **MIT License** (`LICENSE-MIT`) so games can freely localize, tune, or adapt them.

- **Closed-source and commercial games are permitted:** You can bundle `dsgd` with proprietary games without disclosing your game's own code or assets; only modifications made to `dsgd`'s own MPL-2.0 files must be shared under MPL-2.0.
- **Export compliance (MPL-2.0 Section 3.2(a)):** Keep `dsgd_extension/include_dsgd_license_file` enabled (default) so `dsgd_LICENSE.txt` is written beside exported binaries. If you disable it to display attributions in-game, include the MPL-2.0 license notice, the DSGD source URL (`https://github.com/medium-effort/godot-directstorage-extension`), and the attributions from `THIRD_PARTY_NOTICES.txt` (plus Microsoft's DirectStorage runtime `LICENSE.txt` and `NOTICES.txt` when shipping `dstorage.dll` / `dstoragecore.dll`).

### Trademarks and Notices

This project (dsgd) is an independent project and is not affiliated with, endorsed by, or sponsored by Microsoft. Microsoft and DirectStorage are trademarks of the Microsoft group of companies. The DirectStorage SDK and runtime are used under Microsoft's license and are not redistributed from this repository; see [Building from Source](#building-from-source).

Third-party license texts and attributions are in `THIRD_PARTY_NOTICES.txt` at the repository root; the project's own licenses are in `LICENSE` (MPL-2.0) and `LICENSE-MIT` (MIT). The build copies them into the addon folder, and the exporter deploys them next to exported binaries as `dsgd_LICENSE.txt` (with the DirectStorage runtime texts appended when merging is enabled) or as a separate `DIRECTSTORAGE_LICENSE.txt`. These files are exporter-managed: every export removes them and writes the set selected by the preset, so disabling an option deletes the previous export's copy.

---

<details>
<summary><b>AI Disclaimer</b></summary>

Most of the source code of this project are written with the assistance of AI.

List of tools used:
- Antigravity IDE
- Opencode
    - opencode-rules

List of models used:
- Gemini 3.6 Flash
- Gemini 3.7 Flash
- Gemini 3.8 Flash
- Gemini 4 Argon
- Gemini 4 Hydrogen
- Gemini Helium
- Gemini 4 Neon
- Claude Opus 4.6
- Claude Sonnet 4.6
- Claude Opus 5.5
- Claude Sonnet 5.5
- Muse Spark 1.2 Contributor
- Muse Spark 1.3 Contributor
- Hy4 Flash
- Deepseek V4.1 Flash 1017
- Deepseek V4.1 Flash 1214
- Beam Contributor
- Kimi K3
- GPT 5 Luna

</details>


---

<a id="note-1"></a>
\* Based on median 5-iteration benchmarks (`arena_v3`, `arena_v4`, `bistro_v2`, and `dogwalk` presets, exported release, 1080p) on an Intel Core i3-12100F, GTX 1050 Ti (D3D12, GPU GDeflate), and NVMe SSD with cold OS file cache (`FILE_FLAG_NO_BUFFERING`) on Windows 11. Cold-boot speedup (`2.8x`) compares total load time against Stock Vanilla; texture-streaming speedup (`2.6x`) compares `Ph 2` logical throughput against 16-thread Tuned Vanilla (excluding `.tscn`/`.res` bind). Texture footprint compares `.dspkg` (GDeflate) against uncompressed S3TC `.ctex` payloads (`1.76x-1.91x` on `main`). Benchmark was done on dsgd v1.2.0 (commit `d36b56a`, DirectStorage runtime `1.3.0`, `api_line=highlevel`). See [Benchmarks & Performance Analysis](docs/benchmarks.md) for full tables and methodology.

<a id="note-2"></a>
\*\* Full DirectStorage DMA and GPU GDeflate decompression require Windows 10/11 (x64) with Godot's D3D12 renderer. The same sources and `.dspkg`/`.dstex` assets also run cross-platform on desktop (Linux, macOS, and non-D3D12 Windows) via the `SoftwareFallback` backend (multi-threaded CPU decompression). Export-time texture codec is selected per export with `dsgd_extension/export_texture_compression` (Keep Source, Recompress to GDeflate, Recompress to Zstd, Uncompressed), defaulting to Keep Source on Windows and Recompress to Zstd on Linux/macOS. Zstd is the fastest CPU-decoding option on non-DirectStorage targets; DirectStorage 1.4 adds a GPU Zstd queue path (`dsgd_extension/enable_zstd_gpu_queues`, `dsgd_extension/use_gpu_zstd_decompression` default on for GPU-capable tiers; tier 3 uses GPU by default while tier 2 takes the DirectStorage CPU-worker path unless `dsgd_extension/codec_route_zstd` is `gpu`), with DirectStorage 1.3 and the CPU loader decoding Zstd in software.

<a id="note-3"></a>
\*\*\* Drop-in `ResourceLoader.load()` alone primarily delivers the exported footprint reduction (for VRAM-compressed textures) and storage-bandwidth relief; cold-boot and level-load speedups require batched prewarming (`DSGD.request_load()`, `DSGD.load_and_mount_async()`, `DSGD.prewarm()`, or `DSPreloader`) rather than per-texture synchronous `load()` calls. See [Which API Should I Use?](docs/dsgd-facade-guide.md#which-api-should-i-use).
