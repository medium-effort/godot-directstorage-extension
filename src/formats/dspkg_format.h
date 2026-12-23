// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DSPKG_FORMAT_H
#define DSPKG_FORMAT_H

#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/templates/hash_map.hpp>
#include <godot_cpp/templates/vector.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include "ds_format_common.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace godot {

constexpr uint16_t DSPKG_VERSION_LEGACY = 1;
constexpr uint16_t DSPKG_VERSION_GPU_METADATA = 2;
constexpr uint16_t DSPKG_VERSION_ENTRY_FLAGS = 3;
constexpr uint16_t DSPKG_VERSION_V4 = 4;
constexpr uint16_t DSPKG_VERSION_V5 = 5;

constexpr uint16_t DSPKG_FLAG_GPU_MIP_METADATA = (1 << 0);
constexpr uint16_t DSPKG_FLAG_ENCRYPTED_TOC = (1 << 1);
constexpr uint16_t DSPKG_FLAG_EXTENSION_TABLE = (1 << 2);
constexpr uint16_t DSPKG_FLAG_GDEFLATE_VALIDATED = (1 << 3);
// v5 only: every Zstd frame was validated at pack time. The v4 reader mask
// rejects this bit, so a v4 header carrying it fails closed at open().
constexpr uint16_t DSPKG_FLAG_ZSTD_VALIDATED = (1 << 4);

constexpr uint64_t DSPKG_ENTRY_PREFIX_SIZE = 10;
constexpr uint64_t DSPKG_ENTRY_FIELDS_SIZE_LEGACY = 40;
constexpr uint64_t DSPKG_ENTRY_FIELDS_SIZE_V3 = 44;
constexpr uint64_t DSPKG_ENTRY_FIELDS_SIZE_V5 = 56;
constexpr uint64_t DSPKG_FIXED_ENTRY_SIZE_LEGACY = 50;
constexpr uint64_t DSPKG_FIXED_ENTRY_SIZE_V3 = 54;
constexpr uint64_t DSPKG_FIXED_ENTRY_SIZE_V5 = 66;

constexpr uint64_t DSPKG_MAX_TOC_SIZE = 16ULL * 1024ULL * 1024ULL;
constexpr uint64_t DSPKG_MAX_TOC_SIZE_V5 = 64ULL * 1024ULL * 1024ULL;
constexpr uint64_t DSPKG_MAX_ENTRY_METADATA = 64ULL * 1024ULL;
constexpr uint64_t DSPKG_MAX_ENTRY_EXTENSIONS = 64ULL * 1024ULL;
constexpr uint32_t DSPKG_MAX_CHUNKS_PER_MIP = 4096;
constexpr uint64_t DSPKG_HEADER_SIZE_LEGACY = 28;
constexpr uint64_t DSPKG_HEADER_SIZE_V4 = 64;
constexpr uint64_t DSPKG_HEADER_SIZE_V5 = 96;
constexpr uint64_t DSPKG_ENCRYPTION_MAC_SIZE = 16;
constexpr uint64_t DSPKG_ENCRYPTION_SALT_SIZE = 16;
constexpr uint64_t DSPKG_ENCRYPTION_NONCE_SIZE = 24;

#pragma pack(push, 1)
struct DSPkgHeader {
	uint32_t magic;
	uint16_t version;
	uint16_t flags;
	uint32_t entry_count;
	uint64_t data_offset;
	uint64_t archive_fingerprint; // archive id, compared as a full 64-bit value
	uint32_t compression_codec;
	uint8_t archive_salt[16];
	uint32_t min_reader_version;
	uint64_t key_id;
	uint8_t reserved[4];
};
#pragma pack(pop)

static_assert(sizeof(DSPkgHeader) == 64, "DSPkgHeader v4 must be exactly 64 bytes");
static_assert(offsetof(DSPkgHeader, compression_codec) == 28, "compression_codec offset mismatch");
static_assert(offsetof(DSPkgHeader, archive_salt) == 32, "archive_salt offset mismatch");
static_assert(offsetof(DSPkgHeader, min_reader_version) == 48, "min_reader_version offset mismatch");
static_assert(offsetof(DSPkgHeader, key_id) == 52, "key_id offset mismatch");
static_assert(offsetof(DSPkgHeader, reserved) == 60, "reserved offset mismatch");

