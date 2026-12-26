#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "core/ds_request.h"
#include "compression/zstd_codec.h"
#include "formats/dspkg_format.h"
#include "formats/dstex_format.h"
#include "integration/ds_preloader.h"
#include "integration/ds_texture_cache.h"
#include "integration/ds_texture_pipeline_common.h"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/texture_layered.hpp>
#include <godot_cpp/core/memory.hpp>

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/project_settings.hpp>

#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/variant/vector2i.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <thread>
#include <vector>

namespace godot {

struct PreloaderUnpackTest {
	static Ref<Texture2D> build_texture(const DSPreloader::Payload &p_meta, const std::vector<PackedByteArray> &p_buffers) {
		return DSPreloader::build_texture(p_meta, p_buffers);
	}

	// Header/payload validation seams. read_header_uncached() and validate_payload()
	// are private (ds_preloader.h:295, :316); this friend already exists for
	// build_texture() and entry injection, so the validation tests need no new seam.
	static bool validate(const DSPreloader::Payload &p_payload) {
		return DSPreloader::validate_payload(p_payload);
	}

	static bool read_header(const String &p_dstex_path, DSPreloader::PayloadHeader &r_out) {
		return DSPreloader::read_header_uncached(p_dstex_path, r_out);
	}

	static bool payload_from_header(const String &p_engine_path, const String &p_dstex_path,
			const DSPreloader::PayloadHeader &p_header, DSPreloader::Payload &r_out) {
		return DSPreloader::payload_from_header(p_engine_path, p_dstex_path, p_header, r_out);
	}

	// Cache-state probe: try_get_cached_header() is private and
	// read_header_uncached() deliberately bypasses the cache, so the
	// positive-vs-failure entry contract has no other observability point.
	// Same friend seam shape as build_texture()/expand_requests() above.
	static bool cached_header(const String &p_dstex_path, DSPreloader::PayloadHeader &r_out) {
		return DSPreloader::try_get_cached_header(p_dstex_path, r_out);
	}

	static bool resolve(const String &p_engine_path, DSPreloader::Payload &r_out) {
		return DSPreloader::resolve_payload(p_engine_path, r_out);
	}

	// Memory-path request expansion. expand_requests() is private (ds_preloader.h);
	// the friend already exists, so the NONE-codec plumbing needs no new seam.
	static bool expand(const DSPreloader::Payload &p_payload, uint64_t p_tag, Vector<Ref<DSRequest>> &r_out) {
		return DSPreloader::expand_requests(p_payload, p_tag, r_out);
	}

	// Chunked CPU completion seam: direct assembly + completion stay private.
	static Ref<Texture> build_chunked_texture(const DSPreloader::Payload &p_meta,
			const Vector<Ref<DSRequest>> &p_requests) {
		return DSPreloader::build_chunked_texture(p_meta, p_requests);
	}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Returns the assembled natural layer buffers from a chunked layered build.
	static Array build_chunked_layers_for_testing(const DSPreloader::Payload &p_meta,
			const Vector<Ref<DSRequest>> &p_requests) {
		return DSPreloader::_debug_build_chunked_layers_for_testing(p_meta, p_requests);
	}
#endif

	static void complete_chunked_cpu_entry(uint64_t p_tag, const DSPreloader::Payload &p_meta,
			const Vector<Ref<DSRequest>> &p_requests, DSTextureCache *p_cache, int &r_stored,
			uint64_t &r_entry_bytes) {
		DSPreloader::Tracked tracked;
		tracked.tag = p_tag;
		tracked.meta = p_meta;
		tracked.is_gpu = false;
		tracked.requests = p_requests;
		DSPreloader::complete_cpu_entry(tracked, p_cache, r_stored, r_entry_bytes);
	}

	static int64_t inject_terminal_chunked_cpu_entry(uint64_t p_tag, const DSPreloader::Payload &p_meta,
			const Vector<Ref<DSRequest>> &p_requests) {
		DSPreloader::Tracked tracked;
		tracked.tag = p_tag;
		tracked.meta = p_meta;
		tracked.is_gpu = false;
		tracked.requests = p_requests;
		return publish(tracked);
	}

	// Prewarm dedup probe seam. collect_prewarm_payloads() is private; tests
	// need to observe that a dedup probe stays read-only for cached prewarm
	// entries (does not clear prewarm_origin).
	static int collect_prewarm_payloads(const PackedStringArray &p_paths, int &r_skipped_cached,
			int &r_skipped_unresolvable) {
		std::vector<DSPreloader::Payload> payloads;
		r_skipped_cached = 0;
		r_skipped_unresolvable = 0;
		DSPreloader::collect_prewarm_payloads(p_paths, payloads, r_skipped_cached, r_skipped_unresolvable);
		return static_cast<int>(payloads.size());
	}

	static int collect_payloads_vec(const PackedStringArray &p_paths, std::vector<DSPreloader::Payload> &r_payloads,
			int &r_skipped_cached, int &r_skipped_unresolvable) {
		r_skipped_cached = 0;
		r_skipped_unresolvable = 0;
		DSPreloader::collect_prewarm_payloads(p_paths, r_payloads, r_skipped_cached, r_skipped_unresolvable);
		return static_cast<int>(r_payloads.size());
	}

	static bool prevalidate_zstd(const DSPreloader::Payload &p_payload, Ref<FileAccess> &p_file) {
		return DSPreloader::prevalidate_zstd_payload(p_payload, p_file);
	}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	static uint64_t get_zstd_prevalidate_call_count() {
		return DSPreloader::_debug_get_zstd_prevalidate_call_count_for_testing();
	}

	static void reset_zstd_prevalidate_call_count() {
		DSPreloader::_debug_reset_zstd_prevalidate_call_count_for_testing();
	}
#endif

	static bool should_skip_unsupported_codec(const DSPreloader::Payload &p_payload, const DSContext *p_ctx) {
		return DSPreloader::prewarm_should_skip_unsupported_codec(p_payload, p_ctx);
	}

	// Injects one already-terminal CPU prewarm entry straight into the pending
	// table. This is the only way to drive poll_completed() with a non-empty
	// table without a backend, disk I/O or a real stream: the friend access
	// exists for tests (ds_preloader.h:208).
	static int64_t inject_terminal_cpu_entry(uint64_t p_tag, const DSPreloader::Payload &p_meta, const PackedByteArray &p_payload) {
		Ref<DSRequest> req;
		req.instantiate();
		req->set_status(DSRequest::STATUS_COMPLETED);
		req->get_destination_buffer_ref() = p_payload;

		DSPreloader::Tracked tracked;
		tracked.tag = p_tag;
		tracked.meta = p_meta;
		tracked.is_gpu = false;
		tracked.requests.push_back(req);
		return publish(tracked);
	}

	// Injects a GPU entry that is already marked failed: poll_completed() drops
	// it through complete_gpu_entry() without storing anything, but still
	// charges estimate_payload_bytes(meta) to the slice byte budget. Used to
	// prove the byte budget is driven by consumed entries, not stored ones.
	static int64_t inject_gpu_failed_entry(uint64_t p_tag, const DSPreloader::Payload &p_meta) {
		DSPreloader::Tracked tracked;
		tracked.tag = p_tag;
		tracked.meta = p_meta;
		tracked.is_gpu = true;
		tracked.gpu_failed = true;
		return publish(tracked);
	}

private:
	static int64_t publish(DSPreloader::Tracked &p_tracked) {
		std::lock_guard<std::mutex> lock(DSPreloader::state().mutex);
		DSPreloader::State &s = DSPreloader::state();
		int64_t id = s.next_id++;
		if (s.next_id == 0) {
			s.next_id = 1;
		}
		s.pending[id] = p_tracked;
		return id;
	}
};

} // namespace godot

GDEX_TEST(preloader_unpack, oversized_payload_clamped_no_overflow) {
	// Setup v2 metadata for 256x4 RGBA8
	// 256 * 4 = 1024 bytes per row; row_pitch = 1024 (256-byte aligned).
	// source_size = 4096 bytes; footprint_size = 4096 bytes.
	godot::DSPreloader::Payload meta;
	meta.engine_path = "res://test_oversized.png";
	meta.width = 256;
	meta.height = 4;
	meta.mip_count = 1;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = true;

	// Craft an oversized buffer: 8192 bytes (2x the capacity of natural_data)
	godot::PackedByteArray oversized_buf;
	oversized_buf.resize(8192);
	uint8_t *w = oversized_buf.ptrw();
	memset(w, 0xAA, 8192);

	std::vector<godot::PackedByteArray> buffers;
	buffers.push_back(oversized_buf);

	// Buffer must be clamped to layout.source_size (4096 bytes) and verified within
	// total_natural_size, preventing destination heap overflow.
	godot::Ref<godot::Texture2D> tex = godot::PreloaderUnpackTest::build_texture(meta, buffers);

	GDEX_EXPECT_TRUE(tex.is_valid());
	godot::Ref<godot::ImageTexture> img_tex = tex;
	GDEX_EXPECT_TRUE(img_tex.is_valid());
	godot::Ref<godot::Image> img = img_tex->get_image();
	GDEX_EXPECT_TRUE(img.is_valid());
	GDEX_EXPECT_EQ(img->get_width(), 256);
	GDEX_EXPECT_EQ(img->get_height(), 4);
}

GDEX_TEST(preloader_unpack, v2_padded_footprint_unpads_correctly) {
	// Setup v2 metadata for 100x4 RGBA8
	// source_row_bytes = 400.
	// row_pitch = 512 (256-byte aligned D3D12 footprint).
	// footprint_size = 512 * 4 = 2048 bytes.
	// source_size = 400 * 4 = 1600 bytes.
	godot::DSPreloader::Payload meta;
	meta.engine_path = "res://test_padded.png";
	meta.width = 100;
	meta.height = 4;
	meta.mip_count = 1;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = true;

	// Populate padded footprint: write known pattern in source bytes, filler in padding
	godot::PackedByteArray footprint_buf;
	footprint_buf.resize(2048);
	uint8_t *w = footprint_buf.ptrw();
	memset(w, 0, 2048);
	for (int r = 0; r < 4; ++r) {
		memset(w + r * 512, 0x7F, 400); // valid pixel data
		memset(w + r * 512 + 400, 0xFF, 112); // padding
	}

	std::vector<godot::PackedByteArray> buffers;
	buffers.push_back(footprint_buf);

	godot::Ref<godot::Texture2D> tex = godot::PreloaderUnpackTest::build_texture(meta, buffers);

	GDEX_EXPECT_TRUE(tex.is_valid());
	godot::Ref<godot::ImageTexture> img_tex = tex;
	GDEX_EXPECT_TRUE(img_tex.is_valid());
	godot::Ref<godot::Image> img = img_tex->get_image();
	GDEX_EXPECT_TRUE(img.is_valid());
	GDEX_EXPECT_EQ(img->get_width(), 100);
	GDEX_EXPECT_EQ(img->get_height(), 4);
	GDEX_EXPECT_EQ(img->get_data().size(), 1600);
}

GDEX_TEST(preloader_unpack, truncated_payload_safe_under_copy) {
	// Setup v2 metadata for 256x4 RGBA8 (source_size = 4096)
	godot::DSPreloader::Payload meta;
	meta.engine_path = "res://test_truncated.png";
	meta.width = 256;
	meta.height = 4;
	meta.mip_count = 1;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = true;

	// Supply truncated payload (2000 bytes instead of 4096)
	godot::PackedByteArray truncated_buf;
	truncated_buf.resize(2000);
	memset(truncated_buf.ptrw(), 0x33, 2000);

	std::vector<godot::PackedByteArray> buffers;
	buffers.push_back(truncated_buf);

	// Must not crash or buffer-overflow; under-copy safely fills up to 2000 bytes
	godot::Ref<godot::Texture2D> tex = godot::PreloaderUnpackTest::build_texture(meta, buffers);
	GDEX_EXPECT_TRUE(tex.is_valid());
}

GDEX_TEST(preloader_gpu, eligibility_matrix) {
	// Base: v2 BC7 color, complete tables -> eligible.
	godot::DSPreloader::Payload eligible;
	eligible.engine_path = "res://test_gpu_eligible.png";
	eligible.width = 64;
	eligible.height = 64;
	eligible.mip_count = 2;
	eligible.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_BPTC_RGBA);
	eligible.is_v2 = true;
	eligible.mip_offsets.resize(2);
	eligible.mip_sizes.resize(2);
	eligible.mip_uncompressed_sizes.resize(2);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(eligible));

	// as_image_texture exclusion (projector/decal sources stay CPU).
	godot::DSPreloader::Payload image_tex = eligible;
	image_tex.as_image_texture = true;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(image_tex));

	// v1 single-stream has no footprint metadata.
	godot::DSPreloader::Payload v1 = eligible;
	v1.is_v2 = false;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(v1));

	// Float data format (maps to self, no sRGB counterpart path): memory path.
	godot::DSPreloader::Payload data = eligible;
	data.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RF);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(data));

	// Uncompressed single-channel data (R8 maps to self, no sRGB view): memory
	// path, both because it is cheap to move and because it is plausible 2D/UI
	// data with unverified DRD sampling.
	godot::DSPreloader::Payload r8 = eligible;
	r8.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_R8);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(r8));

	// Linear-only block formats carry 3D material data (normal / roughness /
	// AO / height) and declare no shareable list - legal per Q44. They are
	// eligible despite mapping to self, because the CPU route is the
	// expensive one for these payloads.
	godot::DSPreloader::Payload bc4 = eligible;
	bc4.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGTC_R);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(bc4));

	godot::DSPreloader::Payload bc5 = eligible;
	bc5.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGTC_RG);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(bc5));

	// Linear color block data qualifies through its sRGB counterpart path.
	godot::DSPreloader::Payload bc3 = eligible;
	bc3.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_DXT5);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(bc3));

	// Already-sRGB base maps to self -> eligible.
	godot::DSPreloader::Payload srgb = eligible;
	srgb.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8, true);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(srgb));

	// Incomplete mip tables.
	godot::DSPreloader::Payload short_tables = eligible;
	short_tables.mip_sizes.clear();
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(short_tables));
}

GDEX_TEST(preloader_gpu, eligibility_layered_bc6h) {
	// HDR lightmap atlases are layered BC6H 2D_ARRAYs that only ever get
	// sampled on the GPU, so a multi-layer payload takes the GPU path.
	godot::DSPreloader::Payload layered;
	layered.engine_path = "res://test_gpu_bc6h_array.dstex";
	layered.width = 64;
	layered.height = 64;
	layered.mip_count = 2;
	layered.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_BPTC_RGBF);
	layered.is_v2 = true;
	layered.layered = true;
	layered.array_layers = 2;
	const int entries = static_cast<int>(layered.mip_count) * static_cast<int>(layered.array_layers);
	layered.mip_offsets.resize(entries);
	layered.mip_sizes.resize(entries);
	layered.mip_uncompressed_sizes.resize(entries);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(layered));

	// Unsigned-float BC6H is the same HDR lightmap shape.
	godot::DSPreloader::Payload unsigned_float = layered;
	unsigned_float.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_BPTC_RGBFU);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(unsigned_float));

	// Plain 2D BC6H (DDS passthrough) is GPU-eligible as well; BC6H is the one
	// float format that takes the GPU path.
	godot::DSPreloader::Payload plain_2d = layered;
	plain_2d.layered = false;
	plain_2d.array_layers = 1;
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(plain_2d));

	godot::DSPreloader::Payload plain_2d_unsigned = plain_2d;
	plain_2d_unsigned.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_BPTC_RGBFU);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(plain_2d_unsigned));

	// One-slice 2D_ARRAY still has no valid TextureLayeredRD wrapper.
	godot::DSPreloader::Payload one_slice = layered;
	one_slice.array_layers = 1;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(one_slice));

	// The generic gates still win for 2D BC6H: incomplete tables and explicit
	// CPU pixel access keep the texture on the memory path.
	godot::DSPreloader::Payload short_tables = plain_2d;
	short_tables.mip_sizes.clear();
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(short_tables));

	godot::DSPreloader::Payload image_tex = plain_2d;
	image_tex.as_image_texture = true;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(image_tex));

	// Other float data formats remain on the memory path.
	godot::DSPreloader::Payload rgba16f = layered;
	rgba16f.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBAF);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(rgba16f));
}

