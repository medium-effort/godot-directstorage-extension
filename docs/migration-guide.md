# Migration guide: converting project textures to DirectStorage

This guide covers batch-converting existing Godot project textures to the **DirectStorage Texture** (`.dstex`) importer using the **Migrate textures to DirectStorage...** editor dialog, and rolling back with the built-in ZIP backup if needed.

---

## Before you start

Make sure the following are in place before migrating:

1. **Addon and runtime ready**: The `dsgd` plugin is enabled and (on Windows) the DirectStorage runtime DLLs are installed - see [Installation & Quick Start](../README.md#installation--quick-start) if you haven't set those up yet.
2. **Editor filesystem idle**: Wait until Godot's `EditorFileSystem` is not actively scanning or importing before starting a migration or restore.
3. **Project backed up**: The migration tool creates a ZIP backup of `.import` sidecars automatically, but committing or backing up your project in version control is still recommended.

> [!NOTE]
> The backup and restore features use Godot's `ZIPPacker` and `ZIPReader` classes. If you use a custom Godot build compiled with `module_zip_enabled=no`, ZIP backup creation and restore will be unavailable.

---

## Opening the migration tool

In the Godot editor menu, open:

**Project > Tools > dsgd Tools... (DirectStorage) > Migrate textures to DirectStorage...**

When the dialog opens, it automatically scans `res://` for supported source images (`.png`, `.jpg`, `.jpeg`, `.webp`, `.tga`, `.dds`, `.exr`).

For `.exr` LightmapGI atlases (or existing `.ctexarray` sidecars), the scanner detects layered lightmap textures and migrates them to the **DirectStorage Texture2DArray** (`directstorage_texture_2d_array`) importer while preserving their slice grid and resource UID.

For `.dds` files, the scanner checks the DDS header and pixel format up front:
- **Compatible 2D `.dds` files** (uncompressed RGBA/RGB/RG/R or S3TC/BPTC block-compressed) are marked **Adopt** and migrate cleanly (using DDS passthrough when compressed).
- **Incompatible `.dds` files** (cubemaps, volume/3D textures, DX10 texture arrays, or unsupported formats) are marked **Skipped** so they stay on Godot's built-in `DDS` importer instead of failing import.

The scanner skips:
- Hidden or internal directories (`.godot`, `.git`, `.migration_backup`, `.dsgd_migration_backup`, and any folder starting with `.`)
- `addons/directstorage_accelerator`
- Any directory containing a `.gdignore` file

---

## Selection presets, medium Lossless, footprint sizes, and details

The dialog estimates each texture's uncompressed GPU footprint (shown in the **Size** column) and uses one **Selection preset** dropdown for checkbox defaults. Medium Godot Lossless textures stay skipped by default; explicit per-row **Action** overrides handle curated promotion.

### Selection preset

The **Selection preset** dropdown only controls which eligible rows are auto-checked by size threshold. It never changes importer parameters.

- **Drop-in load() (No Code Changes)** *(default)*: Auto-checks only large textures (`>= 16 MiB`). Keeps small/medium textures on `.ctex` so plain `ResourceLoader.load()` does not hit per-texture synchronous DirectStorage overhead.
- **Scene Prewarm (DSPreloader)**: Auto-checks textures `>= 512 KiB` for batch prewarming via `DSPreloader`, leaving tiny UI/icon sprites on `.ctex`.
- **All Eligible**: Auto-checks every eligible texture. Best when prioritizing GDeflate disk compression and packing all textures into `textures.dspkg` with `DSPreloader`.

### Medium Lossless (< 16 MiB)

Medium Godot Lossless textures (`compress/mode=0`, estimated footprint from 512 KiB up to 16 MiB) stay **Skip (Keep Texture2D)** under all three presets, including **All Eligible**.

- Large Lossless textures (`>= 16 MiB`) still map automatically to **Migrate - VRAM Uncompressed** (`compression/mode=1`, `compression/high_quality=false`). Use the per-row **Action** override if a large Lossless texture should instead be compressed or skipped.
- The per-row **Action** override remains the escape hatch for migrating a medium or small Lossless texture or choosing a different action: **Migrate - VRAM Compressed**, **Migrate - VRAM Uncompressed**, **Migrate - Normal Map**, or **Skip (Keep Texture2D)**.
- **Package-size and VRAM caveat:** Stock Godot Lossless `.ctex` uses WebP lossless or PNG, whereas **Migrate - VRAM Uncompressed** stores raw pixels plus GDeflate (`textures.dspkg` is a container, not a second image compressor). Migrating Lossless textures to **VRAM Uncompressed** can increase both `textures.dspkg` / net export size and resident VRAM compared with stock `.ctex`; use it selectively when exact pixels plus the DirectStorage GPU prewarm path are required and VRAM/package headroom exists. See [Benchmarks](benchmarks.md#7-scope-lossless-migration-caveat--benchmarking-your-game) for dataset scope and lossless tradeoffs.

### Lossy conversion warning (explicit per-row overrides)

Mapping a Lossless texture to **Migrate - VRAM Compressed** maps it to lossy DirectStorage VRAM Compressed (`compression/mode=0`), selecting S3TC BC1 for opaque images and BC3/BC5 variants when alpha or normal-map options require them. It is not a safe blanket conversion for every asset type:

- **Normal maps:** a source sidecar with `compress/normal_map=0` (Godot's **Detect** default) maps through generic BC1, which can severely corrupt shading. If the filename suggests a normal map (`normal`, `normals`, `normalmap`, `nrm` tokens), the Details panel marks it with a yellow **Possible normal map** warning. Switch that row's **Action** to **Migrate - Normal Map** (BC5/RGTC_RG), **Migrate - VRAM Uncompressed**, or **Skip (Keep Texture2D)**. Filename matching is advisory only; verify actual normal maps in the project.
- **Smooth gradients and fine detail:** S3TC can introduce visible banding, mottling, and softness even at moderate PSNR. Keep hero/close-up assets on **Migrate - VRAM Uncompressed** or **Skip**, or test a high-quality/BC7 option before broad conversion.
- **Alpha sprites:** BC3 alpha can soften edges or lose very low alpha values; check visible-pixel and alpha behavior, not only whole-image metrics averaged over transparent pixels.

The dialog reinforces this warning in three places:

1. Each row that maps a Lossless source to lossy VRAM Compressed shows a yellow **Quality risk** warning in the Details panel; possible Detect normal maps get a yellow **Possible normal map** warning.
2. The coverage summary includes a `Lossy S3TC: review normal maps/gradients/alpha sprites` note when selected entries include a Lossless-to-lossy override.
3. Clicking **Migrate Selected** while lossy-mapped Lossless rows are selected opens a confirmation showing the selected count/bytes, estimated VRAM saving versus VRAM Uncompressed, and the count/bytes of filename-identified possible normal maps. Confirming proceeds; cancelling leaves the project untouched.

Representative validation measurements (observed examples, not universal thresholds):

- High-detail normal map under default Detect/BC1: RGB PSNR `21.7 dB`, mean angular error `12.4 deg`, p95 `30.6 deg`, `50.5%` of pixels over `10 deg`; switching to **Migrate - Normal Map** (BC5) reduced mean angular error to `2.47 deg` with `0.42%` over `10 deg`.
- Fine-detail albedo under BC1: PSNR `33.0 dB`, `18.3%` of pixels over channel error 8, visible 1:1 softening of fine grain.
- Smooth gradient albedo under BC1: PSNR `35.7 dB`, SSIM `0.866`, visible banding/mottling and about `+12%` luma noise.
- Alpha sprite under BC3: full RGBA PSNR `40.9 dB` was misleading because most pixels were transparent; visible-pixel RGB PSNR was `23.1 dB`, with about `6.5%` of visible pixels losing alpha and edge halos.

The dialog does not compute PSNR/SSIM live for every row. An on-demand, asynchronous per-row quality and size preview is planned as a future follow-up.

Every eligible texture remains manually toggleable regardless of the active preset. Selecting or hovering a row updates the **Details** side panel with its recommendation, action, current format, warnings, path, and UID. See the [Minimum Integration Guide](minimum-improvement-guide.md) for how to switch scene loads to `DSPreloader` before using **Scene Prewarm**.

---

## Understanding scan statuses and filters

Use the search bar (`Filter textures by path or name...`) and the status dropdown (`All Assets`, `Eligible Only`, `Adopt Only`, `Upgrade Only`, `Up to Date Only`, `Skipped Only`) to narrow down large projects.

| Status | Meaning | Eligible? |
| :--- | :--- | :---: |
| **Adopt** | Uses Godot's default texture importer with a compatible `compress/mode` (`2` VRAM Compressed S3TC, `3` VRAM Uncompressed, `5` BPTC/BC7), or a `0` Lossless texture promoted by the large-size rule (`>= 16 MiB`). | Yes |
| **Upgrade** | Already uses `directstorage_texture`, but at an older `importer_version`. Rewrites changed/legacy keys in place while preserving existing `[params]` (`gdeflate_level`, `as_image_texture`, `mipmaps/*`, `process/*`). | Yes |
| **Repair** | Uses the current `directstorage_texture` version, but one or more destination `.dstex` artifacts are missing or unreadable. | Yes |
| **Up to date** | Already on the current `directstorage_texture` version with a valid `.dstex` artifact. | No |
| **Skipped** | Missing or unreadable `.import` sidecar, medium `Lossless` (`< 16 MiB`) kept on `.ctex` by default (override via **Action**), `.exr` 2D sources, incompatible DDS containers, or incompatible `compress/mode` (`1` Lossy, `4` Basis Universal). | No (unless overridden in the Action column) |

---

## Parameter mapping and per-texture actions

When scanning non-DirectStorage `.import` files, the tool maps Godot's default import parameters automatically:

| Godot `compress/mode` | Default mapped action | Resulting DirectStorage settings |
| :--- | :--- | :--- |
| `2` (VRAM Compressed / S3TC) | **Migrate - VRAM Compressed** | `compression/mode=0` (preserves `high_quality`) |
| `3` (VRAM Uncompressed) | **Migrate - VRAM Uncompressed** | `compression/mode=1`, `compression/high_quality=false` |
| `5` (VRAM Compressed / BPTC) | **Migrate - VRAM Compressed** | `compression/mode=0`, `compression/high_quality=true` (BC7) |
| `0` (Lossless, `>= 16 MiB`) | **Migrate - VRAM Uncompressed** | `compression/mode=1`, `compression/high_quality=false` (preserves exact pixels with GDeflate on disk) |
| `0` (Lossless, 512 KiB to `< 16 MiB`) | **Skip (Keep Texture2D)** | Left on `.ctex` by default; override via **Action** (VRAM Compressed, VRAM Uncompressed, or Normal Map) |
| `0` (Lossless, `< 512 KiB`) | **Skip (Keep Texture2D)** | Left on `.ctex` by default; override via **Action** if batch-prewarmed |
| `1` (Lossy), `4` (Basis Universal) | **Skip (Keep Texture2D)** | Left on Godot's default importer |

You can override any row's action before migrating by clicking its **Action** column cell:

- **Skip (Keep Texture2D)** - leaves the texture on Godot's default importer.
- **Migrate - VRAM Compressed** - S3TC/BPTC block-compressed `.dstex`.
- **Migrate - VRAM Uncompressed** - uncompressed pixel data with lossless GDeflate on disk.
- **Migrate - Normal Map** - linear color space (`compression/color_space=0`), `compress/normal_map=1`, `compress/channel_pack=1`. This action keeps the row's current destination compression target (`compression/mode` and `compression/high_quality`) where one is already set, such as after choosing VRAM Compressed or VRAM Uncompressed on that row.

> [!IMPORTANT]
> Godot's built-in `Texture2D` importer defaults `compress/normal_map` to `0` (**Detect**), whereas `directstorage_texture` only supports `0` (**Disabled**) and `1` (**Enabled**). For **Detect** rows, the migration scanner auto-detects likely normal maps using material and `.gltf`/`.glb` `normal_texture` references, filename tokens (`normal`, `normals`, `normalmap`, `nrm`, `nrml`), pixel statistics, and sibling albedo checks. Confirmed and likely matches are mapped to **Migrate - Normal Map** with review markers and an explicit confirmation prompt before migration; uncertain or name-only matches are flagged for manual review. Always verify normal maps and adjust a row's **Action** cell if needed.

**Default GDeflate level:** Newly adopted migration sidecars write `compression/gdeflate_level=3` (shared with the importer default). **Upgrade** and **Repair** preserve each sidecar's existing `gdeflate_level`. Changing this level affects import time and disk size, not per-byte runtime decode cost.

---

## Running the migration

1. Select the textures or folders you want to convert (or use **Select All Eligible** / **Deselect All**).
2. Keep **Automatically delete replaced `.ctex` cache files** enabled (default) if you want the tool to remove superseded `.ctex` and `.md5` files from `res://.godot/imported/` after verification. Live `.dstex` files are never deleted by cleanup.
3. Click **Migrate Selected (\<N\>)**.

The tool executes five steps:

1. **ZIP Backup**: Packs the original `.import` files and a `manifest.json` (recording UIDs and SHA-256 hashes) into `res://.dsgd_migration_backup/backup_YYYYMMDD_HHMMSS.zip` (with a `.gdignore` file so Godot does not import the folder).
2. **Rewrite `.import` sidecars**: Atomically updates each selected `.import` file while preserving its exact `uid` so scenes, materials, and scripts stay intact.
3. **Batch Reimport**: Uncaches live `CompressedTexture2D` instances and reimports textures in batches of 50 through `EditorFileSystem.reimport_files()`.
4. **Verify**: Confirms each `.import` points to `directstorage_texture` at the current `importer_version`, its `uid` is unchanged, and every destination `.dstex` file exists with a valid `DTEX` header.
5. **Cleanup (if enabled)**: Deletes superseded `.ctex` and `.md5` cache files for verified entries only.

When finished, the tree rescans automatically so you can confirm every migrated asset shows **Up to date**.

---

## Coverage report

The dialog shows a compact coverage line below the status row and updates it whenever the scan, preset, or checkbox selection changes. After migration starts, the log also receives the expanded report for the selected set:

- **Totals**: discovered textures, total estimated bytes, migrated count/bytes/ratio, already-DirectStorage count/bytes, and skipped/unselected count/bytes. The coverage line and log do not display the internal lossless policy name; the coverage report dictionary still carries it for headless automation.
- **Skipped by reason**: grouped by readable labels in the expanded log such as "Lossless kept on .ctex", "Eligible, not selected", "Skipped by user", "Missing .import file", "Unreadable .import file", "Unsupported compression mode", "Unsupported DDS", "Unsupported source", and "Unknown". The coverage report dictionary keeps the stable internal category keys for headless automation.
- **Largest skipped entries**: bounded to the top 10 by estimated footprint, with source path, size, category, and human-readable reason.
- **Embedded `.gltf`/`.glb` containers**: only containers that actually carry embedded images are listed, with a count, file paths, embedded-image count, and `normalTexture` reference count when metadata is available. Textures embedded in those containers are outside this tool's scope and are not treated as migration failures.
- **Lossless VRAM after migration**: an estimate of the selected lossless textures' total VRAM after migration, not a before/after change. VRAM Uncompressed uses the full estimated footprint; VRAM Compressed uses 1/8 for S3TC output or 1/4 when `compression/high_quality=true`. The coverage line and log show this estimate and the all-compressed comparison only when at least one selected lossless row targets uncompressed or high-quality output; compressed-only selections omit it. A warning is shown when the estimate reaches 256 MiB, with the reminder to test a subset on a 4 GB card or use per-row **Migrate - VRAM Compressed** / **Skip**.

Automation callers can resolve a scan plan with `DSMigrationCore.resolve_plan_for_policy(plan, lossless_policy)` and pass explicit overrides through its options (`explicit_sources`, `force`, `lossless_target`) without editing `.import` sidecars by hand. `apply_migration(entries, full_plan, lossless_policy)` attaches the same `coverage` dictionary to its result, `discover_embedded_texture_containers()` returns `.gltf`/`.glb` paths that contain embedded images using the scanner's skip rules, and `inspect_embedded_texture_containers()` returns the same containers with embedded-image and embedded `normalTexture` counts. These policy helpers remain available for headless automation and future preview work even though the normal dialog no longer exposes a lossless policy dropdown.

---

## Rolling back (Restore from Backup)

To revert a migration:

1. Click **Restore from Backup...** in the migration dialog.
   - If backups exist in `res://.dsgd_migration_backup/` (or the legacy `res://addons/directstorage_accelerator/.migration_backup/` location), the tool selects the newest `backup_*.zip` automatically.
   - If none are found there, a file dialog opens so you can pick a backup ZIP manually.
2. Confirm the restore prompt. For each entry in `manifest.json`:
   - The tool checks that the source image still exists and matches its recorded SHA-256 hash (modified or missing sources are skipped rather than overwritten blindly).
   - Original `.import` files are restored atomically, and the migrated `.dstex` (and matching `.md5`) files are removed from `res://.godot/imported/`.
3. **Restart the editor** when prompted. Godot's startup scan cleanly reimports the restored `.import` sidecars. (If you choose **Reimport without restarting**, the tool triggers an in-session reimport instead.)

---

## Related documents

- [Minimum Integration Guide](minimum-improvement-guide.md) - Switching scene loads to `DSPreloader` and choosing the right selection preset
- [Repository README](../README.md) - Overview, quick start, and documentation index
- [Addon Reference](../project/addons/directstorage_accelerator/README.md) - Full list of `.dstex` import options, `dsgd_extension/*` Project Settings, and export preset options
- [Verifying an Exported Build](verifying-an-exported-build.md) - Checking exported `.dspkg` archives and runtime DLLs