#pragma pack(push, 1)
struct DSPkgHeaderV5 {
	uint32_t magic;
	uint16_t version;
	uint16_t flags;
	uint32_t entry_count;
	uint64_t data_offset;
	uint64_t archive_fingerprint;
	uint32_t compression_codec;
	uint8_t archive_salt[16];
	uint32_t min_reader_version;
	uint64_t key_id;
	uint32_t reserved0;
	uint16_t header_size;
	uint16_t toc_entry_size;
	uint64_t capabilities;
	uint64_t extension_offset;
	uint32_t extension_size;
	uint64_t reserved2;
};
#pragma pack(pop)

static_assert(sizeof(DSPkgHeaderV5) == 96, "DSPkgHeaderV5 must be exactly 96 bytes");
static_assert(offsetof(DSPkgHeaderV5, magic) == 0, "magic offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, version) == 4, "version offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, flags) == 6, "flags offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, entry_count) == 8, "entry_count offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, data_offset) == 12, "data_offset offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, archive_fingerprint) == 20, "archive_fingerprint offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, compression_codec) == 28, "compression_codec offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, archive_salt) == 32, "archive_salt offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, min_reader_version) == 48, "min_reader_version offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, key_id) == 52, "key_id offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, reserved0) == 60, "reserved0 offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, header_size) == 64, "header_size offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, toc_entry_size) == 66, "toc_entry_size offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, capabilities) == 68, "capabilities offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, extension_offset) == 76, "extension_offset offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, extension_size) == 84, "extension_size offset mismatch");
static_assert(offsetof(DSPkgHeaderV5, reserved2) == 88, "reserved2 offset mismatch");

#pragma pack(push, 1)
struct DSPkgMipEntry {
	uint64_t offset;            // byte offset from archive start to compressed mip data
	uint32_t compressed_size;   // compressed mip payload size
	uint32_t uncompressed_size; // D3D12 footprint size in bytes
	uint32_t row_pitch;         // D3D12 256-byte aligned row pitch
	union {
		uint32_t reserved;    // v1-v4: must be zero
		uint32_t chunk_count; // v5: 1 = inline, >1 = chunk table follows
	};
};
#pragma pack(pop)

static_assert(sizeof(DSPkgMipEntry) == 24, "DSPkgMipEntry must match DSTexMipEntryV2");

struct DSPkgEntry {
	String path;
	uint64_t path_hash = 0;
	uint64_t data_offset = 0;
	uint64_t compressed_size = 0;
	uint64_t original_size = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	// NPOT display size (Phase 3 item 2). 0 = same as storage. Populated
	// from the .dstex v3 extension at stage time; persisted via the v5
	// DS_TLV_TAG_TEXTURE_LOGICAL entry extension (v4 archives never carry
	// it, so v4 entries always report storage dimensions).
	uint32_t logical_width = 0;
	uint32_t logical_height = 0;
	uint32_t pixel_format = 0;
	// TOC subresource count. For layered textures this is mip_count * layers.
	uint32_t mip_count = 0;
	// 1 for standard 2D, >= 2 for a 2D_ARRAY. texture_type follows
	// DSTEX_TEXTURE_TYPE_* (0 = 2D, 1 = 2D_ARRAY).
	uint32_t depth_or_layers = 1;
	uint32_t texture_type = DSTEX_TEXTURE_TYPE_2D;
	uint32_t subresource_count = 1;
	uint32_t flags = 0;
	uint8_t entry_kind = 0;
	uint8_t compression_format = 0;
	uint8_t gacl_transform = 0;
	uint8_t descriptor_flags = 0;
	uint32_t metadata_size = 0;
	uint32_t extensions_size = 0;
	bool chunked = false;
	uint32_t total_chunk_count = 0;
	PackedInt64Array mip_offsets;
	PackedInt32Array mip_sizes;
	PackedInt32Array mip_uncompressed_sizes;
	PackedInt32Array mip_row_pitches;
	PackedInt32Array mip_chunk_counts;
	PackedInt64Array chunk_offsets;
	PackedInt32Array chunk_compressed_sizes;
	PackedInt32Array chunk_uncompressed_sizes;
	bool has_gpu_metadata = false;
};