GDEX_TEST(preloader_gpu, eligibility_accepts_npot) {
	// Contract lock-in: a non-multiple-of-4 payload is deliberately GPU-eligible.
	// The wrap is a Texture2DRD at the padded storage size (GODOT_QUIRKS.md Q79
	// documents the missing size setter); compatibility/as_image_texture is the
	// documented escape when get_width() must report the authoring size. Keeping
	// the texture on the GPU path is the shipped behaviour and is not changed by
	// the documentation fix for this finding.
	godot::DSPreloader::Payload eligible;
	eligible.engine_path = "res://test_gpu_npot.png";
	eligible.width = 100;
	eligible.height = 52;
	eligible.mip_count = 2;
	eligible.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_BPTC_RGBA);
	eligible.is_v2 = true;
	eligible.mip_offsets.resize(2);
	eligible.mip_sizes.resize(2);
	eligible.mip_uncompressed_sizes.resize(2);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(eligible));

	// 100x50 logical over 100x52 storage stays eligible; the GPU wrap will
	// report 100x52, which the prewarm warning and the docs state explicitly.
	godot::DSPreloader::Payload npot = eligible;
	npot.logical_width = 100;
	npot.logical_height = 50;
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(npot));

	// A non-zero pair equal to storage is equivalent to the producers' 0
	// encoding and must not change eligibility either.
	godot::DSPreloader::Payload equal = eligible;
	equal.logical_width = 100;
	equal.logical_height = 52;
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(equal));
}

GDEX_TEST(preloader_gpu, eligibility_accepts_chunked) {
	// Chunked payloads upload through per-chunk row-range GPU requests, so a
	// sane chunk table is eligible in both codecs (GDeflate and NONE raw row
	// slices); a corrupt table stays on the memory path. Chunked Zstd depends
	// on the live backend tier and is exercised deterministically by
	// zstd_gpu_tier_gating below.
	godot::DSPreloader::Payload base;
	base.engine_path = "res://test_gpu_chunked.png";
	base.width = 1024;
	base.height = 1024;
	base.mip_count = 2;
	base.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_BPTC_RGBA);
	base.is_v2 = true;
	base.mip_offsets.resize(2);
	base.mip_sizes.resize(2);
	base.mip_uncompressed_sizes.resize(2);
	base.mip_row_pitches.resize(2);
	base.mip_row_pitches[0] = 4096;
	base.mip_row_pitches[1] = 2048;
	// The walker checks that each mip's chunks sum to its footprint, so the
	// fixture must be internally consistent: 4 chunks x 64 rows x 4096 pitch,
	// then a single-chunk mip whose size is not inspected.
	base.mip_uncompressed_sizes[0] = 4 * 64 * 4096;
	base.mip_uncompressed_sizes[1] = 131072;
	base.chunked = true;
	base.mip_chunk_counts.resize(2);
	base.mip_chunk_counts[0] = 4;
	base.mip_chunk_counts[1] = 1;
	// Mip 0: 4 chunks of 64 rows x 4096 pitch; mip 1 is single-chunk and
	// holds no table entries (same convention as expand_requests).
	base.chunk_offsets.resize(4);
	base.chunk_compressed_sizes.resize(4);
	base.chunk_uncompressed_sizes.resize(4);
	for (int64_t i = 0; i < 4; ++i) {
		base.chunk_offsets[i] = i * 1000;
		base.chunk_compressed_sizes[i] = 1000;
		base.chunk_uncompressed_sizes[i] = 262144;
	}
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(base));

	// NONE codec (raw row slices) is eligible too.
	godot::DSPreloader::Payload none = base;
	none.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::NONE);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(none));

	// Ragged table (uncompressed sizes out of sync with offsets).
	godot::DSPreloader::Payload ragged = base;
	ragged.chunk_uncompressed_sizes.resize(3);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(ragged));

	// Chunk size that is not a whole number of rows.
	godot::DSPreloader::Payload partial_row = base;
	partial_row.chunk_uncompressed_sizes[2] = 262145;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(partial_row));

	// Chunk counts that overrun the table.
	godot::DSPreloader::Payload overrun = base;
	overrun.mip_chunk_counts[0] = 5;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(overrun));

	// Chunked flag with only single-chunk mips and no table entries.
	godot::DSPreloader::Payload single = base;
	single.mip_chunk_counts[0] = 1;
	single.chunk_offsets.clear();
	single.chunk_compressed_sizes.clear();
	single.chunk_uncompressed_sizes.clear();
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(single));
}

GDEX_TEST_T(preloader_gpu, zstd_gpu_tier_gating, TAG_UNIT) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The Zstd tier override seam is compiled out of release builds.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		(void)ctx;
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	ctx.add_teardown([ds]() { ds->_debug_set_zstd_support_tier_override_for_testing(-1); });
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String loader_gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_loader_gate = ps->has_setting(loader_gate_key);
	const godot::Variant previous_loader_gate = had_loader_gate ? ps->get_setting(loader_gate_key) : godot::Variant();
	ctx.add_teardown([ps, loader_gate_key, had_loader_gate, previous_loader_gate]() {
		if (had_loader_gate) {
			ps->set_setting(loader_gate_key, previous_loader_gate);
		} else {
			ps->clear(loader_gate_key);
		}
	});

	godot::DSPreloader::Payload plain;
	plain.engine_path = "res://test_gpu_zstd_plain.dstex";
	plain.width = 64;
	plain.height = 64;
	plain.mip_count = 1;
	plain.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	plain.is_v2 = true;
	plain.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	plain.mip_offsets.resize(1);
	plain.mip_sizes.resize(1);
	plain.mip_uncompressed_sizes.resize(1);
	plain.mip_offsets[0] = 0;
	plain.mip_sizes[0] = 512;
	plain.mip_uncompressed_sizes[0] = 16384;

	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(plain));
	ds->_debug_set_zstd_support_tier_override_for_testing(3);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(plain));
	ps->set_setting(loader_gate_key, false);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(plain));
	ps->set_setting(loader_gate_key, true);
	ds->_debug_set_zstd_support_tier_override_for_testing(1);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(plain));
	ds->_debug_set_zstd_support_tier_override_for_testing(0);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(plain));

	// Chunked Zstd follows the same tier gate and shares the per-chunk upload walker.
	godot::DSPreloader::Payload chunked;
	chunked.engine_path = "res://test_gpu_zstd_chunked.dstex";
	chunked.width = 64;
	chunked.height = 128;
	chunked.mip_count = 1;
	chunked.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	chunked.is_v2 = true;
	chunked.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	chunked.mip_offsets.resize(1);
	chunked.mip_sizes.resize(1);
	chunked.mip_uncompressed_sizes.resize(1);
	chunked.mip_row_pitches.resize(1);
	chunked.mip_offsets[0] = 0;
	chunked.mip_sizes[0] = 2000;
	chunked.mip_uncompressed_sizes[0] = 32768;
	chunked.mip_row_pitches[0] = 256;
	chunked.chunked = true;
	chunked.mip_chunk_counts.resize(1);
	chunked.mip_chunk_counts[0] = 2;
	chunked.chunk_offsets.resize(2);
	chunked.chunk_compressed_sizes.resize(2);
	chunked.chunk_uncompressed_sizes.resize(2);
	for (int64_t i = 0; i < 2; ++i) {
		chunked.chunk_offsets[i] = i * 1000;
		chunked.chunk_compressed_sizes[i] = 1000;
		chunked.chunk_uncompressed_sizes[i] = 16384;
	}
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(chunked));
	ds->_debug_set_zstd_support_tier_override_for_testing(1);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(chunked));
	ds->_debug_set_zstd_support_tier_override_for_testing(-1);
#endif
}

GDEX_TEST_T(preloader_gpu, chunked_request_fan_out_is_counted_per_request, TAG_UNIT) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The prewarm fan-out seam is compiled out of release builds.");
#else
	// #0247 lock-in: the prewarm tag total must count one unit per staged
	// request, because DSContext counts a request when it finalizes. Counting a
	// chunked texture as one made progress clamp to 100% early and let
	// is_prewarm_complete() report done while its chunks were still in flight.
	godot::DSPreloader::Payload plain;
	plain.engine_path = "res://test_fan_out_plain.png";
	plain.width = 256;
	plain.height = 256;
	plain.mip_count = 1;
	plain.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_BPTC_RGBA);
	plain.is_v2 = true;
	plain.mip_offsets.resize(1);
	plain.mip_sizes.resize(1);
	plain.mip_uncompressed_sizes.resize(1);
	GDEX_EXPECT_EQ(godot::DSPreloader::_count_gpu_requests_for_testing(plain), static_cast<int64_t>(1));

	// Two mips: mip 0 splits into 4 chunks, mip 1 is single-chunk and owns no
	// table entries, so the fan-out is 5 requests (never 2).
	godot::DSPreloader::Payload chunked = plain;
	chunked.width = 1024;
	chunked.height = 1024;
	chunked.mip_count = 2;
	chunked.mip_offsets.resize(2);
	chunked.mip_sizes.resize(2);
	chunked.mip_uncompressed_sizes.resize(2);
	chunked.mip_uncompressed_sizes[0] = 4 * 262144;
	chunked.mip_uncompressed_sizes[1] = 262144;
	chunked.mip_row_pitches.resize(2);
	chunked.mip_row_pitches[0] = 4096;
	chunked.mip_row_pitches[1] = 4096;
	chunked.chunked = true;
	chunked.mip_chunk_counts.resize(2);
	chunked.mip_chunk_counts[0] = 4;
	chunked.mip_chunk_counts[1] = 1;
	chunked.chunk_offsets.resize(4);
	chunked.chunk_compressed_sizes.resize(4);
	chunked.chunk_uncompressed_sizes.resize(4);
	for (int64_t i = 0; i < 4; ++i) {
		chunked.chunk_offsets[i] = i * 1000;
		chunked.chunk_compressed_sizes[i] = 1000;
		chunked.chunk_uncompressed_sizes[i] = 262144;
	}
	GDEX_EXPECT_EQ(godot::DSPreloader::_count_gpu_requests_for_testing(chunked), static_cast<int64_t>(5));
	// The same payload must still be eligible: the counter and the eligibility
	// walk share one definition, so a shape that counts 5 is a shape that uploads.
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(chunked));

	// NONE chunks are plain row slices: identical fan-out.
	godot::DSPreloader::Payload none = chunked;
	none.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::NONE);
	GDEX_EXPECT_EQ(godot::DSPreloader::_count_gpu_requests_for_testing(none), static_cast<int64_t>(5));

	// A malformed table is ineligible and counts as one unit, so a stray entry
	// that reaches the tag still settles instead of stalling it.
	godot::DSPreloader::Payload ragged = chunked;
	ragged.chunk_uncompressed_sizes.resize(3);
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(ragged));
	GDEX_EXPECT_EQ(godot::DSPreloader::_count_gpu_requests_for_testing(ragged), static_cast<int64_t>(1));
#endif
}

GDEX_TEST(preloader_gpu, npot_header_logical_semantics) {
	// Companion lock-in: v2 cannot express a logical size, so the loader's GPU
	// branch can only meet needs_size_override through a v3 payload. This pins
	// the header contract the documented CPU/GPU size difference relies on.
	const char *v2_path = "user://gdextest_npot_semantics_v2.dstex";
	const char *v3_path = "user://gdextest_npot_semantics_v3.dstex";
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_TRUE(dstex.is_valid());

	godot::PackedByteArray raw;
	raw.resize(100 * 52 * 4);
	memset(raw.ptrw(), 0x5A, static_cast<size_t>(raw.size()));

	GDEX_ASSERT_EQ((int64_t)dstex->write_to_file(godot::String(v2_path), raw, 100, 52,
						   godot::Image::FORMAT_RGBA8, 1, 1),
			(int64_t)godot::OK);
	GDEX_ASSERT_EQ((int64_t)dstex->write_to_file(godot::String(v3_path), raw, 100, 52,
						   godot::Image::FORMAT_RGBA8, 1, 1, false, false, 100, 50),
			(int64_t)godot::OK);

	godot::Dictionary v2 = dstex->read_header(godot::String(v2_path));
	godot::Dictionary v3 = dstex->read_header(godot::String(v3_path));
	GDEX_ASSERT_FALSE(v2.is_empty());
	GDEX_ASSERT_FALSE(v3.is_empty());
	GDEX_EXPECT_EQ((int64_t)v2["version"], (int64_t)2);
	GDEX_EXPECT_EQ((int64_t)v2["logical_width"], (int64_t)100);
	GDEX_EXPECT_EQ((int64_t)v2["logical_height"], (int64_t)52);
	GDEX_EXPECT_EQ((int64_t)v3["version"], (int64_t)3);
	GDEX_EXPECT_EQ((int64_t)v3["logical_width"], (int64_t)100);
	GDEX_EXPECT_EQ((int64_t)v3["logical_height"], (int64_t)50);

	godot::DirAccess::remove_absolute(godot::String(v2_path));
	godot::DirAccess::remove_absolute(godot::String(v3_path));
}

GDEX_TEST(preloader_gpu, pump_idle_is_noop) {
	// No chunks queued anywhere: must not crash, post nothing, free nothing.
	godot::DSPreloader::pump_gpu_prewarm();
	GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(0), 0);
}

GDEX_TEST(preloader_unpack, partial_mip_chain_falls_back_to_base_no_mipmaps) {
	// #0039: 64x64 needs a full chain of 7 for use_mipmaps=true.
	// Supply only 2 mips -> base slice without mipmaps + warning, not failure.
	godot::DSPreloader::Payload meta;
	meta.engine_path = "res://test_partial_chain.png";
	meta.width = 64;
	meta.height = 64;
	meta.mip_count = 2;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = true;

	// mip0 64x64 RGBA8: row 256, pitch 256, footprint 16384.
	godot::PackedByteArray mip0;
	mip0.resize(16384);
	memset(mip0.ptrw(), 0x5A, 16384);
	// mip1 32x32 RGBA8: row 128, pitch 256, footprint 8192.
	godot::PackedByteArray mip1;
	mip1.resize(8192);
	uint8_t *w1 = mip1.ptrw();
	memset(w1, 0, 8192);
	for (int r = 0; r < 32; ++r) {
		memset(w1 + r * 256, 0xA5, 128);
	}

	std::vector<godot::PackedByteArray> buffers;
	buffers.push_back(mip0);
	buffers.push_back(mip1);

	godot::Ref<godot::Texture2D> tex = godot::PreloaderUnpackTest::build_texture(meta, buffers);
	GDEX_EXPECT_TRUE(tex.is_valid());
	godot::Ref<godot::ImageTexture> img_tex = tex;
	GDEX_EXPECT_TRUE(img_tex.is_valid());
	godot::Ref<godot::Image> img = img_tex->get_image();
	GDEX_EXPECT_TRUE(img.is_valid());
	GDEX_EXPECT_EQ(img->get_width(), 64);
	GDEX_EXPECT_EQ(img->get_height(), 64);
	GDEX_EXPECT_FALSE(img->has_mipmaps());
	GDEX_EXPECT_EQ(img->get_data().size(), 16384);
}

// --- poll_completed budgeting and refusal accounting (#0137) ----------------
//
// What these tests can and cannot discriminate:
// - refused_stores_consume_budget_but_do_not_count: cache DISABLED, so every
//   store() is refused. This is the case where `stored` and `processed` differ;
//   it fails if the CPU branch counts a refused store as stored (pre-#0136
//   behaviour returned 1 here). The item/byte budget itself is pinned by the
//   max_items=0 test below: with max_items=1 the terminal-id scan cap already
//   limits the collection, so a budget-only regression cannot show up here.
// - unstored_entry_still_charges_the_byte_budget: max_items=0, so only the
//   64 MiB slice byte budget can bound the call. A GPU-failed entry that stores
//   nothing but estimates 64 MiB must still stop the slice; budgeting the gate
//   on `stored` (pre-#0137) processes the next entry instead.
// - poll_slice_honors_max_items is the happy path (cache enabled): it pins the
//   max_items behaviour and the residency contract, but on its own it CANNOT
//   tell `stored` from `processed` because both advance together.
// All three need no backend, disk I/O or real stream, so they run in headless CI.

namespace {

godot::DSPreloader::Payload make_budget_payload(const char *p_path) {
	godot::DSPreloader::Payload meta;
	meta.engine_path = godot::String(p_path);
	meta.payload_key = meta.engine_path;
	meta.width = 256;
	meta.height = 4;
	meta.mip_count = 1;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = true;
	return meta;
}

godot::PackedByteArray make_budget_data(uint8_t p_seed) {
	// 256x4 RGBA8: row bytes 1024 (already 256-aligned) -> footprint 4096, so
	// build_texture()'s unpad loop is a 1:1 copy.
	godot::PackedByteArray data;
	data.resize(4096);
	uint8_t *w = data.ptrw();
	for (int i = 0; i < 4096; ++i) {
		w[i] = static_cast<uint8_t>((i * 7 + p_seed) & 0xFF);
	}
	return data;
}

godot::DSTextureCache *make_budget_cache(::gdextest::TestContext &ctx, bool p_enabled) {
	// Constructed per test on purpose: the ctor installs the static singleton and
	// the dtor nulls it, and both prewarm entry points consult the singleton.
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(p_enabled);
	cache->clear();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});
	return cache;
}

} // namespace

