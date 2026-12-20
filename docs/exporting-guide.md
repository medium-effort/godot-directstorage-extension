# Exporting Your Project

This guide covers standard project exports with `dsgd`: how `.dstex` textures are packaged into `textures.dspkg`, what ships in the export directory across Windows, Linux, and macOS, when to adjust export defaults, and how to run a quick sanity check.

- For the full option-by-option table of `dsgd_extension/*` export toggles, see the [Addon Reference](../project/addons/directstorage_accelerator/README.md#export-preset-options).
- For encrypted archives (PCK + TOC encryption with custom keyed Godot templates), see the [Encryption Guide](encryption-guide.md).
- For automated/CI boot verification and pack scanning, see [Verifying an Exported Build](verifying-an-exported-build.md).

---

## Before You Export

Make sure the following are in place before exporting:

1. **Plugin enabled (`DSRuntime` autoload):** Keep the **dsgd - Unofficial DirectStorage binding** plugin enabled in **Project Settings > Plugins** so the `DSRuntime` autoload remains registered in `project.godot`. Exported builds depend on `DSRuntime` to locate and open `textures.dspkg` at startup and drive asynchronous prewarm.
2. **DirectStorage runtime installed (Windows):** On Windows, install `dstorage.dll` and `dstoragecore.dll` via **Project > Tools > dsgd Tools... (DirectStorage) > Manage DirectStorage Runtime...** before exporting. These DLLs and their license texts are not bundled in the repository; the exporter copies them from `addons/directstorage_accelerator/bin/` into the export directory (see [Runtime DLL deployment](#runtime-dll-deployment)).
3. **Pack layout:** A standard separate `.pck` export works as before. **Binary Format > Embed PCK** is also supported on desktop: Godot merges the executable and pack into one binary, while `textures.dspkg` must still ship as a separate physical file beside the executable. Do not put the `.dspkg` inside `res://`; it would break the Win32 DirectStorage file handle and DMA path. Both plaintext and protected embedded packs are scanned on export when `verify_pack_on_export` is on, and the editor scan dialog accepts the executable directly.

---

## Standard Export Walkthrough

The `dsgd Extension` export plugin attaches automatically to **Windows Desktop**, **Linux**, and **macOS** presets:

1. Open **Project > Export...** and create or select your desktop preset.
2. Under **Resources > Export Mode**, use **Export all resources in the project** (`all_resources`), which is the primary end-to-end tested mode. Subset modes (`scenes`, `resources`, `exclude`, dedicated server) work by archiving only the textures Godot exports, producing a partial archive that you should verify yourself.
3. Under **Options**, review the `dsgd_extension/*` toggles if you need non-default behavior. The defaults work out of the box for standard builds; see the [Addon Reference](../project/addons/directstorage_accelerator/README.md#export-preset-options) for every option.
4. Click **Export Project...**.

During export, the exporter automatically:

- Builds `textures.dspkg` via a staging file (`textures.dspkg.tmp`) directly in the target export directory (not `user://`), removes any previous `textures.dspkg` up front so a failed export never leaves a stale archive behind, and renames the staging file on completion.
- Removes bundled `.dstex` payloads from the `.pck` while preserving `.import` remap metadata so `ResourceLoader.load()` continues to resolve logical texture paths.
- Skips archive creation and marks the build self-contained from the `.pck` if no `.dstex` textures are exported.
- Copies the native library and (on Windows) the DirectStorage runtime DLLs beside the executable, either through the `.gdextension` `[dependencies]` section or through the exporter's fallback (see [Runtime DLL deployment](#runtime-dll-deployment)), and writes the selected license files.

---

## What Ships in the Export Directory

### Windows (Release)

```text
<export-dir>/
  game.exe
  game.pck
  textures.dspkg
  dsgd_64.dll              (or dsgd_arm64.dll on ARM64; *.debug.dll for debug exports)
  dstorage.dll
  dstoragecore.dll
  dsgd_LICENSE.txt         (includes Microsoft DirectStorage notices when merge_license_files is on;
                            otherwise DIRECTSTORAGE_LICENSE.txt is written separately)
```

### Linux / macOS (Release)

```text
<export-dir>/
  game.x86_64              (or game.app on macOS)
  game.pck
  textures.dspkg
  libdsgd_64.so            (libdsgd_64.dylib on macOS; libdsgd_64.debug.* for debug exports)
  dsgd_LICENSE.txt
```

> [!IMPORTANT]
> **`game.pck` and `textures.dspkg` are a matched pair.** By default (`dsgd_extension/enforce_archive_pairing = true`), each export generates a fresh random 64-bit archive ID embedded in both `project.binary` and `textures.dspkg`. Always ship the executable, `.pck`, and `textures.dspkg` from the **same** export run; mixing files from different exports causes startup to fail with `archive_pairing_mismatch`.

### Runtime DLL deployment

`dstorage.dll` and `dstoragecore.dll` must sit flat next to the exported executable. Two mechanisms deliver them, and only one of them runs for a given install:

- **`[dependencies]` in `directstorage_accelerator.gdextension` (default).** Godot's built-in GDExtension exporter copies the entry for the exported platform and architecture into the export root. The exporter does nothing extra.
- **Exporter fallback (manifest without `[dependencies]`).** Some distribution channels require every dependency to be bundled while their terms do not allow Microsoft's redistributables to be bundled in the add-on itself, so that build of the manifest has no `[dependencies]` section. Godot then copies nothing, and the `dsgd Extension` export plugin copies the missing DLLs itself from `addons/directstorage_accelerator/bin/<arch>/` (`x64` or `arm64`).

The fallback runs at the end of every Windows executable export and copies only files that are not already in the export directory. It is skipped for ZIP exports, which contain their shared objects inside the archive and are not runnable on their own. It never touches a file Godot deployed, so a code-signed copy keeps its signature. It needs no configuration and has no project setting. To build that manifest variant for distribution, run `python3 tools/pack_addon.py --target asset-store`, which produces a ZIP without the dependency declarations or the runtime DLLs.

If a runtime DLL is missing from `addons/directstorage_accelerator/bin/<arch>/`, the export prints a warning, not an error: the build still runs and falls back to software decompression. Install the runtime through **Project > Tools > dsgd Tools... (DirectStorage) > Manage DirectStorage Runtime...** to ship the DirectStorage path. A copy that fails (for example because the target file is locked by a running build) is reported as an error in the export log and leaves that DLL absent.

For the license reminder and the export preset's runtime validation, the runtime counts as installed only when both `dstorage.dll` and `dstoragecore.dll` are present. They load as a pair, so a half install is treated as not installed rather than as a usable but incomplete runtime.

### Addon packaging tools: local snapshots vs. release packages

Two tools produce addon copies, and they serve different audiences:

- **`tools/build_addon_versions.py` (local integration snapshots).** Exports a self-contained addon copy to `build/addon_versions/<label>/` (git-ignored) for testing from a primary checkout, an existing worktree, or a git ref. It is a developer convenience, **not** a redistributable release artifact. The snapshot keeps any installed DirectStorage runtime DLLs under `bin/` and `bin/build_manifest.json` so it runs on a machine without re-running the runtime installer, and prints which runtime files it kept. It strips symbols (`*.pdb`, `*.ilk`, `*.exp`, `*.lib`), runtime installer bookkeeping (`.versions/`, `.runtime.json`, `.pending.json`, `.migration_backup/`, package metadata), and other non-runtime artifacts. Every exported `dsgd` library is checked for the `dspkg-key-id=none` tag and a keyed binary is refused; manifest provenance (`last_commit`, `source_id`, `last_built_at`, `binary_sources_clean`) is rewritten from the resolved commit instead of preserving stale manifest values.
  - `--install-dir <addon-folder>` optionally mirrors the finished snapshot into a target addon folder (for example `<game>/addons/directstorage_accelerator`) after export or a cache hit, replacing stale files in that folder. It refuses an existing non-empty folder that has no `plugin.cfg` to avoid overwriting a wrong directory, and `--dry-run` does not touch it.
  - `--only-debug` prints a warning: the `.gdextension` manifest still declares the release library (`dsgd_64.dll`), so that snapshot is editor-only and will not load in a game runtime. Use the default `both` target (or `--only-release` with a debug DLL) to exercise a game runtime.
  - `--only-release` passes `-SkipVerify` when `dsgd_64.debug.dll` is absent. A green release snapshot therefore does **not** prove GDScript validation ran.
- **`tools/pack_addon.py` (release packages).** Builds the redistributable ZIPs used by release CI: `dist/dsgd-<version>.zip` (`--target github`) and `dist/asset-store/dsgd-<version>-asset-store.zip` (`--target asset-store`). It packs only canonical binaries into `bin/`, rejects installer state, symbols, and forbidden paths, verifies every binary is keyless, and re-opens the finished zip to audit its layout and manifest. Use this tool, not a snapshot directory, for anything distributed to users or the Asset Store.
  - `--target asset-store` additionally strips the `[dependencies]` manifest section and `.gitignore` so the archive meets store bundling rules (see [Runtime DLL deployment](#runtime-dll-deployment)).
  - Release packaging tests are `python tools/test_pack_addon.py` (also run by release CI).

---

## Common Export Choices

Defaults are tuned for typical desktop releases. Adjust the following in **Project > Export... > \<Preset\> > Options** only when your target requires it:

- **Cross-platform compression (`dsgd_extension/export_texture_compression`, `dsgd_extension/texture_recompress_level`):** `export_texture_compression` defaults to `0` (Keep Source) on Windows and `2` (Recompress to Zstd) on Linux/macOS. Values are `0` Keep Source, `1` Recompress to GDeflate, `2` Recompress to Zstd, and `3` Uncompressed. `texture_recompress_level` (default `3`, range `1..19`; clamped to `12` when recompressing to GDeflate) controls the encoder effort. `Keep Source` preserves whatever `.dstex` payload the importer wrote (`textures.dspkg` is a container, not a second image compressor), and GDeflate/Zstd recompression is measured against uncompressed texture payloads (stock Lossless WebP/PNG `.ctex` is a separate baseline). Zstd is the fastest CPU-decoding option and is fully supported by `SoftwareFallback` and the CPU resource loader, while the Win32 DirectStorage GPU path currently only supports None/GDeflate (even with DirectStorage 1.4.0 installed), so Windows exports should use Keep Source or GDeflate. Explicitly uncompressed imports are never recompressed.
- **Steam & delta patching (`dsgd_extension/steampipe_1mb_alignment`):** Off by default. Enable it before shipping on Steam so payloads are bin-packed into 1 MiB chunks; editing one texture then only rewrites the chunks it occupies instead of shifting every payload behind it in `textures.dspkg`.
- **Disabling archive bundling (`dsgd_extension/bundle_textures_dspkg = false`):** Skips `textures.dspkg` completely and leaves `.dstex` files inside the `.pck`, loading them through CPU decompression at runtime. Useful for quick fallback/debugging builds or A/B comparisons.
- **Prewarm boot manifest (`prewarm_boot_manifest`):** Optional `res://*.json` manifest that supplies per-scene boot-prefix texture order for the archive's prewarm sequence record. Leave empty to use the local capture cache `res://.godot/dsgd/prewarm_boot.json`, or point it at a tracked copy for reproducible builds and CI. See [Runtime Texture Streaming, Prewarm & Caching](runtime-streaming-and-prewarm.md) for the capture workflow and the `prewarm_boot_source` / `prewarm_boot_set` controls.
- **License & attribution files (`include_dsgd_license_file`, `include_directstorage_license_file`, `merge_license_files`):** Enabled by default to satisfy MPL-2.0 Section 3.2(a) and Microsoft DirectStorage redistribution terms. The exporter removes and rewrites these files on every export so the directory always matches the active preset. If you disable them to display attributions in-game instead, include the MPL-2.0 license notice, the DSGD source URL (`https://github.com/medium-effort/godot-directstorage-extension`), the attributions from `THIRD_PARTY_NOTICES.txt`, and (on Windows) Microsoft's DirectStorage runtime `LICENSE.txt` and `NOTICES.txt`.

---

## Quick Sanity Check

Running the project from the Godot editor is **not** a substitute for testing an export: editor runs read loose `.dstex` files and skip fatal exported-archive checks.

1. Launch the exported executable normally and confirm textures load cleanly with no missing-archive dialog.
2. For a fast CLI check on a standard (unencrypted) build:

   ```powershell
   <export-dir>\game.exe --headless -- --dspkg-validate=unprotected
   ```

   Expect one line:

   ```text
   DSPKG_BOOT status=ok mode=unprotected entries=<n> key_id=none
   ```

For the complete sentinel grammar, `DSPKG_SCAN` pack scanner, failure codes, and CI setup, see [Verifying an Exported Build](verifying-an-exported-build.md). If you need encrypted PCKs and encrypted `.dspkg` tables of contents, see the [Encryption Guide](encryption-guide.md).

---

## Common Gotchas

- **Mixed `.pck` and `textures.dspkg` across exports:** Fails at boot with `archive_pairing_mismatch`. Redeploy both from one export. (Disabling `enforce_archive_pairing` sets archive ID `0` and is intended only for local tooling, not shipping.)
- **Missing `textures.dspkg` when the main scene directly references a `.dstex`:** Godot loads the main scene before autoloads (`DSRuntime`) execute. The build still fails closed (exits 1), but Godot aborts with a resource load error before `DSRuntime` can print `DSPKG_BOOT` or show its missing-files alert. Use a lightweight bootstrap/loading scene with no archived `.dstex` dependencies if you want that alert dialog to appear.
- **`.dspkg` files inside `res://`:** Never place a `.dspkg` inside your project folder expecting it to ship inside the `.pck`; the exporter always skips `.dspkg` paths so archives are never embedded inside the `.pck` (which breaks DirectStorage DMA).
- **Stale Windows runtime license warning in Export dialog:** If `include_directstorage_license_file` warns that runtime license texts are missing, reinstall the runtime through **Project > Tools > dsgd Tools... (DirectStorage) > Manage DirectStorage Runtime...**.

---

## Related Documents

- [Addon Reference (Export Preset Options)](../project/addons/directstorage_accelerator/README.md#export-preset-options) - Full table of `dsgd_extension/*` export options and Encryption tab outcomes
- [Encryption Guide](encryption-guide.md) - Shipping a protected build with encrypted `.pck` and `.dspkg` TOC encryption
- [Verifying an Exported Build](verifying-an-exported-build.md) - `DSPKG_BOOT` sentinel reference, `DSPKG_SCAN` pack scanner, and CI gates
- [Texture Import & Compression](import-and-compression.md) - `.dstex` import presets, GDeflate levels, and chunked payloads
- [Export & Archive Behaviour](for_developers/export-and-archive-behaviour.md) - Developer reference for exporter hooks, policy matrix, and runtime contract