// Value stored in the reader's absolute-offset index. The mip geometry is what
// the GPU path needs; the feature fields let a consumer fail closed before it
// treats a Zstd/GACL/chunked payload as one GDeflate stream.
struct DSPkgOffsetEntry {
	Vector<DSPkgMipEntry> mips;
	uint8_t compression_format = static_cast<uint8_t>(DSCompressionFormat::GDEFLATE);
	uint8_t gacl_transform = static_cast<uint8_t>(DSGaclTransform::NONE);
	bool chunked = false;
};

// Builder staging entry: metadata captured by add_texture() only. The payload
// is never buffered; finalize() re-stats the source and streams it in bounded
// chunks, so the builder's footprint is the entry metadata plus one payload
// instead of the sum of every staged texture.
struct DSPkgStagedEntry {
	String resource_path; // archive entry name (resource or alias path)
	String dstex_path;    // source .dstex path
	uint64_t source_file_length = 0;
	uint64_t source_modified_time = 0;
	uint16_t source_version = 0;          // .dstex container version, selects the payload layout
	uint64_t source_compressed_size = 0;  // header compressed_size at add time
	uint64_t payload_size = 0;            // bytes the payload occupies, as counted at add time
	uint64_t payload_offset = 0;          // v1 only: start of the contiguous payload inside the .dstex
	uint64_t original_size = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	// Staged NPOT display size; 0 = same as storage. See DSPkgEntry.
	uint32_t logical_width = 0;
	uint32_t logical_height = 0;
	uint32_t pixel_format = 0;
	uint32_t mip_count = 0;
	uint32_t depth_or_layers = 1;
	uint32_t texture_type = DSTEX_TEXTURE_TYPE_2D;
	uint32_t subresource_count = 1;
	uint32_t flags = 0;
	// Source payload codec (DSCompressionFormat). A NONE payload forces the
	// archive to v5, the only layout with a per-entry codec field.
	uint8_t compression_format = static_cast<uint8_t>(DSCompressionFormat::GDEFLATE);
	// Encoding level of the source payload, when known from the importer.
	// -1 means unknown; repacking then re-encodes conservatively. Staging only:
	// this value is never written into the archive.
	int source_codec_level = -1;
	bool gpu_metadata = false;
	uint64_t gpu_footprint = 0;           // sum of mip uncompressed sizes
	PackedInt64Array source_mip_offsets;  // per-mip payload offsets inside the .dstex
	PackedInt32Array source_mip_sizes;    // per-mip payload sizes inside the .dstex
	PackedInt32Array mip_sizes;           // TOC compressed mip sizes
	PackedInt32Array mip_uncompressed_sizes;
	PackedInt32Array mip_row_pitches;
	// On-disk footprint metadata captured by add_texture(), kept separate from
	// the effective TOC arrays above. p_mip_metadata may override those, but the
	// staged-source check at finalize() must compare against what was on disk.
	PackedInt32Array source_mip_uncompressed_sizes;
	uint64_t source_gpu_footprint = 0; // sum of the on-disk baseline above
	// Chunked v3 sources: per-mip chunk counts plus the flat chunk table, all
	// offsets absolute inside the .dstex (rebased into the archive on write).
	bool chunked = false;
	PackedInt32Array mip_chunk_counts;
	PackedInt64Array source_chunk_offsets;
	PackedInt32Array source_chunk_compressed_sizes;
	PackedInt32Array source_chunk_uncompressed_sizes;
};

// One scene's optional prewarm sequence: the dependency paths in the order the
// runtime should request them, with the first boot_count entries reserved for
// the first visible frame. Paths are mapped to TOC indices at finalize().
struct DSPkgStagedPrewarmSequence {
	PackedStringArray ordered_paths;
	int32_t boot_count = 0;
};