GDEX_TEST_T(preloader_budget, poll_slice_honors_max_items, TAG_UNIT) {
	godot::DSTextureCache *cache = make_budget_cache(ctx, true);
	const uint64_t tag = 0x7FFF0137ULL;

	godot::PreloaderUnpackTest::inject_terminal_cpu_entry(tag, make_budget_payload("user://gdextest_budget_a.png"), make_budget_data(11));
	godot::PreloaderUnpackTest::inject_terminal_cpu_entry(tag, make_budget_payload("user://gdextest_budget_b.png"), make_budget_data(29));
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 2);

	// max_items=1: exactly one entry per call, second call finishes the table.
	GDEX_EXPECT_EQ(cache->poll_completed(tag, 1, 0), 1);
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 1);
	GDEX_EXPECT_EQ(cache->poll_completed(tag, 1, 0), 1);
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 0);

	// Cache enabled: both entries were really built and stored.
	GDEX_EXPECT_EQ(cache->get_cached_count(), 2);
	GDEX_EXPECT_TRUE(cache->get_cached("user://gdextest_budget_a.png").is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached("user://gdextest_budget_b.png").is_valid());
}

// An overlapping prewarm dedup probe against an unconsumed cached entry must
// not clear prewarm_origin: collect_prewarm_payloads() is a residency check,
// not a consumption. get_cached_texture() would clear the protection and let
// the waiting batch be evicted by retention pressure / shrink later batches.
GDEX_TEST_T(preloader_budget, collect_dedup_preserves_cached_prewarm_origin, TAG_UNIT) {
	godot::DSTextureCache *cache = make_budget_cache(ctx, true);
	cache->set_max_entries(2);
	cache->set_max_vram_mb(0);

	godot::Ref<godot::Image> img = godot::Image::create_empty(4, 4, false, godot::Image::FORMAT_RGBA8);
	img->fill(godot::Color(0.25f, 0.5f, 0.75f, 1.0f));
	godot::Ref<godot::Texture2D> tex = godot::ImageTexture::create_from_image(img);
	const godot::String path("res://gdextest_collect_dedup_prewarm.png");
	GDEX_ASSERT_TRUE(cache->store(path, tex, godot::DSTextureCache::CACHE_MODE_REUSE,
			godot::String(), true, 1024ULL));
	tex.unref();

	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_prewarm_budget().max_new_entries), static_cast<int64_t>(1));

	godot::PackedStringArray paths;
	paths.push_back(path);
	int skipped_cached = 0;
	int skipped_unresolvable = 0;
	const int collected = godot::PreloaderUnpackTest::collect_prewarm_payloads(
			paths, skipped_cached, skipped_unresolvable);
	GDEX_EXPECT_EQ(static_cast<int64_t>(collected), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(skipped_cached), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(skipped_unresolvable), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_prewarm_budget().max_new_entries), static_cast<int64_t>(1));
}

// The discriminating case for the store count: with the cache DISABLED every
// store is refused, so a refusal must consume an entry without being counted.
GDEX_TEST_T(preloader_budget, refused_stores_consume_budget_but_do_not_count, TAG_UNIT) {
	godot::DSTextureCache *cache = make_budget_cache(ctx, false);
	const uint64_t tag = 0x7FFF0138ULL;

	godot::PreloaderUnpackTest::inject_terminal_cpu_entry(tag, make_budget_payload("user://gdextest_budget_c.png"), make_budget_data(3));
	godot::PreloaderUnpackTest::inject_terminal_cpu_entry(tag, make_budget_payload("user://gdextest_budget_d.png"), make_budget_data(5));
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 2);

	// Consumed one, stored none. Pre-#0136 code returned 1 here (it counted the
	// refused store), which is exactly the regression this pins.
	GDEX_EXPECT_EQ(cache->poll_completed(tag, 1, 0), 0);
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 1);
	GDEX_EXPECT_EQ(cache->poll_completed(tag, 1, 0), 0);
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 0);
	GDEX_EXPECT_EQ(cache->get_cached_count(), 0);
}

// max_items=0 leaves only the byte budget to bound the slice. The GPU-failed
// entry stores nothing but still charges its estimated size, so a `stored`-gated
// budget would consume the following entry in the same call.
GDEX_TEST_T(preloader_budget, unstored_entry_still_charges_the_byte_budget, TAG_UNIT) {
	godot::DSTextureCache *cache = make_budget_cache(ctx, false);
	const uint64_t tag = 0x7FFF0139ULL;

	godot::DSPreloader::Payload expensive = make_budget_payload("user://gdextest_budget_e.png");
	// estimate_payload_bytes() sums mip_uncompressed_sizes for v2 payloads; one
	// entry of exactly the 64 MiB slice cap is enough and allocates nothing.
	expensive.mip_uncompressed_sizes.push_back(64 * 1024 * 1024);
	godot::PreloaderUnpackTest::inject_gpu_failed_entry(tag, expensive);
	godot::PreloaderUnpackTest::inject_terminal_cpu_entry(tag, make_budget_payload("user://gdextest_budget_f.png"), make_budget_data(7));
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 2);

	// Nothing is stored (cache disabled), so only `processed` can stop the slice.
	GDEX_EXPECT_EQ(cache->poll_completed(tag, 0, 0), 0);
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 1);
	GDEX_EXPECT_EQ(cache->poll_completed(tag, 0, 0), 0);
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(tag), 0);
}

GDEX_TEST_T(preloader_budget, disabled_cache_refuses_both_entry_points, TAG_UNIT) {
	// Skip before asserting: an EXPECT here would record a failure on the very
	// path that means "environment not set up", turning a skip into a red suite.
	if (godot::DSContext::get_singleton() == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable (module init did not run)");
		return;
	}

	godot::DSTextureCache *cache = make_budget_cache(ctx, false);
	const int before_unbuilt = cache->get_unbuilt_prewarm_count(0);
	const int before_pending = cache->get_pending_prewarm_count(0);

	godot::PackedStringArray paths;
	// Deliberately nonexistent: the refusal must fire before payload resolution,
	// so attempting to resolve/read this path would be a defect.
	paths.append(godot::String("user://gdextest_prewarm_refused.dstex"));

	GDEX_EXPECT_EQ(cache->prewarm_async(paths), static_cast<uint64_t>(0));
	GDEX_EXPECT_EQ(cache->prewarm_gpu_async(paths, 16, true), static_cast<uint64_t>(0));

	// Nothing queued, nothing pending, nothing resident: no work was started.
	GDEX_EXPECT_EQ(cache->get_unbuilt_prewarm_count(0), before_unbuilt);
	GDEX_EXPECT_EQ(cache->get_pending_prewarm_count(0), before_pending);
	GDEX_EXPECT_EQ(cache->get_cached_count(), 0);
}

// --- Header/payload validation parity --------------------------------------
//
// Gate A parity: prewarm must not admit a .dstex that the format layer, the
// archive reader or the Win32 enqueue path already refuse. DSTex::read_header()
// is the oracle used below: it is the exact predicate ResourceLoader.load()
// runs for a direct .dstex file, and it is cheap to call from a test.
//
// Fixtures are WRITER-PRODUCED then patched. DSTex::write_to_file() emits a
// valid v2 file, and each case rewrites exactly one field in a byte copy, so
// magic/format/mip-table/alignment stay valid and a rejection is attributable
// to the patched field instead of to a malformed fixture. Every rejection case
// also asserts its unpatched base is still accepted, so an implementation that
// simply rejects everything cannot pass.

namespace {

const char *const kValidBase1 = "user://gdex_validation_valid_1mip.dstex";
const char *const kValidBase7 = "user://gdex_validation_valid_7mip.dstex";
const char *const kPatchDim = "user://gdex_validation_patch_dim.dstex";
const char *const kPatchFootprint = "user://gdex_validation_patch_footprint.dstex";
const char *const kPatchMipSum = "user://gdex_validation_patch_mipsum.dstex";
const char *const kPatchChunkCap = "user://gdex_validation_patch_chunkcap.dstex";
const char *const kPatchV3Footprint = "user://gdex_validation_patch_v3footprint.dstex";
const char *const kPatchV3Offset = "user://gdex_validation_patch_v3offset.dstex";

// 64x64 RGBA8: base row is 256 B (already pitch-aligned), base mip 16 KiB.
constexpr int kBaseWidth = 64;
constexpr int kBaseHeight = 64;
constexpr int kBaseMips = 7;
// Full-chain footprint total: 16384+8192+4096+2048+1024+512+256.
constexpr uint64_t kBase7Footprint = 32512ULL;
// The footprint clause is width*height*32 (131072 here) plus the row-padding
// allowance the writer needs (512 * height = 32768), so 163840 is the limit;
// 400000 exceeds it while staying far below both the 512 MiB total-bytes cap
// and UINT32_MAX.
constexpr uint64_t kOverFootprint = 400000ULL;
// 7 x 132 MiB = 924 MiB: above the 512 MiB aggregate cap, and small enough that
// a pre-fix build allocates it without endangering the runner.
constexpr uint32_t kMipUncompressed = 132u * 1024u * 1024u;

godot::PackedByteArray make_chain_data(int p_mips) {
	godot::PackedByteArray data;
	for (int i = 0; i < p_mips; ++i) {
		const int dim = std::max(1, kBaseWidth >> i);
		godot::Ref<godot::Image> mip = godot::Image::create(dim, dim, false, godot::Image::FORMAT_RGBA8);
		mip->fill(godot::Color(0.2f, 0.4f, 0.6f, 1.0f));
		data.append_array(mip->get_data());
	}
	return data;
}

bool write_valid_base(const char *p_path, int p_mips) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	return dstex->write_to_file(godot::String(p_path), make_chain_data(p_mips), kBaseWidth,
			kBaseHeight, godot::Image::FORMAT_RGBA8, p_mips, 9) == godot::OK;
}

godot::PackedByteArray read_bytes(const char *p_path) {
	godot::Ref<godot::FileAccess> file = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::READ);
	if (file.is_null() || !file->is_open()) {
		return godot::PackedByteArray();
	}
	godot::PackedByteArray bytes = file->get_buffer(static_cast<int64_t>(file->get_length()));
	file->close();
	return bytes;
}

bool write_bytes(const char *p_path, const godot::PackedByteArray &p_bytes) {
	godot::Ref<godot::FileAccess> file = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::WRITE);
	if (file.is_null() || !file->is_open()) {
		return false;
	}
	file->store_buffer(p_bytes);
	// store_buffer() returns void in godot-cpp; the error is only observable here.
	const bool ok = file->get_error() == godot::OK;
	file->close();
	return ok;
}

void put_u32(godot::PackedByteArray &r_bytes, int64_t p_offset, uint32_t p_value) {
	memcpy(r_bytes.ptrw() + p_offset, &p_value, sizeof(p_value));
}

void put_u64(godot::PackedByteArray &r_bytes, int64_t p_offset, uint64_t p_value) {
	memcpy(r_bytes.ptrw() + p_offset, &p_value, sizeof(p_value));
}

uint32_t get_u32(const godot::PackedByteArray &p_bytes, int64_t p_offset) {
	uint32_t value = 0;
	memcpy(&value, p_bytes.ptr() + p_offset, sizeof(value));
	return value;
}

// Registers deletion for every fixture path. Register this BEFORE constructing
// the cache in integration cases: teardowns run LIFO, and the texture cache must
// be torn down before its request paths are removed from disk.
void track_cleanup(::gdextest::TestContext &ctx, std::initializer_list<const char *> p_paths) {
	for (const char *p : p_paths) {
		const godot::String path(p);
		ctx.add_teardown([path]() {
			godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
			if (ps != nullptr) {
				godot::DirAccess::remove_absolute(ps->globalize_path(path));
			}
		});
	}
}

godot::Dictionary loader_header(const char *p_path) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	return dstex->read_header(godot::String(p_path));
}

} // namespace

GDEX_TEST_T(preloader_validation, header_dimension_bound_rejected, TAG_UNIT) {
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase1, 1));
	track_cleanup(ctx, { kValidBase1, kPatchDim });

	godot::PackedByteArray bytes = read_bytes(kValidBase1);
	GDEX_ASSERT_FALSE(bytes.is_empty());
	put_u32(bytes, 8, 65535u); // width; leaves height/original_size untouched
	GDEX_ASSERT_TRUE(write_bytes(kPatchDim, bytes));

	// Fixture isolation: the unpatched base parses.
	godot::DSPreloader::PayloadHeader base_header;
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::read_header(godot::String(kValidBase1), base_header));
	GDEX_EXPECT_EQ(base_header.width, static_cast<uint32_t>(kBaseWidth));

	// The loader's own predicate rejects the same bytes.
	GDEX_EXPECT_TRUE(loader_header(kPatchDim).is_empty());

	godot::DSPreloader::PayloadHeader patched_header;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::read_header(godot::String(kPatchDim), patched_header));
}

GDEX_TEST_T(preloader_validation, header_footprint_bound_rejected, TAG_UNIT) {
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase1, 1));
	track_cleanup(ctx, { kValidBase1, kPatchFootprint });

	godot::PackedByteArray bytes = read_bytes(kValidBase1);
	GDEX_ASSERT_FALSE(bytes.is_empty());
	put_u64(bytes, 24, kOverFootprint); // original_size
	GDEX_ASSERT_TRUE(write_bytes(kPatchFootprint, bytes));

	godot::DSPreloader::PayloadHeader base_header;
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::read_header(godot::String(kValidBase1), base_header));
	GDEX_EXPECT_EQ(base_header.original_size, 16384ULL);

	GDEX_EXPECT_TRUE(loader_header(kPatchFootprint).is_empty());

	godot::DSPreloader::PayloadHeader patched_header;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::read_header(godot::String(kPatchFootprint), patched_header));
}

GDEX_TEST_T(preloader_validation, v2_mip_sums_must_match_header, TAG_UNIT) {
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase7, kBaseMips));
	track_cleanup(ctx, { kValidBase7, kPatchMipSum });

	godot::PackedByteArray bytes = read_bytes(kValidBase7);
	GDEX_ASSERT_FALSE(bytes.is_empty());
	const uint32_t mip_count = get_u32(bytes, 20);
	GDEX_ASSERT_EQ(mip_count, static_cast<uint32_t>(kBaseMips));
	for (uint32_t i = 0; i < mip_count; ++i) {
		put_u32(bytes, static_cast<int64_t>(48 + i * 24 + 12), kMipUncompressed);
	}
	GDEX_ASSERT_TRUE(write_bytes(kPatchMipSum, bytes));

	// Header totals are untouched and sane; only the mip table contradicts them.
	godot::DSPreloader::PayloadHeader base_header;
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::read_header(godot::String(kValidBase7), base_header));
	GDEX_EXPECT_EQ(base_header.original_size, kBase7Footprint);

	godot::DSPreloader::PayloadHeader patched_header;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::read_header(godot::String(kPatchMipSum), patched_header));

	// The same construction through the payload gate: a header that is sane on
	// its own but whose mip footprints sum to 7 x 132 MiB = 924 MiB.
	godot::DSPreloader::Payload payload;
	payload.engine_path = godot::String("user://gdex_validation_synthetic.png");
	payload.payload_key = payload.engine_path;
	payload.width = static_cast<uint32_t>(kBaseWidth);
	payload.height = static_cast<uint32_t>(kBaseHeight);
	payload.mip_count = static_cast<uint32_t>(kBaseMips);
	payload.pixel_format = static_cast<uint32_t>(godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8));
	payload.original_size = kBase7Footprint;
	payload.compressed_size = base_header.compressed_size;
	payload.is_v2 = true;
	for (int i = 0; i < kBaseMips; ++i) {
		payload.mip_offsets.push_back(static_cast<int64_t>(i) * 4);
		payload.mip_sizes.push_back(4);
		payload.mip_uncompressed_sizes.push_back(static_cast<int32_t>(kMipUncompressed));
		payload.mip_row_pitches.push_back(256);
	}
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::validate(payload));
}

static godot::PackedByteArray make_v3_from_base(const godot::PackedByteArray &p_v2_bytes, uint64_t p_capabilities, uint32_t p_chunk_count = 1) {
	godot::PackedByteArray v3_bytes;
	v3_bytes.resize(p_v2_bytes.size() + 16);
	std::memcpy(v3_bytes.ptrw(), p_v2_bytes.ptr(), 48);
	std::memset(v3_bytes.ptrw() + 48, 0, 16);
	std::memcpy(v3_bytes.ptrw() + 64, p_v2_bytes.ptr() + 48, p_v2_bytes.size() - 48);
	put_u32(v3_bytes, 4, 3);
	put_u64(v3_bytes, 40, p_capabilities);
	put_u32(v3_bytes, 64 + 20, p_chunk_count);
	return v3_bytes;
}

GDEX_TEST_T(preloader_validation, v3_chunked_capability_without_chunked_mip_rejected, TAG_UNIT) {
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase1, 1));
	track_cleanup(ctx, { kValidBase1, kPatchChunkCap });

	godot::PackedByteArray bytes = make_v3_from_base(read_bytes(kValidBase1), static_cast<uint64_t>(godot::DSCompressionFormat::GDEFLATE) | godot::DSTEX_CAP_CHUNKED, 1);
	GDEX_ASSERT_TRUE(write_bytes(kPatchChunkCap, bytes));

	godot::DSPreloader::PayloadHeader base_header;
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::read_header(godot::String(kValidBase1), base_header));

	godot::DSPreloader::PayloadHeader patched_header;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::read_header(godot::String(kPatchChunkCap), patched_header));
}

