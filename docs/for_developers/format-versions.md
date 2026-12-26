# Binary Format Version History (`.dstex` & `.dspkg`)

This reference documents the container versions, header layouts, capability bits, and current writer defaults for `.dstex` texture files and `.dspkg` archives.

Source definitions:
- [`src/formats/ds_format_common.h`](../../src/formats/ds_format_common.h)
- [`src/formats/dstex_format.h`](../../src/formats/dstex_format.h) / [`src/formats/dstex_format.cpp`](../../src/formats/dstex_format.cpp)
- [`src/formats/dspkg_format.h`](../../src/formats/dspkg_format.h) / [`src/formats/dspkg_format.cpp`](../../src/formats/dspkg_format.cpp)

---

## 1. `.dstex` Texture Container (`DTEX`, `0x58455444`)

### Current Default

`DSTex::write_to_file()` writes **v2** by default and automatically promotes to **v3** when any of these apply:
- Logical dimensions differ from storage dimensions (`p_logical_width != p_width` or `p_logical_height != p_height`, e.g., non-multiple-of-4 sources) or `p_depth_or_layers > 0`.
- Uncompressed or Zstd storage (`DSCompressionFormat::NONE` or `DSCompressionFormat::ZSTD`), either when `compression/disk_compression` is `None` (`p_compression_level <= 0`), when Zstd is selected, or automatically when GDeflate fails to shrink the footprint (`total_compressed_size >= footprint_size`), because v2 has no codec field. Zstd falls back to `NONE` when any frame does not shrink its slice; `write_to_file()` also falls back to `NONE` in builds without the Zstd encoder (template_release).
- Any mip is split into multiple chunks (`any_chunked`, which happens when a mip exceeds `compression/chunk_size_kb`, default `8192` KiB). Import-time and export-time Zstd emit one independent frame per row-aligned chunk of about `256 KiB` (block formats keep four-row boundaries) regardless of `chunk_size_kb`, stored with the same v3 chunk table and `DSTEX_CAP_CHUNKED` bit; `.dspkg` Zstd repacking re-chunks to that same geometry.
- `DSTex::write_layered_to_file()` or `write_to_file(..., depth_or_layers > 1)` writes a layered 2D_ARRAY container with `DSTEX_CAP_LAYERED`; its mip table has `mip_count * depth_or_layers` entries in D3D12 subresource order (`layer * mip_count + mip`). Standard 2D files never set the bit and stay byte-identical.

Because `ds_importer.gd` defaults to `compression/chunk_size_kb = 8192`, textures whose largest mip is `<= 8 MiB` and whose dimensions are multiples of 4 with GDeflate compression emit **v2**; larger, uncompressed, or non-multiple-of-4 textures emit **v3**.

### Version History

| Version | Header Size | Mip Table Entry | Key Changes |
| :--- | :--- | :--- | :--- |
| **v1** | 48 B (`DSTexHeader`) | 12 B (`DSTexMipEntry`: `offset`, `size`) | Legacy single-stream compressed blob. No D3D12 row-pitch or 512-byte placement alignment; falls back to CPU `ImageTexture` at load time. |
| **v2** | 48 B (`DSTexHeader`) | 24 B (`DSTexMipEntryV2`) | Added D3D12-aligned per-mip footprints (`compressed_size`, `uncompressed_size`, 256-byte `row_pitch`, 512-byte mip placement alignment) for direct-to-VRAM GPU decompression. `header.reserved` and `mip_entry.reserved` must be `0`. |
| **v3** | 64 B (`DSTexHeaderV3` = `DSTexHeader` + 16 B `DSTexHeaderV3Ext`) | 24 B (`DSTexMipEntryV2` with `chunk_count`) | Added `DSTexHeaderV3Ext` (`logical_width`, `logical_height`, `depth_or_layers`), capability word in `header.reserved` (bits 0–7: `DSCompressionFormat`, bits 8–15: `DSGaclTransform`, bit 16: `DSTEX_CAP_CHUNKED`, bit 17: `DSTEX_CAP_LAYERED`), `NONE` uncompressed slices, optional 16-byte `DSChunkEntry` chunk tables when `chunk_count > 1`, and layered 2D_ARRAY subresource tables. |