class DSPkg : public Resource {
	GDCLASS(DSPkg, Resource);

private:
	// Builder state
	String build_output_path;
	uint64_t build_archive_fingerprint = 0;
	uint64_t payload_alignment = 512;
	bool bin_packing_enabled = false;
	bool payload_dedup_enabled = false;
	// Opt-in: unlink each source .dstex after its payload has been streamed into
	// the archive, so generation peaks at ~1.0x disk instead of ~2.0x. Default
	// false keeps editor/export callers' sources untouched. On a failed finalize
	// the partial archive is removed but already-consumed sources are not restored;
	// enable only when those generated files can be regenerated.
	bool consume_sources_enabled = false;
	bool repack_uncompressed = false;
	// -1 keeps the source codec; 0 repacks to NONE; 1 repacks to GDeflate; 2 repacks to Zstd.
	int repack_target = -1;
	int repack_level = 3;
	// Opt-in: split Zstd repack output into row-aligned ~256 KiB chunks for
	// future GPU Zstd uploads. Default false emits one frame per mip, which is
	// faster for CPU decoding and matches the source-agnostic non-chunked layout.
	bool repack_zstd_chunked = false;
	std::vector<DSPkgStagedEntry> staging_entries;
	HashMap<String, PackedStringArray> staged_scene_deps;
	HashMap<String, DSPkgStagedPrewarmSequence> staged_prewarm_sequences;
	bool is_building = false;
	bool m_encryption_enabled = false;
	std::array<uint8_t, 32> m_encryption_key = {};
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	PackedByteArray m_test_salt_override;
	// -1 disables the injection. A non-negative value silently drops archive
	// writes past this byte offset while the builder still reports success, so
	// the final size verification can be exercised without a full disk.
	int64_t m_test_write_truncate_after_bytes = -1;
	// Test-only, non-binding: bytes finalize() had committed to the destination
	// when it aborted, so a test can assert how far payload streaming got after
	// the partial archive has been removed. Debug/editor builds only, never bound.
	uint64_t m_test_finalize_committed_bytes = 0;
#endif

	// Reader state
	String opened_path;
	DSPkgHeader loaded_header{};
	uint16_t loaded_header_size = DSPKG_HEADER_SIZE_V4;
	uint16_t loaded_toc_entry_size = DSPKG_FIXED_ENTRY_SIZE_V3;
	uint64_t loaded_capabilities = 0;
	uint64_t loaded_extension_offset = 0;
	uint32_t loaded_extension_size = 0;
	HashMap<String, DSPkgEntry> entries_by_path;
	HashMap<uint64_t, Vector<DSPkgEntry>> entries_by_hash;
	HashMap<uint64_t, DSPkgOffsetEntry> entries_by_offset;
	HashMap<String, PackedStringArray> scene_dependencies;
	bool has_scene_deps_index = false;
	HashMap<String, PackedStringArray> prewarm_sequence_paths;
	HashMap<String, int32_t> prewarm_sequence_boot_counts;
	bool has_prewarm_sequence_index = false;
	bool is_opened = false;
	bool gdeflate_validated = false;
	bool zstd_validated = false;

	const DSPkgEntry *find_entry_for_path(const String &p_resource_path) const;

	// Installs a key that open() has already proven: the candidate reproduced the
	// archive header's key_id and decrypted the TOC MAC. No other caller exists,
	// so an unvalidated candidate can never become the active key.
	static void set_global_encryption_key_raw(const uint8_t *p_key_bytes, size_t p_size);

protected:
	static void _bind_methods();

public:
	static constexpr uint64_t DEFAULT_PAYLOAD_ALIGNMENT = 512;
	static constexpr uint64_t STEAMPIPE_1MB_ALIGNMENT = 1048576;

	DSPkg();
	~DSPkg();

	// Archive Builder
	Error create(const String &p_output_path, uint64_t p_archive_fingerprint = 0);
	void close_write();
	void set_archive_fingerprint(uint64_t p_archive_fingerprint);
	void set_payload_alignment(uint64_t p_alignment);
	uint64_t get_payload_alignment() const;
	void set_bin_packing_enabled(bool p_enabled);
	bool is_bin_packing_enabled() const;
	void set_payload_dedup_enabled(bool p_enabled);
	bool is_payload_dedup_enabled() const;
	void set_consume_sources_enabled(bool p_enabled);
	bool is_consume_sources_enabled() const;
	void set_repack_uncompressed(bool p_enabled);
	bool is_repack_uncompressed() const;
	Error set_repack_compression_format(int p_format, int p_level = 3);
	int get_repack_compression_format() const;
	void set_repack_chunked(bool p_enabled);
	bool is_repack_chunked() const;
	Error add_texture(const String &p_resource_path, const String &p_dstex_path, const Dictionary &p_mip_metadata = Dictionary());
	Error set_scene_dependencies(const String &p_scene_path, const PackedStringArray &p_dependencies);
	Error set_prewarm_sequence(const String &p_scene_path, const PackedStringArray &p_ordered_paths, int32_t p_boot_count);
	Error set_encryption_key(const String &p_key_hex);
	Error set_encryption_key_bytes(const PackedByteArray &p_key_bytes);
	Error finalize();