GDEX_TEST_T(preloader_validation, v3_mip_footprint_mismatch_rejected, TAG_UNIT) {
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase1, 1));
	track_cleanup(ctx, { kValidBase1, kPatchV3Footprint });

	godot::PackedByteArray bytes = make_v3_from_base(read_bytes(kValidBase1), static_cast<uint64_t>(godot::DSCompressionFormat::GDEFLATE), 1);
	put_u64(bytes, 24, 512);    // header original_size
	put_u32(bytes, 64 + 12, 512); // mip uncompressed_size; sums still match
	GDEX_ASSERT_TRUE(write_bytes(kPatchV3Footprint, bytes));

	godot::DSPreloader::PayloadHeader patched_header;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::read_header(godot::String(kPatchV3Footprint), patched_header));
}

GDEX_TEST_T(preloader_validation, v3_mip_offset_inside_tables_rejected, TAG_UNIT) {
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase1, 1));
	track_cleanup(ctx, { kValidBase1, kPatchV3Offset });

	godot::PackedByteArray bytes = make_v3_from_base(read_bytes(kValidBase1), static_cast<uint64_t>(godot::DSCompressionFormat::GDEFLATE), 1);
	put_u64(bytes, 64, 0); // mip offset aliases the header
	GDEX_ASSERT_TRUE(write_bytes(kPatchV3Offset, bytes));

	godot::DSPreloader::PayloadHeader patched_header;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::read_header(godot::String(kPatchV3Offset), patched_header));
}

GDEX_TEST_T(preloader_validation, validate_rejects_oversized_payload, TAG_UNIT) {
	// 64x4 RGBA8: width*height*32 = 8192, and 16384 exceeds it while staying
	// under both the 512 MiB total cap and UINT32_MAX, so only the footprint
	// clause can reject this - in the v1 branch and in the v2 branch alike.
	godot::DSPreloader::Payload v1;
	v1.engine_path = godot::String("user://gdex_validation_v1.png");
	v1.payload_key = v1.engine_path;
	v1.width = 64;
	v1.height = 4;
	v1.mip_count = 1;
	v1.pixel_format = static_cast<uint32_t>(godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8));
	v1.original_size = 16384;
	v1.compressed_size = 1024;
	v1.is_v2 = false;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::validate(v1));

	godot::DSPreloader::Payload v2 = v1;
	v2.is_v2 = true;
	v2.mip_offsets.push_back(0);
	v2.mip_sizes.push_back(1024);
	v2.mip_uncompressed_sizes.push_back(16384);
	v2.mip_row_pitches.push_back(256);
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::validate(v2));
}

GDEX_TEST_T(preloader_validation, writer_output_still_accepted, TAG_UNIT) {
	// Anti-"reject everything" control: everything the writer emits must keep
	// passing all three predicates, or the change is a regression, not a fix.
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase1, 1));
	GDEX_ASSERT_TRUE(write_valid_base(kValidBase7, kBaseMips));
	track_cleanup(ctx, { kValidBase1, kValidBase7 });

	const char *const paths[2] = { kValidBase1, kValidBase7 };
	const int expected_mips[2] = { 1, kBaseMips };
	for (int i = 0; i < 2; ++i) {
		godot::DSPreloader::PayloadHeader header;
		GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::read_header(godot::String(paths[i]), header));
		GDEX_EXPECT_EQ(static_cast<int>(header.mip_count), expected_mips[i]);
		GDEX_EXPECT_TRUE(loader_header(paths[i]).size() > 0);

		godot::DSPreloader::Payload payload;
		GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::resolve(godot::String(paths[i]), payload));
		GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::validate(payload));
	}
}

GDEX_TEST_T(preloader_validation, payload_offset_matches_mip_table, TAG_UNIT) {
	// data_offset is the request offset the standalone prewarm uses, so it must be
	// the mip table's first payload byte. Enumerated over every mip count the
	// writer can produce from a 64x64 base, in both file layouts, so the claim
	// cannot hold for one shape and fail for another.
	const char *const kV2 = "user://gdex_offset_probe_v2.dstex";
	const char *const kV3 = "user://gdex_offset_probe_v3.dstex";
	track_cleanup(ctx, { kV2, kV3 });

	const char *const paths[2] = { kV2, kV3 };
	const int64_t expected_version[2] = { 2, 3 };
	int failing_shapes = 0;

	for (int mips = 1; mips <= 7; ++mips) {
		godot::Ref<godot::DSTex> writer;
		writer.instantiate();
		GDEX_ASSERT_EQ((int64_t)writer->write_to_file(godot::String(kV2), make_chain_data(mips),
							   kBaseWidth, kBaseHeight, godot::Image::FORMAT_RGBA8, mips, 1),
				(int64_t)godot::OK);
		GDEX_ASSERT_EQ((int64_t)writer->write_to_file(godot::String(kV3), make_chain_data(mips),
							   kBaseWidth, kBaseHeight, godot::Image::FORMAT_RGBA8, mips, 1,
							   false, false, kBaseWidth - 4, kBaseHeight - 8),
				(int64_t)godot::OK);

		for (int v = 0; v < 2; ++v) {
			godot::Dictionary dict = loader_header(paths[v]);
			GDEX_EXPECT_EQ((int64_t)dict["version"], expected_version[v]);
			const godot::PackedInt64Array table_offsets = dict["mip_offsets"];
			GDEX_ASSERT_EQ(table_offsets.size(), (int64_t)mips);

			godot::DSPreloader::PayloadHeader header;
			GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::read_header(godot::String(paths[v]), header));

			godot::DSPreloader::Payload payload;
			GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::payload_from_header(godot::String(paths[v]), godot::String(paths[v]), header, payload));

			const int64_t aligned = (int64_t)payload.data_offset;
			GDEX_EXPECT_EQ(aligned, table_offsets[0]);
			GDEX_EXPECT_EQ(aligned % 512, (int64_t)0);
			if (aligned != table_offsets[0]) {
				failing_shapes++;
			}
			godot::UtilityFunctions::print(godot::String("p2: mips=") + godot::String::num_int64(mips) +
					" version=" + godot::String::num_int64(expected_version[v]) +
					" data_offset=" + godot::String::num_int64(aligned) +
					" first_mip=" + godot::String::num_int64(table_offsets[0]));
		}
	}

	godot::UtilityFunctions::print(godot::String("p2: shapes_mismatched=") + godot::String::num_int64(failing_shapes));
	GDEX_EXPECT_EQ(failing_shapes, 0);
}

GDEX_TEST_T(preloader_validation, oversized_dstex_not_tracked, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable (module init did not run)");
		return;
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("initialize_ds() failed on this host");
		return;
	}

	GDEX_ASSERT_TRUE(write_valid_base(kValidBase1, 1));
	// Registered before the cache: teardowns run LIFO, so the cache (and its
	// request paths) is torn down before these files are removed from disk.
	track_cleanup(ctx, { kValidBase1, kPatchDim });

	godot::PackedByteArray bytes = read_bytes(kValidBase1);
	GDEX_ASSERT_FALSE(bytes.is_empty());
	put_u32(bytes, 8, 65535u);
	GDEX_ASSERT_TRUE(write_bytes(kPatchDim, bytes));

	// No ResourceLoader.load() on this path: loading populates DSTextureCache and
	// makes the following prewarm a cache hit, which would report (0, 0) for a
	// reason unrelated to validation.
	godot::DSTextureCache *cache = make_budget_cache(ctx, true);

	godot::PackedStringArray paths;
	paths.append(godot::String(kPatchDim));
	const uint64_t tag = cache->prewarm_async(paths);
	GDEX_EXPECT_GT(tag, static_cast<uint64_t>(0));

	// 0 tracked requests: the file was refused before any destination buffer or
	// stream request was created.
	const godot::Vector2i progress = ds->get_prewarm_progress(tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.y), static_cast<int64_t>(0));
	GDEX_EXPECT_TRUE(ds->is_prewarm_complete(tag));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_pending_prewarm_count(tag)), static_cast<int64_t>(0));

	ds->cancel_prewarm(tag);
}

namespace {
constexpr const char *kParityBptc = "user://importer_parity_bptc.dstex";
constexpr const char *kParityGuard = "user://importer_parity_guard.dstex";
} // namespace

GDEX_TEST(preloader_validation, bptc_round_trip) {
	godot::Ref<godot::Image> image = godot::Image::create(64, 64, false, godot::Image::FORMAT_RGBA8);
	GDEX_ASSERT_TRUE(image.is_valid());
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			image->set_pixel(x, y, godot::Color(float(x) / 63.0f, float(y) / 63.0f, 0.25f, 1.0f));
		}
	}
	GDEX_ASSERT_EQ(static_cast<int64_t>(image->generate_mipmaps()), static_cast<int64_t>(godot::OK));

	godot::Error compress_error = image->compress(godot::Image::COMPRESS_BPTC, godot::Image::COMPRESS_SOURCE_SRGB);
	if (compress_error == godot::ERR_UNAVAILABLE) {
		GDEX_SKIP("BPTC encoder unavailable (editor build without cvtt)");
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(compress_error), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_TRUE(image->is_compressed());
	GDEX_EXPECT_EQ(static_cast<int64_t>(image->get_format()), static_cast<int64_t>(godot::Image::FORMAT_BPTC_RGBA));

	track_cleanup(ctx, { kParityBptc });

	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	const int mip_count = image->get_mipmap_count() + 1;
	GDEX_EXPECT_EQ(static_cast<int64_t>(dstex->write_to_file(godot::String(kParityBptc), image->get_data(),
			image->get_width(), image->get_height(), image->get_format(), mip_count, 1, true, false)),
			static_cast<int64_t>(godot::OK));

	const godot::Dictionary header = dstex->read_header(godot::String(kParityBptc));
	GDEX_EXPECT_FALSE(header.is_empty());
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header["pixel_format"])),
			static_cast<int64_t>(godot::RenderingDevice::DATA_FORMAT_BC7_SRGB_BLOCK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header["mip_count"])), static_cast<int64_t>(mip_count));

	uint64_t expected_footprint = 0;
	uint32_t width = static_cast<uint32_t>(image->get_width());
	uint32_t height = static_cast<uint32_t>(image->get_height());
	for (int i = 0; i < mip_count; i++) {
		const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(width, height, godot::Image::FORMAT_BPTC_RGBA);
		expected_footprint += layout.footprint_size;
		width = width > 1 ? width / 2 : 1;
		height = height > 1 ? height / 2 : 1;
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(header["original_size"]), static_cast<int64_t>(expected_footprint));
}

GDEX_TEST(preloader_validation, writer_guard) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	track_cleanup(ctx, { kParityGuard });

	godot::PackedByteArray tiny;
	tiny.push_back(0);

	GDEX_EXPECT_EQ(static_cast<int64_t>(dstex->write_to_file(godot::String(kParityGuard), tiny, 16385, 1,
			godot::Image::FORMAT_R8, 1, 1)),
			static_cast<int64_t>(godot::ERR_INVALID_DATA));

	// 16384x16384 RGBA8 is a 1 GiB footprint, over DSTEX_MAX_TOTAL_BYTES. The
	// guard runs after the layout pass and before the raw-size comparison, so a
	// 1-byte payload is enough to prove the rejection without allocating 1 GiB.
	GDEX_EXPECT_EQ(static_cast<int64_t>(dstex->write_to_file(godot::String(kParityGuard), tiny, 16384, 16384,
			godot::Image::FORMAT_RGBA8, 1, 1)),
			static_cast<int64_t>(godot::ERR_INVALID_DATA));

	godot::PackedByteArray small;
	small.resize(8 * 8);
	uint8_t *small_ptr = small.ptrw();
	memset(small_ptr, 0x5A, 8 * 8);
	GDEX_EXPECT_EQ(static_cast<int64_t>(dstex->write_to_file(godot::String(kParityGuard), small, 8, 8,
			godot::Image::FORMAT_R8, 1, 1)),
			static_cast<int64_t>(godot::OK));
}

// The memory prewarm path must carry the container's codec. A NONE payload
// (written when GDeflate loses to the raw footprint) labelled as GDeflate is
// exactly what makes the uncompressed fallback unloadable.
GDEX_TEST(preloader_unpack, none_v2_payload_expands_to_none_requests) {
	godot::DSPreloader::Payload meta;
	meta.engine_path = "res://test_none_v2.png";
	meta.file_path = "user://test_none_v2.dstex";
	meta.width = 64;
	meta.height = 64;
	meta.mip_count = 1;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = true;
	meta.original_size = 64 * 64 * 4;
	meta.compressed_size = 64 * 64 * 4;
	meta.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::NONE);
	meta.data_offset = 512;
	meta.mip_offsets.push_back(512);
	meta.mip_sizes.push_back(64 * 64 * 4);
	meta.mip_uncompressed_sizes.push_back(64 * 64 * 4);
	meta.mip_row_pitches.push_back(64 * 4);

	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::validate(meta));
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(meta, 7, requests));
	GDEX_ASSERT_EQ(requests.size(), 1);
	GDEX_EXPECT_EQ(static_cast<int>(requests[0]->get_compression_format()),
			static_cast<int>(godot::DSRequest::COMPRESSION_NONE));
	GDEX_EXPECT_EQ(static_cast<int64_t>(requests[0]->get_size()), static_cast<int64_t>(64 * 64 * 4));
	GDEX_EXPECT_EQ(static_cast<int64_t>(requests[0]->get_uncompressed_size()), static_cast<int64_t>(64 * 64 * 4));
	GDEX_EXPECT_EQ(static_cast<int64_t>(requests[0]->get_offset()), static_cast<int64_t>(512));

	// Positive control: the same payload declared as GDeflate stays GDeflate.
	meta.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::GDEFLATE);
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::validate(meta));
	requests.clear();
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(meta, 7, requests));
	GDEX_ASSERT_EQ(requests.size(), 1);
	GDEX_EXPECT_EQ(static_cast<int>(requests[0]->get_compression_format()),
			static_cast<int>(godot::DSRequest::COMPRESSION_GDEFLATE));
}

GDEX_TEST(preloader_unpack, none_v1_payload_expands_to_none_request) {
	godot::DSPreloader::Payload meta;
	meta.engine_path = "res://test_none_v1.png";
	meta.file_path = "user://test_none_v1.dstex";
	meta.width = 64;
	meta.height = 64;
	meta.mip_count = 1;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = false;
	meta.data_offset = 28;
	meta.original_size = 64 * 64 * 4;
	meta.compressed_size = 64 * 64 * 4;
	meta.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::NONE);

	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::validate(meta));
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(meta, 8, requests));
	GDEX_ASSERT_EQ(requests.size(), 1);
	GDEX_EXPECT_EQ(static_cast<int>(requests[0]->get_compression_format()),
			static_cast<int>(godot::DSRequest::COMPRESSION_NONE));
	GDEX_EXPECT_EQ(static_cast<int64_t>(requests[0]->get_offset()), static_cast<int64_t>(28));
}

// A v3 .dstex whose chunk table the validated parser rejects is not an
// unchunked file: the mip table already stores the first chunk offset and the
// summed chunk sizes, so a "downgraded" payload would pass validate_payload()
// and stage concatenated per-chunk streams as one whole-mip request. The
// preloader must fail closed, and must remember the failure so a repeat
// prewarm costs one stat and no open.
GDEX_TEST_T(preloader_validation, corrupt_chunk_table_fails_closed, TAG_UNIT) {
	const char *const kValid = "user://gdex_chunk_valid.dstex";
	const char *const kCorrupt = "user://gdex_chunk_corrupt.dstex";
	track_cleanup(ctx, { kValid, kCorrupt });

	// 64x64 RGBA8 with 4 KiB chunks: row_pitch 256 => 16 rows per chunk => 4
	// chunks, so a real chunk table follows the single mip entry.
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	GDEX_ASSERT_EQ((int64_t)writer->write_to_file(godot::String(kValid), make_chain_data(1),
						   kBaseWidth, kBaseHeight, godot::Image::FORMAT_RGBA8, 1, 9,
						   false, false, 0, 0, 0, 4),
			(int64_t)godot::OK);

	// Fixture isolation: the unpatched file is chunked and parses.
	const godot::Dictionary valid_header = loader_header(kValid);
	GDEX_ASSERT_TRUE(!valid_header.is_empty());
	GDEX_ASSERT_TRUE(static_cast<bool>(valid_header["chunked"]));
	const godot::PackedInt32Array valid_counts = valid_header["mip_chunk_counts"];
	GDEX_ASSERT_EQ((int64_t)valid_counts[0], (int64_t)4);

	// Chunk table = v3 header + one 24-byte mip entry; each DSChunkEntry is
	// offset(u64) / compressed_size(u32) / uncompressed_size(u32).
	const int64_t chunk_table = (int64_t)sizeof(godot::DSTexHeaderV3) + (int64_t)sizeof(godot::DSTexMipEntryV2);
	godot::PackedByteArray bytes = read_bytes(kValid);
	GDEX_ASSERT_TRUE(bytes.size() > chunk_table + 16);
	put_u32(bytes, chunk_table + 12, 0); // entry[0].uncompressed_size
	GDEX_ASSERT_TRUE(write_bytes(kCorrupt, bytes));

	// The strict parser rejects the patched bytes, so the failure is the chunk
	// table's, not the header's.
	GDEX_EXPECT_TRUE(loader_header(kCorrupt).is_empty());

	// The two-phase split itself: the fast header path still accepts the file.
	godot::DSPreloader::PayloadHeader fast;
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::read_header(godot::String(kCorrupt), fast));
	GDEX_EXPECT_TRUE(fast.chunked);

	// Resolution must fail closed and hand back no payload at all.
	godot::DSPreloader::Payload payload;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::resolve(godot::String(kCorrupt), payload));
	GDEX_EXPECT_EQ((int64_t)payload.mip_count, (int64_t)0);
	GDEX_EXPECT_FALSE(payload.chunked);

	// The rejection must be remembered as a failure entry, not a positive one.
	godot::DSPreloader::PayloadHeader cached;
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::cached_header(godot::String(kCorrupt), cached));
	GDEX_EXPECT_TRUE(cached.open_failed);

	// Second resolve is served by that entry: still false, still empty.
	godot::DSPreloader::Payload again;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::resolve(godot::String(kCorrupt), again));
	GDEX_EXPECT_EQ((int64_t)again.mip_count, (int64_t)0);
}