### Defensive Limits (`dstex_format.h`)

- `DSTEX_MAX_MIP_COUNT`: `16`
- `DSTEX_MAX_DIMENSION`: `16384`
- `DSTEX_MAX_TOTAL_BYTES`: `512 MiB`
- `DSTEX_MAX_CHUNKS_PER_MIP`: `4096`
- `DSTEX_MAX_ARRAY_LAYERS`: `2048`
- `DSTEX_MAX_SUBRESOURCES`: `4096` (`16` mips x `256` layers; also the maximum layered mip-table length)

---

## 2. `.dspkg` Archive Container (`DPKG`, `0x474B5044`)

### Current Default

`DSPkg::finalize()` writes **v4** by default and automatically promotes to **v5** when any entry in the archive requires a v5 feature (`write_v5`):
- Shared alias payloads (`has_shared_payload`, e.g., dual-key `res://` + `.godot/imported/*.dstex` entries sharing one payload).
- Any entry with chunked mips (`out_chunked`).
- Any entry with a non-zero NPOT logical-size TLV (`DS_TLV_TAG_TEXTURE_LOGICAL`).
- Any entry whose output compression format is not `DSCompressionFormat::GDEFLATE` (e.g., `NONE` or `ZSTD`).
- Any layered texture entry (`depth_or_layers > 1`), which promotes the archive to v5, sets `DSPKG_CAP_LAYERED_TEXTURE`, and emits `DS_TLV_TAG_TEXTURE_LAYERED`.
- Prebuilt scene-dependency index (`DSPkg::set_scene_dependencies()`), which writes a v5 header extension table (`DSPKG_FLAG_EXTENSION_TABLE | DSPKG_CAP_SCENE_DEPS` and `DS_TLV_TAG_SCENE_DEPS = 0x0007`).
- Reserved legacy tag `DS_TLV_TAG_PREWARM_SEQUENCE = 0x0008`: formerly written by experimental builds for per-scene prewarm sequences, now never emitted and skipped on read as an unknown header TLV tag (no capability bit).

Because `ds_export_plugin.gd` registers dual-key aliases (`res://...` and `res://.godot/imported/...`) sharing payload offsets, standard Godot exports emit **v5** archives; single-key archives without chunking, `NONE` codecs, or NPOT TLVs stay **v4** byte-identical.

### Version History

| Version | Constant | Header Size | Fixed TOC Entry Size | Key Changes |
| :--- | :--- | :--- | :--- | :--- |
| **v1** | `DSPKG_VERSION_LEGACY` | 28 B | 50 B | Initial archive format. `flags` must be `0`. |
| **v2** | `DSPKG_VERSION_GPU_METADATA` | 28 B | 50 B | Added `DSPKG_FLAG_GPU_MIP_METADATA` (`1 << 0`) and per-entry GPU mip tables (`DSPkgMipEntry`). |
| **v3** | `DSPKG_VERSION_ENTRY_FLAGS` | 28 B | 54 B | Added per-entry 32-bit `flags` field (`DSPKG_ENTRY_FIELDS_SIZE_V3 = 44` + 10 B prefix). |
| **v4** | `DSPKG_VERSION_V4` | 64 B (`DSPkgHeader`) | 54 B | Added `archive_fingerprint` (64-bit pairing id), `compression_codec`, `archive_salt` (16 B), `min_reader_version`, `key_id`, `DSPKG_FLAG_GDEFLATE_VALIDATED` (`1 << 3`, pack-time writer metadata set by default and cleared if any GDeflate stream header fails pack-time validation; readers do not trust this bit and validate streams at runtime), and AEAD TOC encryption (`DSPKG_FLAG_ENCRYPTED_TOC`, XChaCha20-Poly1305 + BLAKE2b). |
| **v5** | `DSPKG_VERSION_V5` | 96 B (`DSPkgHeaderV5`) | 66 B | Added `header_size`, `toc_entry_size`, `capabilities` bitmask, `extension_offset`/`extension_size`, `DSPKG_FLAG_EXTENSION_TABLE`, `DSPKG_FLAG_GDEFLATE_VALIDATED` (`1 << 3`), `DSPKG_FLAG_ZSTD_VALIDATED` (`1 << 4`, v5-only; pack-time writer metadata set by default and cleared if any Zstd frame fails pack-time validation; readers do not trust this bit and validate frames at runtime, because plaintext headers are unauthenticated and even an encrypted TOC MAC does not cover plaintext payload bytes; the v4 reader mask rejects it), per-entry `entry_kind` / `compression_format` / `gacl_transform` / `descriptor_flags`, TLV metadata (`DS_TLV_TAG_TEXTURE_LOGICAL`, `DS_TLV_TAG_TEXTURE_LAYERED`, `DS_TLV_TAG_SCENE_DEPS`, etc.), 16-byte `DSChunkEntry` chunk tables (`chunk_count > 1`), layered subresource tables, and `64 MiB` TOC limit (`DSPKG_MAX_TOC_SIZE_V5`, up from `16 MiB`). |