	// Runtime static key API
	static Error set_global_encryption_key(const String &p_key_hex);
	static String get_global_encryption_key_id();
	static String compute_key_id(const String &p_key_hex);
	// Snapshots the current global key state and installs p_key_bytes as an
	// override. Returns a token that must be passed to end_global_key_scope()
	// exactly once, in LIFO order; 0 means the key bytes were not exactly 32.
	static int begin_global_key_scope(const PackedByteArray &p_key_bytes);
	static bool end_global_key_scope(int p_token);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
public:
	void _set_archive_salt_for_testing(const PackedByteArray &p_salt);
	void _set_write_truncate_for_testing(int64_t p_bytes);
	uint64_t _get_finalize_committed_bytes_for_testing() const;
	// Test-only, non-binding: observes the nonce and AAD bytes passed to each
	// crypto_aead_lock in finalize(). The callback must only copy bytes, never
	// call into DSPkg. Debug/editor builds only, never bound.
	using SealProbe = void (*)(const uint8_t *p_nonce, size_t p_nonce_size,
			const uint8_t *p_aad, size_t p_aad_size);
	static void _set_seal_probe_for_testing(SealProbe p_probe);
	static void _reset_seal_probe_for_testing();
	static uint64_t _get_seal_probe_call_count_for_testing();
	// Test-only, non-binding: high-water mark of the bytes the encrypted TOC path
	// holds before the MAC verifies. Debug/editor builds only, never bound.
	static void _reset_preauth_toc_probe_for_testing();
	static uint64_t _get_preauth_toc_peak_bytes_for_testing();
	// Test-only, non-binding: observes the saved key bytes in a scope node at
	// the erase point, before the node's storage is released. The callback runs
	// under s_key_mutex and must only copy bytes, never call into DSPkg.
	using KeyScopeNodeProbe = void (*)(const uint8_t *p_bytes, size_t p_size);
	static void _set_key_scope_node_probe_for_testing(KeyScopeNodeProbe p_probe);
	// Test-only, non-binding: visits one un-ended scope node and reports its
	// saved bytes through the node probe. Never bound.
	static int _wipe_key_scope_for_testing(int p_token);
#endif

	// Archive Reader
	Error open(const String &p_path, uint64_t p_expected_id = 0);
	bool has_gdeflate_validated() const { return is_opened && gdeflate_validated; }
	bool has_zstd_validated() const { return is_opened && zstd_validated; }
	uint64_t get_archive_fingerprint() const;
	bool has_texture(const String &p_resource_path) const;
	Dictionary read_texture(const String &p_resource_path) const;
	Dictionary get_archive_info() const;
	Dictionary get_entry_info(const String &p_resource_path) const;
	bool get_mip_entries_for_path(const String &p_path, Vector<DSPkgMipEntry> &r_entries) const;
	bool get_mip_entries_for_offset(uint64_t p_offset, Vector<DSPkgMipEntry> &r_entries) const;
	bool get_entry_features_for_offset(uint64_t p_offset, uint8_t &r_compression_format, uint8_t &r_gacl_transform, bool &r_chunked) const;
	bool get_gpu_entry_for_mip_offset(uint64_t p_offset, uint32_t p_mip_index, Vector<DSPkgMipEntry> &r_entries,
			uint8_t &r_compression_format, uint8_t &r_gacl_transform, bool &r_chunked) const;
	Array get_mip_entries_for_offset(uint64_t p_offset) const;
	int get_entry_count() const;
	Array get_entries() const;
	bool has_scene_dependencies() const;
	PackedStringArray get_scene_dependencies(const String &p_scene_path) const;
	bool has_prewarm_sequences() const;
	bool has_prewarm_sequence(const String &p_scene_path) const;
	Dictionary get_prewarm_sequence(const String &p_scene_path) const;
};

} // namespace godot

#endif // DSPKG_FORMAT_H