GDEX_TEST_T(preloader, gpu_chunk_planner_enforces_caps_without_splitting_textures, TAG_UNIT) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// #0265: the per-callback GPU prewarm budget (item count, request count and
	// 16 MiB of estimated payload) is decided by a pure planner, so the contract
	// is assertable without a device, a queue or a fixture: whole textures are
	// never split, a chunk closes before it would exceed a cap, and one oversized
	// texture rides alone instead of wedging the queue behind it.
	constexpr int64_t kMiB = 1024 * 1024;
	constexpr int64_t kByteCap = 16 * kMiB;

	struct PlannedChunk {
		int64_t items = 0;
		int64_t requests = 0;
		int64_t bytes = 0;
	};

	auto ones = [](int p_count) {
		godot::PackedInt32Array values;
		for (int i = 0; i < p_count; i++) {
			values.push_back(1);
		}
		return values;
	};
	auto plan = [](const godot::PackedInt32Array &p_requests, const godot::PackedInt64Array &p_bytes,
					   int p_item_cap, int p_request_cap, int64_t p_byte_cap) {
		std::vector<PlannedChunk> chunks;
		const godot::Array planned = godot::DSPreloader::_debug_plan_gpu_chunk_slices_for_testing(
				p_requests, p_bytes, p_item_cap, p_request_cap, p_byte_cap);
		for (int i = 0; i < planned.size(); i++) {
			const godot::Dictionary chunk = planned[i];
			PlannedChunk entry;
			entry.items = static_cast<int64_t>(chunk.get("items", 0));
			entry.requests = static_cast<int64_t>(chunk.get("requests", 0));
			entry.bytes = static_cast<int64_t>(chunk.get("bytes", 0));
			chunks.push_back(entry);
		}
		return chunks;
	};
	auto bytes_of = [](std::initializer_list<int64_t> p_values) {
		godot::PackedInt64Array values;
		for (int64_t value : p_values) {
			values.push_back(value);
		}
		return values;
	};
	// Every chunk must stay inside the budget unless it is a single oversized
	// texture, and the plan must account for every input item exactly once.
	// (Predicates return bool: GDEX macros need the test's ctx, so they cannot
	// live inside a lambda.)
	auto chunks_inside_budget = [](const std::vector<PlannedChunk> &p_chunks) {
		for (const PlannedChunk &chunk : p_chunks) {
			if (chunk.items <= 0) {
				return false;
			}
			if (!(chunk.bytes <= kByteCap || chunk.items == 1)) {
				return false;
			}
		}
		return true;
	};
	auto planned_item_count = [](const std::vector<PlannedChunk> &p_chunks) {
		int64_t seen = 0;
		for (const PlannedChunk &chunk : p_chunks) {
			seen += chunk.items;
		}
		return seen;
	};

	// Packing: five 4 MiB textures fill one 16 MiB chunk, the fifth starts the next.
	{
		const std::vector<PlannedChunk> chunks = plan(ones(5),
				bytes_of({ 4 * kMiB, 4 * kMiB, 4 * kMiB, 4 * kMiB, 4 * kMiB }), 16, 64, kByteCap);
		GDEX_ASSERT_EQ((int64_t)chunks.size(), (int64_t)2);
		GDEX_EXPECT_EQ(chunks[0].items, (int64_t)4);
		GDEX_EXPECT_EQ(chunks[0].requests, (int64_t)4);
		GDEX_EXPECT_EQ(chunks[0].bytes, 16 * kMiB);
		GDEX_EXPECT_EQ(chunks[1].items, (int64_t)1);
		GDEX_EXPECT_EQ(chunks[1].bytes, 4 * kMiB);
		GDEX_EXPECT_TRUE(chunks_inside_budget(chunks));
		GDEX_EXPECT_EQ(planned_item_count(chunks), (int64_t)5);
	}

	// An oversized texture rides alone and does not swallow its neighbours: it
	// gets its own chunk and the following item starts a fresh one.
	{
		const std::vector<PlannedChunk> chunks = plan(ones(3),
				bytes_of({ 4 * kMiB, 24 * kMiB, 4 * kMiB }), 16, 64, kByteCap);
		GDEX_ASSERT_EQ((int64_t)chunks.size(), (int64_t)3);
		GDEX_EXPECT_EQ(chunks[1].items, (int64_t)1);
		GDEX_EXPECT_EQ(chunks[1].bytes, 24 * kMiB);
		GDEX_EXPECT_EQ(chunks[2].items, (int64_t)1);
		GDEX_EXPECT_EQ(chunks[2].bytes, 4 * kMiB);
		GDEX_EXPECT_TRUE(chunks_inside_budget(chunks));
		GDEX_EXPECT_EQ(planned_item_count(chunks), (int64_t)3);
	}

	// The request cap splits independently of the byte cap: three chunked
	// textures at 40 requests each cannot share a 64-request callback.
	{
		godot::PackedInt32Array requests;
		requests.push_back(40);
		requests.push_back(40);
		requests.push_back(40);
		const std::vector<PlannedChunk> chunks = plan(requests, bytes_of({ kMiB, kMiB, kMiB }), 16, 64, kByteCap);
		GDEX_ASSERT_EQ((int64_t)chunks.size(), (int64_t)3);
		GDEX_EXPECT_EQ(chunks[0].requests, (int64_t)40);
		GDEX_EXPECT_TRUE(chunks_inside_budget(chunks));
		GDEX_EXPECT_EQ(planned_item_count(chunks), (int64_t)3);
	}

	// The item cap still bounds a chunk built from tiny textures that fit on bytes.
	{
		const std::vector<PlannedChunk> chunks = plan(ones(5),
				bytes_of({ kMiB, kMiB, kMiB, kMiB, kMiB }), 2, 64, kByteCap);
		GDEX_ASSERT_EQ((int64_t)chunks.size(), (int64_t)3);
		GDEX_EXPECT_EQ(chunks[0].items, (int64_t)2);
		GDEX_EXPECT_EQ(chunks[1].items, (int64_t)2);
		GDEX_EXPECT_EQ(chunks[2].items, (int64_t)1);
		GDEX_EXPECT_TRUE(chunks_inside_budget(chunks));
		GDEX_EXPECT_EQ(planned_item_count(chunks), (int64_t)5);
	}

	// Nothing to slice and nothing that fits into two chunks both stay sane.
	GDEX_EXPECT_EQ((int64_t)plan(ones(0), bytes_of({}), 16, 64, kByteCap).size(), (int64_t)0);
	{
		const std::vector<PlannedChunk> chunks = plan(ones(3), bytes_of({ kMiB, kMiB, kMiB }), 16, 64, kByteCap);
		GDEX_ASSERT_EQ((int64_t)chunks.size(), (int64_t)1);
		GDEX_EXPECT_EQ(chunks[0].items, (int64_t)3);
		GDEX_EXPECT_EQ(chunks[0].requests, (int64_t)3);
		GDEX_EXPECT_EQ(chunks[0].bytes, 3 * kMiB);
		GDEX_EXPECT_TRUE(chunks_inside_budget(chunks));
		GDEX_EXPECT_EQ(planned_item_count(chunks), (int64_t)3);
	}
#else
	(void)ctx;
	GDEX_SKIP("The GPU chunk-planner seam is compiled out of release builds.");
#endif
}

GDEX_TEST_T(preloader_gpu, one_slice_array_is_not_gpu_eligible, TAG_UNIT) {
	(void)ctx;
	// Godot's TextureLayeredRD rejects TEXTURE_TYPE_2D_ARRAY with one layer,
	// so prewarming such a payload on the GPU would hand out an RID-less wrapper.
	godot::DSPreloader::Payload payload;
	payload.is_v2 = true;
	payload.width = 64;
	payload.height = 64;
	payload.mip_count = 1;
	payload.array_layers = 1;
	payload.pixel_format = static_cast<uint32_t>(godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
	payload.mip_offsets.push_back(512);
	payload.mip_sizes.push_back(16384);
	payload.mip_uncompressed_sizes.push_back(16384);
	// A normal one-layer 2D texture is still eligible.
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(payload));

	// Only the explicitly layered one-slice shape must be rejected.
	payload.layered = true;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(payload));

	payload.array_layers = 2;
	payload.mip_offsets.push_back(2048);
	payload.mip_sizes.push_back(16384);
	payload.mip_uncompressed_sizes.push_back(16384);
	payload.layered = true;
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_gpu_prewarm_eligible(payload));
}

// --- Runtime archive_name changes must reach the async preloader too ------------

namespace {

bool write_renamed_test_dstex(const godot::String &p_path, int p_width) {
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	godot::PackedByteArray data;
	data.resize(p_width * 4 * 4);
	for (int i = 0; i < data.size(); ++i) {
		data[i] = static_cast<uint8_t>(i & 0xFF);
	}
	return writer.is_valid() && writer->write_to_file(p_path, data, p_width, 4,
			godot::Image::FORMAT_RGBA8, 1, 1) == godot::OK;
}

bool build_renamed_test_archive(const godot::String &p_path, const godot::String &p_dstex,
		const godot::String &p_virtual) {
	(void)godot::DirAccess::remove_absolute(p_path);
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	if (builder.is_null() || builder->create(p_path) != godot::OK ||
			builder->add_texture(p_virtual, p_dstex) != godot::OK || builder->finalize() != godot::OK) {
		return false;
	}
	godot::Ref<godot::DSPkg> verify;
	verify.instantiate();
	return verify.is_valid() && verify->open(p_path) == godot::OK && verify->has_texture(p_virtual);
}

void reinit_ds_for_archive_rename() {
	godot::Engine *engine = godot::Engine::get_singleton();
	if (engine == nullptr || !engine->has_singleton(godot::StringName("DSContext"))) {
		return;
	}
	godot::Object *ds = engine->get_singleton(godot::StringName("DSContext"));
	if (ds != nullptr) {
		ds->call(godot::StringName("shutdown_ds"));
		ds->call(godot::StringName("initialize_ds"));
	}
}

} // namespace

GDEX_TEST_T(preloader_archive, runtime_name_change_is_observed, TAG_INTEGRATION) {
	const godot::String default_pkg("res://textures.dspkg");
	const godot::String custom_pkg("res://textures_raw.dspkg");
	const godot::String a_src("user://gdextest_preloader_name_a.dstex");
	const godot::String b_src("user://gdextest_preloader_name_b.dstex");
	const godot::String a_virtual("res://gdextest_preloader_name_a.png");
	const godot::String b_virtual("res://gdextest_preloader_name_b.png");

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const bool had_force = ps != nullptr && ps->has_setting("dsgd_extension/force_archive_resolution");
	const godot::Variant prev_force = had_force ? ps->get_setting("dsgd_extension/force_archive_resolution") : godot::Variant();
	const bool had_name = ps != nullptr && ps->has_setting("dsgd_extension/archive_name");
	const godot::Variant prev_name = had_name ? ps->get_setting("dsgd_extension/archive_name") : godot::Variant();
	if (ps != nullptr) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
		ps->set_setting("dsgd_extension/archive_name", "textures.dspkg");
	}
	ctx.add_teardown([ps, had_force, prev_force, had_name, prev_name, default_pkg, custom_pkg, a_src, b_src]() {
		reinit_ds_for_archive_rename();
		godot::DSPreloader::shutdown();
		(void)godot::DirAccess::remove_absolute(default_pkg);
		(void)godot::DirAccess::remove_absolute(custom_pkg);
		(void)godot::DirAccess::remove_absolute(a_src);
		(void)godot::DirAccess::remove_absolute(b_src);
		if (ps != nullptr) {
			if (had_force) {
				ps->set_setting("dsgd_extension/force_archive_resolution", prev_force);
			} else {
				ps->clear("dsgd_extension/force_archive_resolution");
			}
			if (had_name) {
				ps->set_setting("dsgd_extension/archive_name", prev_name);
			} else {
				ps->clear("dsgd_extension/archive_name");
			}
		}
	});

	if (!write_renamed_test_dstex(a_src, 64) || !write_renamed_test_dstex(b_src, 32) ||
			!build_renamed_test_archive(default_pkg, a_src, a_virtual) ||
			!build_renamed_test_archive(custom_pkg, b_src, b_virtual)) {
		GDEX_ABORT_TEST("renamed archive fixtures failed");
	}

	godot::DSPreloader::Payload first;
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::resolve(a_virtual, first));
	GDEX_EXPECT_EQ(static_cast<int64_t>(first.width), static_cast<int64_t>(64));

	if (ps != nullptr) {
		ps->set_setting("dsgd_extension/archive_name", "textures_raw.dspkg");
	}
	reinit_ds_for_archive_rename();

	godot::DSPreloader::Payload second;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::resolve(a_virtual, second));
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::resolve(b_virtual, second));
	GDEX_EXPECT_EQ(static_cast<int64_t>(second.width), static_cast<int64_t>(32));
}

namespace {

const char *const kZstdGateSource = "user://gdex_zstd_prewarm_gate_src.dstex";
const char *const kZstdGateArchive = "res://gdex_zstd_prewarm_gate.dspkg";
const char *const kZstdGateArchiveName = "gdex_zstd_prewarm_gate.dspkg";
const char *const kZstdGateEntry = "res://gdex_zstd_prewarm_gate.png";

bool build_zstd_prewarm_gate_archive() {
	(void)godot::DirAccess::remove_absolute(godot::String(kZstdGateArchive));
	(void)godot::DirAccess::remove_absolute(godot::String(kZstdGateSource));
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	if (writer.is_null()) {
		return false;
	}
	if (writer->write_to_file(godot::String(kZstdGateSource), make_chain_data(1),
				kBaseWidth, kBaseHeight, godot::Image::FORMAT_RGBA8, 1, 3) != godot::OK) {
		return false;
	}
	const godot::Dictionary src_header = writer->read_header(godot::String(kZstdGateSource));
	if (src_header.is_empty() ||
			static_cast<int>(src_header.get("compression_format", 0)) !=
					static_cast<int>(godot::DSCompressionFormat::GDEFLATE)) {
		return false;
	}
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	if (builder.is_null() ||
			builder->create(godot::String(kZstdGateArchive)) != godot::OK ||
			builder->set_repack_compression_format(
					static_cast<int>(godot::DSCompressionFormat::ZSTD), 3) != godot::OK ||
			builder->add_texture(godot::String(kZstdGateEntry),
					godot::String(kZstdGateSource), src_header) != godot::OK ||
			builder->finalize() != godot::OK) {
		return false;
	}
	godot::Ref<godot::DSPkg> verify;
	verify.instantiate();
	if (verify.is_null() || verify->open(godot::String(kZstdGateArchive)) != godot::OK) {
		return false;
	}
	const godot::Dictionary info = verify->get_entry_info(godot::String(kZstdGateEntry));
	return !info.is_empty() &&
			static_cast<int>(info.get("compression_format", -1)) ==
					static_cast<int>(godot::DSCompressionFormat::ZSTD);
}

} // namespace

GDEX_TEST_T(preloader_gpu, zstd_prewarm_gate_uses_shared_gate, TAG_UNIT) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The Zstd request-path gate seam is DEBUG/DEV only.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		(void)ctx;
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	ctx.add_teardown([ds]() { ds->_debug_set_zstd_request_path_disallowed_for_testing(false); });
	godot::DSPreloader::Payload zstd;
	zstd.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	godot::DSPreloader::Payload gdeflate;
	gdeflate.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::GDEFLATE);

	ds->_debug_set_zstd_request_path_disallowed_for_testing(true);
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::should_skip_unsupported_codec(zstd, ds));
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::should_skip_unsupported_codec(gdeflate, ds));
	ds->_debug_set_zstd_request_path_disallowed_for_testing(false);
	GDEX_EXPECT_EQ(godot::PreloaderUnpackTest::should_skip_unsupported_codec(zstd, ds),
			!ds->is_zstd_request_path_allowed());