### v5 Capability Bits (`ds_format_common.h`)

Every v5 capability bit is a required feature (an older reader that does not recognize a set bit fails closed):
- `DSPKG_CAP_ZSTD` (`1 << 0`)
- `DSPKG_CAP_GACL` (`1 << 1`)
- `DSPKG_CAP_CHUNKED` (`1 << 2`)
- `DSPKG_CAP_CONTENT_HASH` (`1 << 3`)
- `DSPKG_CAP_MESH` (`1 << 4`)
- `DSPKG_CAP_CRYPTO_V2` (`1 << 5`)
- `DSPKG_CAP_MULTI_ARCHIVE` (`1 << 6`)
- `DSPKG_CAP_SHARED_PAYLOAD` (`1 << 7`)
- `DSPKG_CAP_LAYERED_TEXTURE` (`1 << 8`) - required by `DS_TLV_TAG_TEXTURE_LAYERED`; a v5 TEXTURE entry then stores `mip_count * depth_or_layers` subresource records.
- `DSPKG_CAP_SCENE_DEPS` (`1 << 9`) - required by `DS_TLV_TAG_SCENE_DEPS` (`0x0007`), storing the prebuilt O(1) scene-dependency index in the v5 header extension table.

Inspect an archive's header fields, flags, and capability bits at runtime with `DSPkg.get_archive_info()`.

### Layered texture layout

A layered v3 `.dstex` sets `DSTEX_CAP_LAYERED` and an explicitly supplied `v3_ext.depth_or_layers >= 1`. A one-slice 2D_ARRAY is valid in the container and is how a single-page LightmapGI bake is stored; readers still reject `depth_or_layers > 1` without the capability bit. `header.mip_count` is the mip count **per layer**; the table immediately after the 64-byte v3 header contains `mip_count * depth_or_layers` `DSTexMipEntryV2` records ordered `subresource = layer * mip_count + mip` (D3D12 subresource order). Every layer shares the per-level dimensions, `uncompressed_size` and `row_pitch`; each `(layer, mip)` carries its own offset, `compressed_size` and `chunk_count` (plus a `DSChunkEntry` table when `chunk_count > 1`). Note that Godot's `TextureLayeredRD` wrapper refuses a 2D_ARRAY with one layer, so one-slice payloads are loaded on the CPU path even though the container itself is valid.

A layered v5 `.dspkg` entry sets `DSPKG_CAP_LAYERED_TEXTURE` and carries the 8-byte `DS_TLV_TAG_TEXTURE_LAYERED` (`texture_type`: `0` = 2D, `1` = 2D_ARRAY; `depth_or_layers`). Its TOC `mip_count` field is the **per-layer mip count**, matching DSTex v3; `get_entry_info()` also reports `subresource_count = mip_count * depth_or_layers`, and the mip table has that many records. A layered TLV must declare `texture_type == 2D_ARRAY`, and must not appear on a non-TEXTURE entry. Standard 2D entries omit the TLV and the capability bit, and keep the v4 layout byte-identical.