#endif
}

GDEX_TEST_T(preloader_validation, zstd_prevalidate_and_expand_stamp, TAG_UNIT) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	(void)ctx;
	GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
	godot::PackedByteArray original;
	original.resize(400);
	for (int64_t i = 0; i < original.size(); ++i) {
		original[i] = static_cast<uint8_t>((i * 41 + 9) & 0xFF);
	}
	godot::PackedByteArray compressed;
	GDEX_ASSERT_EQ(static_cast<int64_t>(godot::zstd_codec::compress(
						   reinterpret_cast<const uint8_t *>(original.ptr()),
						   static_cast<size_t>(original.size()), 3, compressed)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_TRUE(compressed.size() > 0);

	const char *path = "user://gdex_zstd_prevalidate_probe.bin";
	track_cleanup(ctx, { path });
	const int64_t prefix = 16;
	godot::PackedByteArray blob;
	blob.resize(prefix + compressed.size());
	memset(blob.ptrw(), 0, static_cast<size_t>(prefix));
	memcpy(blob.ptrw() + prefix, compressed.ptr(), static_cast<size_t>(compressed.size()));
	GDEX_ASSERT_TRUE(write_bytes(path, blob));

	godot::DSPreloader::Payload payload;
	payload.engine_path = "res://zstd_prevalidate.png";
	payload.payload_key = payload.engine_path;
	payload.file_path = godot::String(path);
	payload.width = 64;
	payload.height = 4;
	payload.mip_count = 1;
	payload.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	payload.is_v2 = true;
	payload.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	payload.mip_offsets.push_back(prefix);
	payload.mip_sizes.push_back(static_cast<int32_t>(compressed.size()));
	payload.mip_uncompressed_sizes.push_back(static_cast<int32_t>(original.size()));
	payload.mip_row_pitches.push_back(256);

	godot::Ref<godot::FileAccess> file = godot::FileAccess::open(godot::String(path), godot::FileAccess::READ);
	GDEX_ASSERT_TRUE(file.is_valid() && file->is_open());
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::prevalidate_zstd(payload, file));

	godot::DSPreloader::Payload bad = payload;
	bad.mip_uncompressed_sizes[0] = static_cast<int32_t>(original.size() + 1);
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::prevalidate_zstd(bad, file));

	payload.zstd_prevalidated = true;
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(payload, 9, requests));
	GDEX_ASSERT_EQ(requests.size(), 1);
	GDEX_EXPECT_TRUE(requests[0]->is_zstd_stream_prevalidated(
			payload.file_path, prefix, compressed.size(), original.size()));
	GDEX_EXPECT_FALSE(requests[0]->is_zstd_stream_prevalidated(
			payload.file_path, prefix + 1, compressed.size(), original.size()));

	payload.zstd_prevalidated = false;
	requests.clear();
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(payload, 9, requests));
	GDEX_ASSERT_EQ(requests.size(), 1);
	GDEX_EXPECT_FALSE(requests[0]->is_zstd_stream_prevalidated(
			payload.file_path, prefix, compressed.size(), original.size()));

	godot::dsgd_texture_pipeline::GpuUploadPlanInput plan;
	plan.file_path = &payload.file_path;
	plan.debug_label = &payload.engine_path;
	plan.width = payload.width;
	plan.height = payload.height;
	plan.pixel_format = payload.pixel_format;
	plan.mip_count = payload.mip_count;
	plan.array_layers = payload.array_layers;
	plan.compression_format = payload.compression_format;
	plan.chunked = false;
	plan.zstd_prevalidated = true;
	plan.mip_offsets = &payload.mip_offsets;
	plan.mip_sizes = &payload.mip_sizes;
	plan.mip_uncompressed_sizes = &payload.mip_uncompressed_sizes;
	plan.mip_row_pitches = &payload.mip_row_pitches;
	godot::Vector<godot::Ref<godot::DSRequest>> uploads;
	GDEX_ASSERT_TRUE(godot::dsgd_texture_pipeline::build_gpu_upload_requests(
			plan, godot::RID(), 0, uploads));
	GDEX_ASSERT_EQ(uploads.size(), 1);
	GDEX_EXPECT_TRUE(uploads[0]->is_zstd_stream_prevalidated(
			payload.file_path, prefix, compressed.size(), original.size()));
#endif
}

// Phase A regression guard: buffered validate_file_frame() must not change
// prevalidation call counting (one call per payload, not per chunk) and
// expand_requests() must stamp every per-chunk request with its own chunk
// coordinates after a chunked prevalidation.
GDEX_TEST_T(preloader_validation, zstd_chunked_prevalidate_call_count_and_stamps, TAG_UNIT) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The Zstd prevalidate counter seam is DEBUG/DEV only.");
#elif !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	(void)ctx;
	GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
	godot::PackedByteArray original_a;
	original_a.resize(400);
	godot::PackedByteArray original_b;
	original_b.resize(300);
	for (int64_t i = 0; i < original_a.size(); ++i) {
		original_a[i] = static_cast<uint8_t>((i * 41 + 9) & 0xFF);
	}
	for (int64_t i = 0; i < original_b.size(); ++i) {
		original_b[i] = static_cast<uint8_t>((i * 29 + 3) & 0xFF);
	}
	godot::PackedByteArray frame_a;
	godot::PackedByteArray frame_b;
	GDEX_ASSERT_EQ(static_cast<int64_t>(godot::zstd_codec::compress(
						   reinterpret_cast<const uint8_t *>(original_a.ptr()),
						   static_cast<size_t>(original_a.size()), 3, frame_a)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_EQ(static_cast<int64_t>(godot::zstd_codec::compress(
						   reinterpret_cast<const uint8_t *>(original_b.ptr()),
						   static_cast<size_t>(original_b.size()), 3, frame_b)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_TRUE(frame_a.size() > 0 && frame_b.size() > 0);

	const char *path = "user://gdex_zstd_chunked_prevalidate_probe.bin";
	track_cleanup(ctx, { path });
	const int64_t prefix = 16;
	const int64_t offset_b = prefix + static_cast<int64_t>(frame_a.size());
	godot::PackedByteArray blob;
	blob.resize(offset_b + static_cast<int64_t>(frame_b.size()));
	memset(blob.ptrw(), 0, static_cast<size_t>(prefix));
	memcpy(blob.ptrw() + prefix, frame_a.ptr(), static_cast<size_t>(frame_a.size()));
	memcpy(blob.ptrw() + offset_b, frame_b.ptr(), static_cast<size_t>(frame_b.size()));
	GDEX_ASSERT_TRUE(write_bytes(path, blob));

	godot::DSPreloader::Payload payload;
	payload.engine_path = "res://zstd_chunked_prevalidate.png";
	payload.payload_key = payload.engine_path;
	payload.file_path = godot::String(path);
	payload.width = 64;
	payload.height = 4;
	payload.mip_count = 1;
	payload.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	payload.is_v2 = true;
	payload.chunked = true;
	payload.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	payload.mip_offsets.push_back(prefix);
	payload.mip_sizes.push_back(static_cast<int32_t>(frame_a.size() + frame_b.size()));
	payload.mip_uncompressed_sizes.push_back(static_cast<int32_t>(original_a.size() + original_b.size()));
	payload.mip_row_pitches.push_back(256);
	payload.mip_chunk_counts.push_back(2);
	payload.chunk_offsets.push_back(prefix);
	payload.chunk_offsets.push_back(offset_b);
	payload.chunk_compressed_sizes.push_back(static_cast<int32_t>(frame_a.size()));
	payload.chunk_compressed_sizes.push_back(static_cast<int32_t>(frame_b.size()));
	payload.chunk_uncompressed_sizes.push_back(static_cast<int32_t>(original_a.size()));
	payload.chunk_uncompressed_sizes.push_back(static_cast<int32_t>(original_b.size()));

	godot::Ref<godot::FileAccess> file = godot::FileAccess::open(godot::String(path), godot::FileAccess::READ);
	GDEX_ASSERT_TRUE(file.is_valid() && file->is_open());

	godot::PreloaderUnpackTest::reset_zstd_prevalidate_call_count();
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::prevalidate_zstd(payload, file));
	GDEX_EXPECT_EQ(godot::PreloaderUnpackTest::get_zstd_prevalidate_call_count(), static_cast<uint64_t>(1));

	payload.zstd_prevalidated = true;
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(payload, 11, requests));
	GDEX_ASSERT_EQ(requests.size(), 2);
	GDEX_EXPECT_TRUE(requests[0]->is_zstd_stream_prevalidated(
			payload.file_path, prefix, static_cast<uint32_t>(frame_a.size()), static_cast<uint32_t>(original_a.size())));
	GDEX_EXPECT_TRUE(requests[1]->is_zstd_stream_prevalidated(
			payload.file_path, offset_b, static_cast<uint32_t>(frame_b.size()), static_cast<uint32_t>(original_b.size())));
	GDEX_EXPECT_FALSE(requests[0]->is_zstd_stream_prevalidated(
			payload.file_path, offset_b, static_cast<uint32_t>(frame_b.size()), static_cast<uint32_t>(original_b.size())));
	GDEX_EXPECT_EQ(godot::PreloaderUnpackTest::get_zstd_prevalidate_call_count(), static_cast<uint64_t>(1));
#endif
}

GDEX_TEST_T(preloader_gpu, zstd_prewarm_gate_closed_skips_payload, TAG_INTEGRATION) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The Zstd request-path gate seam is DEBUG/DEV only.");
#elif !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	(void)ctx;
	GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
		return;
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
		return;
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String force_key("dsgd_extension/force_archive_resolution");
	const godot::String name_key("dsgd_extension/archive_name");
	const bool had_force = ps->has_setting(force_key);
	const godot::Variant prev_force = had_force ? ps->get_setting(force_key) : godot::Variant();
	const bool had_name = ps->has_setting(name_key);
	const godot::Variant prev_name = had_name ? ps->get_setting(name_key) : godot::Variant();
	ctx.add_teardown([ps, had_force, prev_force, had_name, prev_name]() {
		reinit_ds_for_archive_rename();
		godot::DSPreloader::shutdown();
		godot::DirAccess::remove_absolute(godot::String(kZstdGateArchive));
		godot::DirAccess::remove_absolute(godot::String(kZstdGateSource));
		if (ps != nullptr) {
			if (had_force) {
				ps->set_setting("dsgd_extension/force_archive_resolution", prev_force);
			} else {
				ps->clear("dsgd_extension/force_archive_resolution");
			}
			if (had_name) {
				ps->set_setting("dsgd_extension/archive_name", prev_name);
			} else {
				ps->clear("dsgd_extension/archive_name");
			}
		}
	});
	GDEX_ASSERT_TRUE(build_zstd_prewarm_gate_archive());
	ps->set_setting(force_key, true);
	ps->set_setting(name_key, godot::String(kZstdGateArchiveName));
	godot::DSPreloader::shutdown();

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});
	ctx.add_teardown([ds]() { ds->_debug_set_zstd_request_path_disallowed_for_testing(false); });

	ds->_debug_set_zstd_request_path_disallowed_for_testing(true);
	godot::PackedStringArray paths;
	paths.push_back(godot::String(kZstdGateEntry));

	godot::DSPreloader::_debug_reset_skipped_unsupported_codec_count_for_testing();
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	const uint64_t tag = godot::DSPreloader::prewarm_async(paths);
	GDEX_EXPECT_GT(tag, static_cast<uint64_t>(0));
	GDEX_EXPECT_EQ(godot::DSPreloader::get_skipped_unsupported_codec_count(), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	if (tag != 0) {
		ds->cancel_prewarm(tag);
	}

	godot::DSPreloader::_debug_reset_skipped_unsupported_codec_count_for_testing();
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	const uint64_t gpu_tag = godot::DSPreloader::prewarm_gpu_async(paths, 16, true, 0);
	GDEX_EXPECT_GT(gpu_tag, static_cast<uint64_t>(0));
	GDEX_EXPECT_EQ(godot::DSPreloader::get_skipped_unsupported_codec_count(), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	if (gpu_tag != 0) {
		ds->cancel_prewarm(gpu_tag);
	}
#endif
}

GDEX_TEST_T(preloader_validation, collect_skips_disk_zstd_prevalidate_off_win32_gpu, TAG_UNIT) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	(void)ctx;
	GDEX_SKIP("Zstd encoder is not built in this configuration.");
#elif !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("zstd prevalidate call counter is DEBUG/DEV only.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds != nullptr && ds->is_d3d12_backend() && ds->is_zstd_request_path_allowed()) {
		(void)ctx;
		GDEX_SKIP("Win32 D3D12 GPU Zstd is active; disk prevalidation is intentionally enabled there.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String force_key("dsgd_extension/force_archive_resolution");
	const godot::String name_key("dsgd_extension/archive_name");
	const bool had_force = ps->has_setting(force_key);
	const godot::Variant prev_force = had_force ? ps->get_setting(force_key) : godot::Variant();
	const bool had_name = ps->has_setting(name_key);
	const godot::Variant prev_name = had_name ? ps->get_setting(name_key) : godot::Variant();
	ctx.add_teardown([ps, had_force, prev_force, had_name, prev_name]() {
		reinit_ds_for_archive_rename();
		godot::DSPreloader::shutdown();
		godot::DirAccess::remove_absolute(godot::String(kZstdGateArchive));
		godot::DirAccess::remove_absolute(godot::String(kZstdGateSource));
		if (ps != nullptr) {
			if (had_force) {
				ps->set_setting("dsgd_extension/force_archive_resolution", prev_force);
			} else {
				ps->clear("dsgd_extension/force_archive_resolution");
			}
			if (had_name) {
				ps->set_setting("dsgd_extension/archive_name", prev_name);
			} else {
				ps->clear("dsgd_extension/archive_name");
			}
		}
	});
	GDEX_ASSERT_TRUE(build_zstd_prewarm_gate_archive());
	ps->set_setting(force_key, true);
	ps->set_setting(name_key, godot::String(kZstdGateArchiveName));
	godot::DSPreloader::shutdown();

	godot::PreloaderUnpackTest::reset_zstd_prevalidate_call_count();
	godot::PackedStringArray paths;
	paths.push_back(godot::String(kZstdGateEntry));
	int skipped_cached = 0;
	int skipped_unresolvable = 0;
	const int collected = godot::PreloaderUnpackTest::collect_prewarm_payloads(
			paths, skipped_cached, skipped_unresolvable);
	GDEX_EXPECT_EQ(collected, 1);
	GDEX_EXPECT_EQ(skipped_unresolvable, 0);
	GDEX_EXPECT_EQ(godot::PreloaderUnpackTest::get_zstd_prevalidate_call_count(), static_cast<uint64_t>(0));
#endif
}

namespace {

bool build_zstd_gate_archive_with_key(const char *p_archive_path, const godot::String &p_entry_path,
		const godot::PackedByteArray &p_key_bytes) {
	(void)godot::DirAccess::remove_absolute(godot::String(p_archive_path));
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	if (builder.is_null() ||
			builder->create(godot::String(p_archive_path), 0ULL) != godot::OK ||
			builder->set_encryption_key_bytes(p_key_bytes) != godot::OK ||
			builder->set_repack_compression_format(
					static_cast<int>(godot::DSCompressionFormat::ZSTD), 3) != godot::OK ||
			builder->add_texture(p_entry_path, godot::String(kZstdGateSource)) != godot::OK ||
			builder->finalize() != godot::OK) {
		return false;
	}
	return true;
}

bool zstd_gate_first_stream(const godot::Dictionary &p_info, int64_t &r_offset, int64_t &r_size, int64_t &r_uncomp) {
	const bool chunked = static_cast<bool>(p_info.get("chunked", false));
	if (chunked) {
		const godot::PackedInt64Array offs = p_info["chunk_offsets"];
		const godot::PackedInt32Array sizes = p_info["chunk_compressed_sizes"];
		const godot::PackedInt32Array uncomps = p_info["chunk_uncompressed_sizes"];
		if (offs.size() <= 0 || sizes.size() <= 0 || uncomps.size() <= 0) {
			return false;
		}
		r_offset = offs[0];
		r_size = sizes[0];
		r_uncomp = uncomps[0];
		return true;
	}
	const godot::PackedInt64Array offs = p_info["mip_offsets"];
	const godot::PackedInt32Array sizes = p_info["mip_sizes"];
	const godot::PackedInt32Array uncomps = p_info["mip_uncompressed_sizes"];
	if (offs.size() <= 0 || sizes.size() <= 0 || uncomps.size() <= 0) {
		return false;
	}
	r_offset = offs[0];
	r_size = sizes[0];
	r_uncomp = uncomps[0];
	return true;
}

bool zstd_gate_patch_first_block_type(const godot::String &p_path, int64_t p_stream_offset) {
	godot::Ref<godot::FileAccess> in = godot::FileAccess::open(p_path, godot::FileAccess::READ);
	if (in.is_null() || !in->is_open()) {
		return false;
	}
	godot::PackedByteArray bytes = in->get_buffer(in->get_length());
	in->close();
	if (p_stream_offset < 0 || p_stream_offset + 8 > bytes.size()) {
		return false;
	}
	const uint8_t desc = static_cast<uint8_t>(bytes[p_stream_offset + 4]);
	const bool single_segment = (desc & 0x20) != 0;
	int64_t header_size = 5;
	if (!single_segment) {
		header_size += 1;
	}
	switch (desc >> 6) {
		case 0:
			if (single_segment) {
				header_size += 1;
			}
			break;
		case 1:
			header_size += 2;
			break;
		case 2:
			header_size += 4;
			break;
		default:
			header_size += 8;
			break;
	}
	const int64_t block_at = p_stream_offset + header_size;
	if (block_at + 3 > bytes.size()) {
		return false;
	}
	const uint32_t orig = static_cast<uint32_t>(bytes[block_at]) |
			(static_cast<uint32_t>(bytes[block_at + 1]) << 8) |
			(static_cast<uint32_t>(bytes[block_at + 2]) << 16);
	const uint32_t patched = (orig & ~(3u << 1)) | (3u << 1);
	bytes[block_at] = static_cast<uint8_t>(patched & 0xFFu);
	bytes[block_at + 1] = static_cast<uint8_t>((patched >> 8) & 0xFFu);
	bytes[block_at + 2] = static_cast<uint8_t>((patched >> 16) & 0xFFu);
	godot::Ref<godot::FileAccess> out = godot::FileAccess::open(p_path, godot::FileAccess::WRITE);
	if (out.is_null() || !out->is_open()) {
		return false;
	}
	out->store_buffer(bytes);
	const bool ok = out->get_error() == godot::OK;
	out->close();
	return ok;
}

} // namespace

// Pack-time validation flags in the archive header are writer metadata only.
// Runtime validation of the actual payload is required in every archive mode,
// including encrypted TOC archives whose plaintext payload bytes are not MAC-covered.
GDEX_TEST_T(preloader_validation, archive_zstd_flag_does_not_bypass_runtime_validation, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	(void)ctx;
	GDEX_SKIP("Zstd encoder is not built in this configuration.");
#elif !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("zstd prevalidate call counter is DEBUG/DEV only.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String force_key("dsgd_extension/force_archive_resolution");
	const godot::String name_key("dsgd_extension/archive_name");
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_force = ps->has_setting(force_key);
	const godot::Variant prev_force = had_force ? ps->get_setting(force_key) : godot::Variant();
	const bool had_name = ps->has_setting(name_key);
	const godot::Variant prev_name = had_name ? ps->get_setting(name_key) : godot::Variant();
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	const godot::String enc_archive_name = "gdex_zstd_prewarm_gate_enc.dspkg";
	const godot::String enc_archive_path = godot::String("res://") + enc_archive_name;
	const godot::String enc_entry = "res://gdex_zstd_prewarm_gate_enc.png";
	godot::PackedByteArray key_bytes;
	key_bytes.resize(32);
	for (int i = 0; i < 32; ++i) {
		key_bytes[i] = static_cast<uint8_t>(0xA0 + i);
	}
	const int key_token = godot::DSPkg::begin_global_key_scope(key_bytes);
	GDEX_ASSERT_TRUE(key_token > 0);
	(void)godot::DirAccess::remove_absolute(enc_archive_path);
	ctx.add_teardown([ps, had_force, prev_force, had_name, prev_name, had_gate, prev_gate, prev_disable, enc_archive_path, key_token, ds]() {
		godot::DSPreloader::shutdown();
		(void)godot::DirAccess::remove_absolute(enc_archive_path);
		(void)godot::DirAccess::remove_absolute(godot::String(kZstdGateArchive));
		(void)godot::DirAccess::remove_absolute(godot::String(kZstdGateSource));
		if (ps != nullptr) {
			if (had_force) {
				ps->set_setting("dsgd_extension/force_archive_resolution", prev_force);
			} else {
				ps->clear("dsgd_extension/force_archive_resolution");
			}
			if (had_name) {
				ps->set_setting("dsgd_extension/archive_name", prev_name);
			} else {
				ps->clear("dsgd_extension/archive_name");
			}
			if (had_gate) {
				ps->set_setting("dsgd_extension/use_gpu_zstd_decompression", prev_gate);
			} else {
				ps->clear("dsgd_extension/use_gpu_zstd_decompression");
			}
		}
		if (ds != nullptr) {
			ds->set_disable_gpu_decompression(prev_disable);
		}
		godot::DSPkg::end_global_key_scope(key_token);
	});
	ps->set_setting(force_key, true);
	ps->set_setting(gate_key, true);
	ds->set_disable_gpu_decompression(false);
	GDEX_ASSERT_TRUE(build_zstd_prewarm_gate_archive());
	GDEX_ASSERT_TRUE(build_zstd_gate_archive_with_key(enc_archive_path.utf8().get_data(), enc_entry, key_bytes));
	const bool gate_open = ds->is_initialized() && ds->is_d3d12_backend() && ds->is_zstd_request_path_allowed();

	// Leg A: plaintext archive carrying the writer's validation bit must still
	// validate when the GPU gate is open, and must never be stamped when the gate
	// is closed. The raw header bit stays visible for writer diagnostics.
	{
		godot::Ref<godot::DSPkg> reader;
		reader.instantiate();
		GDEX_ASSERT_EQ(static_cast<int64_t>(reader->open(godot::String(kZstdGateArchive))), static_cast<int64_t>(godot::OK));
		GDEX_ASSERT_TRUE((static_cast<int>(reader->get_archive_info()["flags"]) & static_cast<int>(godot::DSPKG_FLAG_ZSTD_VALIDATED)) != 0);
	}
	ps->set_setting(name_key, godot::String(kZstdGateArchiveName));
	godot::DSPreloader::shutdown();
	godot::PreloaderUnpackTest::reset_zstd_prevalidate_call_count();
	godot::PackedStringArray paths;
	paths.push_back(godot::String(kZstdGateEntry));
	std::vector<godot::DSPreloader::Payload> payloads;
	int skipped_cached = 0;
	int skipped_unresolvable = 0;
	GDEX_ASSERT_EQ(godot::PreloaderUnpackTest::collect_payloads_vec(
						   paths, payloads, skipped_cached, skipped_unresolvable),
			1);
	GDEX_ASSERT_EQ(static_cast<int64_t>(payloads.size()), 1);
	GDEX_EXPECT_EQ(payloads[0].zstd_prevalidated, gate_open);
	if (gate_open) {
		GDEX_EXPECT_EQ(godot::PreloaderUnpackTest::get_zstd_prevalidate_call_count(), static_cast<uint64_t>(1));
	} else {
		GDEX_EXPECT_EQ(godot::PreloaderUnpackTest::get_zstd_prevalidate_call_count(), static_cast<uint64_t>(0));
	}
	{
		godot::Vector<godot::Ref<godot::DSRequest>> requests;
		GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(payloads[0], 13, requests));
		GDEX_ASSERT_TRUE(requests.size() > 0);
		for (int r = 0; r < requests.size(); ++r) {
			const bool stamped = requests[r]->is_zstd_stream_prevalidated(
					requests[r]->get_file_path(), requests[r]->get_offset(),
					requests[r]->get_size(), requests[r]->get_uncompressed_size());
			GDEX_EXPECT_EQ(stamped, gate_open);
		}
	}

	// Leg B: encrypted TOC archive with a payload-only Zstd frame tamper. The
	// header/TOC MAC still verifies, but the plaintext payload is malformed and
	// must be rejected by the runtime prevalidation path (or stay unstamped when
	// the gate is closed), never stamped from the header flag.
	godot::Ref<godot::DSPkg> enc_reader;
	enc_reader.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(enc_reader->open(enc_archive_path)), static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_TRUE((static_cast<int>(enc_reader->get_archive_info()["flags"]) & static_cast<int>(godot::DSPKG_FLAG_ZSTD_VALIDATED)) != 0);
	godot::Dictionary enc_info = enc_reader->get_entry_info(enc_entry);
	GDEX_ASSERT_FALSE(enc_info.is_empty());
	int64_t stream_offset = 0;
	int64_t stream_size = 0;
	int64_t stream_uncomp = 0;
	GDEX_ASSERT_TRUE(zstd_gate_first_stream(enc_info, stream_offset, stream_size, stream_uncomp));
	GDEX_ASSERT_TRUE(zstd_gate_patch_first_block_type(enc_archive_path, stream_offset));
	{
		godot::Ref<godot::FileAccess> check_file = godot::FileAccess::open(enc_archive_path, godot::FileAccess::READ);
		GDEX_ASSERT_TRUE(check_file.is_valid() && check_file->is_open());
		godot::String frame_error;
		GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_file_frame(check_file,
							   static_cast<uint64_t>(stream_offset), static_cast<uint64_t>(stream_size),
							   static_cast<uint64_t>(stream_uncomp), &frame_error)),
				static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
	}
	godot::Ref<godot::DSPkg> tampered_reader;
	tampered_reader.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(tampered_reader->open(enc_archive_path)), static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_TRUE((static_cast<int>(tampered_reader->get_archive_info()["flags"]) & static_cast<int>(godot::DSPKG_FLAG_ZSTD_VALIDATED)) != 0);
	ps->set_setting(name_key, enc_archive_name);
	godot::DSPreloader::shutdown();
	godot::PreloaderUnpackTest::reset_zstd_prevalidate_call_count();
	godot::PackedStringArray enc_paths;
	enc_paths.push_back(enc_entry);
	payloads.clear();
	const int enc_collected = godot::PreloaderUnpackTest::collect_payloads_vec(
			enc_paths, payloads, skipped_cached, skipped_unresolvable);
	if (gate_open) {
		GDEX_EXPECT_EQ(enc_collected, 0);
		GDEX_EXPECT_EQ(skipped_unresolvable, 1);
		GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::get_zstd_prevalidate_call_count() >= static_cast<uint64_t>(1));
	} else {
		GDEX_EXPECT_EQ(enc_collected, 1);
		GDEX_EXPECT_EQ(skipped_unresolvable, 0);
		GDEX_EXPECT_EQ(godot::PreloaderUnpackTest::get_zstd_prevalidate_call_count(), static_cast<uint64_t>(0));
		GDEX_ASSERT_EQ(static_cast<int64_t>(payloads.size()), 1);
		GDEX_EXPECT_FALSE(payloads[0].zstd_prevalidated);
		godot::Vector<godot::Ref<godot::DSRequest>> requests;
		GDEX_ASSERT_TRUE(godot::PreloaderUnpackTest::expand(payloads[0], 14, requests));
		GDEX_ASSERT_TRUE(requests.size() > 0);
		for (int r = 0; r < requests.size(); ++r) {
			GDEX_EXPECT_FALSE(requests[r]->is_zstd_stream_prevalidated(
					requests[r]->get_file_path(), requests[r]->get_offset(),
					requests[r]->get_size(), requests[r]->get_uncompressed_size()));
		}
		godot::Ref<godot::FileAccess> payload_file = godot::FileAccess::open(payloads[0].file_path, godot::FileAccess::READ);
		GDEX_ASSERT_TRUE(payload_file.is_valid() && payload_file->is_open());
		GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::prevalidate_zstd(payloads[0], payload_file));
	}
#endif
}

GDEX_TEST_T(preloader_validation, zstd_upload_prevalidation_checks_payload_frames, TAG_UNIT) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	(void)ctx;
	GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
	const char *path = "user://gdex_zstd_upload_prevalidate_probe.bin";
	(void)godot::DirAccess::remove_absolute(godot::String(path));
	ctx.add_teardown([path]() { (void)godot::DirAccess::remove_absolute(godot::String(path)); });
	godot::PackedByteArray raw;
	raw.resize(4096);
	for (int64_t i = 0; i < raw.size(); ++i) {
		raw[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
	}
	godot::PackedByteArray frame;
	GDEX_ASSERT_EQ(static_cast<int64_t>(godot::zstd_codec::compress(
						   reinterpret_cast<const uint8_t *>(raw.ptr()), static_cast<size_t>(raw.size()), 3, frame)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_TRUE(frame.size() > 0);
	const int64_t prefix = 16;
	const int64_t offset = prefix;
	{
		godot::PackedByteArray blob;
		blob.resize(prefix + frame.size());
		memset(blob.ptrw(), 0, static_cast<size_t>(prefix));
		memcpy(blob.ptrw() + prefix, frame.ptr(), static_cast<size_t>(frame.size()));
		godot::Ref<godot::FileAccess> out = godot::FileAccess::open(godot::String(path), godot::FileAccess::WRITE);
		GDEX_ASSERT_TRUE(out.is_valid() && out->is_open());
		out->store_buffer(blob);
		GDEX_ASSERT_EQ(static_cast<int64_t>(out->get_error()), static_cast<int64_t>(godot::OK));
		out->close();
	}
	godot::PackedInt64Array mip_offsets;
	mip_offsets.push_back(offset);
	godot::PackedInt32Array mip_sizes;
	mip_sizes.push_back(static_cast<int32_t>(frame.size()));
	godot::PackedInt32Array mip_uncomps;
	mip_uncomps.push_back(static_cast<int32_t>(raw.size()));
	godot::PackedInt32Array mip_pitches;
	mip_pitches.push_back(256);
	godot::PackedInt32Array mip_chunk_counts;
	mip_chunk_counts.push_back(1);
	godot::PackedInt64Array chunk_offsets;
	godot::PackedInt32Array chunk_sizes;
	godot::PackedInt32Array chunk_uncomps;
	godot::dsgd_texture_pipeline::GpuUploadPlanInput plan;
	const godot::String path_str(path);
	plan.file_path = &path_str;
	plan.width = 64;
	plan.height = 4;
	plan.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	plan.mip_count = 1;
	plan.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	plan.mip_offsets = &mip_offsets;
	plan.mip_sizes = &mip_sizes;
	plan.mip_uncompressed_sizes = &mip_uncomps;
	plan.mip_row_pitches = &mip_pitches;
	plan.mip_chunk_counts = &mip_chunk_counts;
	plan.chunk_offsets = &chunk_offsets;
	plan.chunk_compressed_sizes = &chunk_sizes;
	plan.chunk_uncompressed_sizes = &chunk_uncomps;
	godot::String error;
	GDEX_EXPECT_TRUE(godot::dsgd_texture_pipeline::prevalidate_zstd_upload_streams(plan, error));
	// Reserved block type makes the same frame malformed; prevalidation rejects it.
	GDEX_ASSERT_TRUE(zstd_gate_patch_first_block_type(godot::String(path), offset));
	error = godot::String();
	GDEX_EXPECT_FALSE(godot::dsgd_texture_pipeline::prevalidate_zstd_upload_streams(plan, error));
	GDEX_EXPECT_FALSE(error.is_empty());
#endif
}

namespace {

godot::PackedByteArray make_chunk_pattern(int64_t p_size, uint8_t p_seed) {
	godot::PackedByteArray data;
	data.resize(p_size);
	uint8_t *dst = data.ptrw();
	for (int64_t i = 0; i < p_size; ++i) {
		dst[i] = static_cast<uint8_t>((i * 37 + p_seed * 53 + 11) & 0xFF);
	}
	return data;
}

godot::Ref<godot::DSRequest> make_completed_chunk_request(const godot::PackedByteArray &p_data,
		godot::DSRequest::Status p_status = godot::DSRequest::STATUS_COMPLETED) {
	godot::Ref<godot::DSRequest> request;
	request.instantiate();
	request->set_status(p_status);
	if (p_status == godot::DSRequest::STATUS_COMPLETED || p_data.size() > 0) {
		request->get_destination_buffer_ref() = p_data;
	}
	return request;
}

godot::Vector<godot::Ref<godot::DSRequest>> clone_chunk_requests(
		const godot::Vector<godot::Ref<godot::DSRequest>> &p_requests) {
	godot::Vector<godot::Ref<godot::DSRequest>> out;
	for (int i = 0; i < p_requests.size(); ++i) {
		out.push_back(make_completed_chunk_request(p_requests[i]->get_destination_buffer(),
				p_requests[i]->get_status()));
	}
	return out;
}

godot::PackedByteArray pad_natural_rows(const godot::PackedByteArray &p_natural,
		const godot::DSTexMipLayout &p_layout, uint8_t p_pad) {
	godot::PackedByteArray footprint;
	footprint.resize(static_cast<int64_t>(p_layout.footprint_size));
	memset(footprint.ptrw(), p_pad, static_cast<size_t>(footprint.size()));
	for (uint64_t r = 0; r < p_layout.row_count; ++r) {
		memcpy(footprint.ptrw() + r * p_layout.row_pitch,
				p_natural.ptr() + r * p_layout.source_row_bytes,
				static_cast<size_t>(p_layout.source_row_bytes));
	}
	return footprint;
}

godot::PackedByteArray slice_footprint_rows(const godot::PackedByteArray &p_footprint,
		const godot::DSTexMipLayout &p_layout, int p_start_row, int p_row_count) {
	const int64_t bytes = static_cast<int64_t>(p_layout.row_pitch) * p_row_count;
	godot::PackedByteArray chunk;
	chunk.resize(bytes);
	memcpy(chunk.ptrw(), p_footprint.ptr() + static_cast<int64_t>(p_layout.row_pitch) * p_start_row,
			static_cast<size_t>(bytes));
	return chunk;
}

godot::DSPreloader::Payload make_chunked_payload(const char *p_path, uint32_t p_width, uint32_t p_height,
		uint32_t p_mips, godot::Image::Format p_format, bool p_layered = false, uint32_t p_layers = 1) {
	godot::DSPreloader::Payload meta;
	meta.engine_path = godot::String(p_path);
	meta.payload_key = meta.engine_path;
	meta.width = p_width;
	meta.height = p_height;
	meta.mip_count = p_mips;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(p_format);
	meta.is_v2 = true;
	meta.chunked = true;
	meta.layered = p_layered;
	meta.array_layers = p_layers;
	meta.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	return meta;
}

} // namespace

GDEX_TEST_T(preloader_chunked, mixed_mips_pixel_exact_against_footprint_reference, TAG_UNIT) {
	godot::DSPreloader::Payload meta = make_chunked_payload(
			"res://test_chunked_mixed.png", 8, 8, 4, godot::Image::FORMAT_RGBA8);
	const godot::DSTexMipLayout layouts[4] = {
		godot::DSTex::get_mip_layout(8, 8, godot::Image::FORMAT_RGBA8),
		godot::DSTex::get_mip_layout(4, 4, godot::Image::FORMAT_RGBA8),
		godot::DSTex::get_mip_layout(2, 2, godot::Image::FORMAT_RGBA8),
		godot::DSTex::get_mip_layout(1, 1, godot::Image::FORMAT_RGBA8),
	};
	godot::PackedByteArray expected;
	godot::PackedByteArray footprints[4];
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	for (int mip = 0; mip < 4; ++mip) {
		GDEX_ASSERT_TRUE(layouts[mip].footprint_size > 0 && layouts[mip].footprint_size != layouts[mip].source_size);
		const godot::PackedByteArray natural = make_chunk_pattern(
				static_cast<int64_t>(layouts[mip].source_size), static_cast<uint8_t>(mip + 1));
		footprints[mip] = pad_natural_rows(natural, layouts[mip], static_cast<uint8_t>(0xE0 + mip));
		expected.append_array(natural);
		meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(footprints[mip].size()));
	}
	// Mixed chunk counts: mip 0 has 2 chunks, the smaller mips are single-chunk.
	meta.mip_chunk_counts.push_back(2);
	meta.mip_chunk_counts.push_back(1);
	meta.mip_chunk_counts.push_back(1);
	meta.mip_chunk_counts.push_back(1);
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprints[0], layouts[0], 0, 4)));
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprints[0], layouts[0], 4, 4)));
	for (int mip = 1; mip < 4; ++mip) {
		requests.push_back(make_completed_chunk_request(footprints[mip]));
	}

	godot::Ref<godot::Texture> tex = godot::PreloaderUnpackTest::build_chunked_texture(meta, requests);
	GDEX_ASSERT_TRUE(tex.is_valid());
	godot::Ref<godot::Texture2D> texture = tex;
	godot::Ref<godot::ImageTexture> image_tex = texture;
	GDEX_ASSERT_TRUE(image_tex.is_valid());
	godot::Ref<godot::Image> image = image_tex->get_image();
	GDEX_ASSERT_TRUE(image.is_valid());

	GDEX_EXPECT_EQ(image->get_data().size(), expected.size());
	GDEX_EXPECT_TRUE(image->get_data() == expected);

	// Non-chunked reference path (full footprint buffers) must produce the same pixels.
	std::vector<godot::PackedByteArray> reference_buffers;
	for (int mip = 0; mip < 4; ++mip) {
		reference_buffers.push_back(footprints[mip]);
	}
	godot::Ref<godot::Texture2D> reference = godot::PreloaderUnpackTest::build_texture(meta, reference_buffers);
	GDEX_ASSERT_TRUE(reference.is_valid());
	godot::Ref<godot::ImageTexture> reference_tex = reference;
	GDEX_ASSERT_TRUE(reference_tex.is_valid());
	GDEX_EXPECT_TRUE(reference_tex->get_image()->get_data() == image->get_data());
}

GDEX_TEST_T(preloader_chunked, block_compressed_rows_unpad_exact, TAG_UNIT) {
	godot::DSPreloader::Payload meta = make_chunked_payload(
			"res://test_chunked_bc1.png", 100, 8, 1, godot::Image::FORMAT_DXT1);
	const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(100, 8, godot::Image::FORMAT_DXT1);
	GDEX_ASSERT_TRUE(layout.footprint_size > layout.source_size);
	const godot::PackedByteArray natural = make_chunk_pattern(static_cast<int64_t>(layout.source_size), 3);
	const godot::PackedByteArray footprint = pad_natural_rows(natural, layout, 0xD0);
	meta.mip_chunk_counts.push_back(2);
	meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(footprint.size()));

	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint, layout, 0, 1)));
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint, layout, 1, 1)));

	godot::Ref<godot::Texture> tex = godot::PreloaderUnpackTest::build_chunked_texture(meta, requests);
	GDEX_ASSERT_TRUE(tex.is_valid());
	godot::Ref<godot::Texture2D> texture = tex;
	godot::Ref<godot::ImageTexture> image_tex = texture;
	GDEX_ASSERT_TRUE(image_tex.is_valid());
	godot::Ref<godot::Image> image = image_tex->get_image();
	GDEX_ASSERT_TRUE(image.is_valid());
	GDEX_EXPECT_EQ(static_cast<int64_t>(image->get_format()), static_cast<int64_t>(godot::Image::FORMAT_DXT1));
	GDEX_EXPECT_TRUE(image->get_data() == natural);
}

GDEX_TEST_T(preloader_chunked, partial_chain_uses_base_mip_without_mipmaps, TAG_UNIT) {
	godot::DSPreloader::Payload meta = make_chunked_payload(
			"res://test_chunked_partial.png", 64, 64, 2, godot::Image::FORMAT_RGBA8);
	const godot::DSTexMipLayout layout0 = godot::DSTex::get_mip_layout(64, 64, godot::Image::FORMAT_RGBA8);
	const godot::DSTexMipLayout layout1 = godot::DSTex::get_mip_layout(32, 32, godot::Image::FORMAT_RGBA8);
	const godot::PackedByteArray natural0 = make_chunk_pattern(static_cast<int64_t>(layout0.source_size), 4);
	const godot::PackedByteArray natural1 = make_chunk_pattern(static_cast<int64_t>(layout1.source_size), 5);
	const godot::PackedByteArray footprint0 = pad_natural_rows(natural0, layout0, 0xC0);
	const godot::PackedByteArray footprint1 = pad_natural_rows(natural1, layout1, 0xC1);
	meta.mip_chunk_counts.push_back(2);
	meta.mip_chunk_counts.push_back(1);
	meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(footprint0.size()));
	meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(footprint1.size()));

	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint0, layout0, 0, 32)));
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint0, layout0, 32, 32)));
	requests.push_back(make_completed_chunk_request(footprint1));

	godot::Ref<godot::Texture> tex = godot::PreloaderUnpackTest::build_chunked_texture(meta, requests);
	GDEX_ASSERT_TRUE(tex.is_valid());
	godot::Ref<godot::Texture2D> texture = tex;
	godot::Ref<godot::ImageTexture> image_tex = texture;
	GDEX_ASSERT_TRUE(image_tex.is_valid());
	godot::Ref<godot::Image> image = image_tex->get_image();
	GDEX_ASSERT_TRUE(image.is_valid());
	GDEX_EXPECT_FALSE(image->has_mipmaps());
	GDEX_EXPECT_EQ(image->get_data().size(), natural0.size());
	GDEX_EXPECT_TRUE(image->get_data() == natural0);
}

GDEX_TEST_T(preloader_chunked, layered_chunked_payload_round_trip, TAG_UNIT) {
	godot::DSPreloader::Payload meta = make_chunked_payload(
			"res://test_chunked_layered.png", 4, 4, 3, godot::Image::FORMAT_RGBA8, true, 2);
	const godot::DSTexMipLayout layouts[3] = {
		godot::DSTex::get_mip_layout(4, 4, godot::Image::FORMAT_RGBA8),
		godot::DSTex::get_mip_layout(2, 2, godot::Image::FORMAT_RGBA8),
		godot::DSTex::get_mip_layout(1, 1, godot::Image::FORMAT_RGBA8),
	};
	godot::PackedByteArray expected_layers[2];
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	for (int layer = 0; layer < 2; ++layer) {
		godot::PackedByteArray footprints[3];
		for (int mip = 0; mip < 3; ++mip) {
			const godot::PackedByteArray natural = make_chunk_pattern(
					static_cast<int64_t>(layouts[mip].source_size), static_cast<uint8_t>(10 + layer * 4 + mip));
			footprints[mip] = pad_natural_rows(natural, layouts[mip], static_cast<uint8_t>(0xB0 + layer * 4 + mip));
			expected_layers[layer].append_array(natural);
		}
		// Per-layer chunk counts: mip 0 has 2 chunks, the other two are single-chunk.
		requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprints[0], layouts[0], 0, 2)));
		requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprints[0], layouts[0], 2, 2)));
		requests.push_back(make_completed_chunk_request(footprints[1]));
		requests.push_back(make_completed_chunk_request(footprints[2]));
		for (int mip = 0; mip < 3; ++mip) {
			meta.mip_chunk_counts.push_back(mip == 0 ? 2 : 1);
			meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(footprints[mip].size()));
		}
	}

	godot::Ref<godot::Texture> tex = godot::PreloaderUnpackTest::build_chunked_texture(meta, requests);
	GDEX_ASSERT_TRUE(tex.is_valid());
	godot::Ref<godot::TextureLayered> layered = tex;
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_EQ(layered->get_layers(), 2);
	GDEX_EXPECT_EQ(layered->get_width(), 4);
	GDEX_EXPECT_EQ(layered->get_height(), 4);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	const godot::Array layer_bytes = godot::PreloaderUnpackTest::build_chunked_layers_for_testing(meta, requests);
	GDEX_ASSERT_EQ(layer_bytes.size(), 2);
	for (int layer = 0; layer < 2; ++layer) {
		const godot::PackedByteArray layer_data = layer_bytes[layer];
		GDEX_EXPECT_TRUE(layer_data == expected_layers[layer]);
	}
#endif
	for (int layer = 0; layer < 2; ++layer) {
		godot::Ref<godot::Image> image = layered->get_layer_data(layer);
		if (image.is_valid()) {
			GDEX_EXPECT_TRUE(image->get_data() == expected_layers[layer]);
		}
	}
}

GDEX_TEST_T(preloader_chunked, malformed_requests_drop_cleanly, TAG_UNIT) {
	godot::DSPreloader::Payload meta = make_chunked_payload(
			"res://test_chunked_invalid.png", 64, 64, 1, godot::Image::FORMAT_RGBA8);
	const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(64, 64, godot::Image::FORMAT_RGBA8);
	const godot::PackedByteArray footprint = pad_natural_rows(
			make_chunk_pattern(static_cast<int64_t>(layout.source_size), 6), layout, 0xA0);
	meta.mip_chunk_counts.push_back(4);
	meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(footprint.size()));

	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	for (int c = 0; c < 4; ++c) {
		requests.push_back(make_completed_chunk_request(
				slice_footprint_rows(footprint, layout, c * 16, 16)));
	}
	GDEX_EXPECT_TRUE(godot::PreloaderUnpackTest::build_chunked_texture(meta, requests).is_valid());

	godot::Vector<godot::Ref<godot::DSRequest>> missing;
	for (int c = 0; c < 3; ++c) {
		missing.push_back(make_completed_chunk_request(
				slice_footprint_rows(footprint, layout, c * 16, 16)));
	}
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(meta, missing).is_valid());

	godot::Vector<godot::Ref<godot::DSRequest>> failed = clone_chunk_requests(requests);
	failed[1]->set_status(godot::DSRequest::STATUS_FAILED);
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(meta, failed).is_valid());

	godot::Vector<godot::Ref<godot::DSRequest>> wrong_size = clone_chunk_requests(requests);
	wrong_size[0]->get_destination_buffer_ref().resize(4090);
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(meta, wrong_size).is_valid());

	godot::Vector<godot::Ref<godot::DSRequest>> short_total = clone_chunk_requests(requests);
	short_total[2]->get_destination_buffer_ref().resize(static_cast<int64_t>(layout.row_pitch) * 12);
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(meta, short_total).is_valid());

	godot::DSPreloader::Payload oversized_meta = meta;
	oversized_meta.mip_uncompressed_sizes[0] = static_cast<int32_t>(
			static_cast<int64_t>(layout.footprint_size) + static_cast<int64_t>(layout.row_pitch) * 4);
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(oversized_meta, requests).is_valid());

	godot::Vector<godot::Ref<godot::DSRequest>> extra = clone_chunk_requests(requests);
	extra.push_back(make_completed_chunk_request(slice_footprint_rows(footprint, layout, 0, 16)));
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(meta, extra).is_valid());

	godot::DSPreloader::Payload short_meta = meta;
	short_meta.mip_chunk_counts[0] = 2;
	short_meta.mip_uncompressed_sizes[0] = static_cast<int32_t>(static_cast<int64_t>(layout.row_pitch) * 32);
	godot::Vector<godot::Ref<godot::DSRequest>> short_requests;
	short_requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint, layout, 0, 16)));
	short_requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint, layout, 16, 16)));
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(short_meta, short_requests).is_valid());

	godot::DSPreloader::Payload bad_layers_meta = meta;
	bad_layers_meta.layered = true;
	bad_layers_meta.array_layers = DSTEX_MAX_ARRAY_LAYERS + 1;
	GDEX_EXPECT_FALSE(godot::PreloaderUnpackTest::build_chunked_texture(bad_layers_meta, requests).is_valid());
}

GDEX_TEST_T(preloader_chunked, offloaded_completion_matches_inline, TAG_UNIT) {
	godot::DSPreloader::Payload meta = make_chunked_payload(
			"user://gdextest_chunked_offload.png", 64, 64, 1, godot::Image::FORMAT_RGBA8);
	const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(64, 64, godot::Image::FORMAT_RGBA8);
	const godot::PackedByteArray natural = make_chunk_pattern(static_cast<int64_t>(layout.source_size), 8);
	const godot::PackedByteArray footprint = pad_natural_rows(natural, layout, 0x90);
	meta.mip_chunk_counts.push_back(2);
	meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(footprint.size()));
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint, layout, 0, 32)));
	requests.push_back(make_completed_chunk_request(slice_footprint_rows(footprint, layout, 32, 32)));

	godot::DSPreloader::shutdown();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	const uint64_t tag = 0x7FFF01C4ULL;
	int stored = 0;
	uint64_t entry_bytes = 0;
	godot::PreloaderUnpackTest::complete_chunked_cpu_entry(tag, meta, requests, cache, stored, entry_bytes);
	GDEX_EXPECT_EQ(stored, 1);
	GDEX_EXPECT_EQ(entry_bytes, static_cast<uint64_t>(footprint.size()));
	godot::Ref<godot::Texture2D> inline_texture = cache->get_cached(meta.engine_path,
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(inline_texture.is_valid());
	godot::Ref<godot::ImageTexture> inline_image_tex = inline_texture;
	GDEX_ASSERT_TRUE(inline_image_tex.is_valid());
	GDEX_EXPECT_TRUE(inline_image_tex->get_image()->get_data() == natural);

	cache->clear();
	godot::DSPreloader::shutdown();
	godot::PreloaderUnpackTest::inject_terminal_chunked_cpu_entry(tag, meta, requests);
	godot::DSPreloader::_reset_poll_dispatch_counters_for_testing();
	cache->poll_completed(tag, 0, 1);
	GDEX_EXPECT_GE(godot::DSPreloader::_get_last_poll_offloads_for_testing(), 1);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (cache->get_unbuilt_prewarm_count(tag) > 0 && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	GDEX_ASSERT_EQ(cache->get_unbuilt_prewarm_count(tag), 0);
	godot::Ref<godot::Texture2D> offloaded_texture = cache->get_cached(meta.engine_path,
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(offloaded_texture.is_valid());
	godot::Ref<godot::ImageTexture> offloaded_image_tex = offloaded_texture;
	GDEX_ASSERT_TRUE(offloaded_image_tex.is_valid());
	GDEX_EXPECT_TRUE(offloaded_image_tex->get_image()->get_data() == natural);
}