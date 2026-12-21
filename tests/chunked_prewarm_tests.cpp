// Chunked prewarm (CPU path): the preloader must expand one request per chunk
// and reassemble the chunk buffers into a footprint per mip before building the
// texture.
//
// This test drives prewarm_async(), which always takes the memory/CPU route.
// Chunked payloads are also GPU-eligible through prewarm_gpu_async() (per-chunk
// row-range requests; see gpu_prewarm.chunked_dma_fills_vram_texture).
// Headless-safe: it uses the memory/CPU route.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "formats/dstex_format.h"
#include "integration/ds_preloader.h"
#include "integration/ds_resource_format_loader.h"
#include "integration/ds_texture_cache.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/texture_layered.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <cstring>

namespace {

constexpr int kSize = 1024;
constexpr int kMipCount = 1;

godot::PackedByteArray make_noise() {
	const int64_t bytes = static_cast<int64_t>(kSize) * kSize * 4;
	godot::PackedByteArray data;
	data.resize(bytes);
	uint8_t *dst = data.ptrw();
	uint32_t state = 0x9E3779B9u;
	for (int64_t i = 0; i < bytes; ++i) {
		state = state * 1664525u + 1013904223u;
		dst[i] = static_cast<uint8_t>(state >> 24);
	}
	return data;
}

void track_cleanup(::gdextest::TestContext &ctx, const char *p_path) {
	const godot::String path(p_path);
	ctx.add_teardown([path]() {
		godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
		if (ps != nullptr) {
			godot::DirAccess::remove_absolute(ps->globalize_path(path));
		}
	});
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

void track_cleanup_string(::gdextest::TestContext &ctx, const godot::String &p_path) {
	ctx.add_teardown([p_path]() {
		godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
		if (ps != nullptr) {
			godot::DirAccess::remove_absolute(ps->globalize_path(p_path));
		}
	});
}

godot::PackedByteArray make_rgba8_payload(int p_width, int p_height, uint32_t p_seed) {
	const int64_t bytes = static_cast<int64_t>(p_width) * static_cast<int64_t>(p_height) * 4;
	godot::PackedByteArray data;
	data.resize(bytes);
	uint8_t *dst = data.ptrw();
	uint32_t state = p_seed != 0 ? p_seed : 1u;
	for (int64_t i = 0; i < bytes; ++i) {
		state = state * 1664525u + 1013904223u;
		dst[i] = static_cast<uint8_t>(state >> 24);
	}
	return data;
}

bool write_rgba8_dstex(const godot::String &p_path, int p_width, int p_height, uint32_t p_seed) {
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	if (writer.is_null() || !writer.is_valid()) {
		return false;
	}
	const godot::PackedByteArray data = make_rgba8_payload(p_width, p_height, p_seed);
	return writer->write_to_file(p_path, data, p_width, p_height, godot::Image::FORMAT_RGBA8, 1, 1) == godot::OK;
}

// Mirrors estimate_payload_bytes(): v2 sums per-mip uncompressed footprints.
uint64_t dstex_payload_bytes(const godot::String &p_path) {
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();
	if (reader.is_null() || !reader.is_valid()) {
		return 0;
	}
	const godot::Dictionary header = reader->read_header(p_path);
	if (header.is_empty()) {
		return 0;
	}
	uint64_t bytes = 0;
	const godot::PackedInt32Array sizes = header["mip_uncompressed_sizes"];
	for (int64_t i = 0; i < sizes.size(); ++i) {
		if (sizes[i] > 0) {
			bytes += static_cast<uint64_t>(sizes[i]);
		}
	}
	return bytes;
}

bool settle_prewarm(godot::DSContext *p_ds, godot::DSTextureCache *p_cache, uint64_t p_tag, godot::OS *p_os, godot::Time *p_time, uint64_t p_timeout_ms = 20000) {
	const uint64_t deadline = p_time->get_ticks_msec() + p_timeout_ms;
	while (p_time->get_ticks_msec() < deadline) {
		if (p_ds->has_stream_pending()) {
			p_ds->flush_stream_async();
		}
		p_ds->collect_completed_results();
		p_cache->poll_completed(p_tag, 0, 4000);
		if (p_ds->is_prewarm_complete(p_tag) && p_cache->get_unbuilt_prewarm_count(p_tag) == 0) {
			return true;
		}
		p_os->delay_msec(10);
	}
	return false;
}

} // namespace

GDEX_TEST_T(chunked_prewarm, cpu_prewarm_expands_chunks_and_reassembles, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	// The singleton can be absent after a suite that created and deleted its own
	// cache, so this test owns one (same pattern as the GPU prewarm suite).
	godot::DSPreloader::shutdown();

	const char *path = "user://gdextest_chunked_prewarm.dstex";
	track_cleanup(ctx, path);

	// 1024x1024 RGBA8 with 256 KiB chunks: 64 rows per chunk, so 16 chunks for
	// the single mip. One request per chunk is what the test must observe.
	const godot::PackedByteArray source = make_noise();
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_EQ(dstex->write_to_file(godot::String(path), source, kSize, kSize,
						   godot::Image::FORMAT_RGBA8, kMipCount, 1, false, false, 0, 0, 0, 256),
			godot::OK);
	const godot::Dictionary header = dstex->read_header(godot::String(path));
	GDEX_ASSERT_TRUE(!header.is_empty());
	GDEX_ASSERT_TRUE(static_cast<bool>(header["chunked"]));
	const godot::PackedInt32Array counts = header["mip_chunk_counts"];
	int64_t expected_requests = 0;
	for (int64_t mip = 0; mip < counts.size(); ++mip) {
		expected_requests += counts[mip] > 1 ? counts[mip] : 1;
	}
	GDEX_ASSERT_TRUE(expected_requests > static_cast<int64_t>(kMipCount));

	godot::OS *os = godot::OS::get_singleton();
	godot::Time *time = godot::Time::get_singleton();
	if (os == nullptr || time == nullptr) {
		GDEX_SKIP("OS/Time singletons unavailable.");
	}

	godot::PackedStringArray paths;
	paths.push_back(godot::String(path));
	const uint64_t tag = godot::DSPreloader::prewarm_async(paths);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, cache, tag]() {
		ds->cancel_prewarm(tag);
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	// Same pump the batch manager performs: flush stream work, harvest completed
	// results, drain prewarmed textures into the cache.
	const uint64_t deadline = time->get_ticks_msec() + 20000;
	bool settled = false;
	while (time->get_ticks_msec() < deadline) {
		if (ds->has_stream_pending()) {
			ds->flush_stream_async();
		}
		ds->collect_completed_results();
		cache->poll_completed(tag, 0, 0);
		if (ds->is_prewarm_complete(tag)) {
			settled = true;
			break;
		}
		os->delay_msec(10);
	}
	if (!settled) {
		const godot::Vector2i progress = ds->get_prewarm_progress(tag);
		GDEX_FAIL(std::string("chunked prewarm did not settle (done=") + std::to_string(progress.x) +
				", total=" + std::to_string(progress.y) + ").");
		return;
	}
	// Final harvest: is_prewarm_complete() can flip between poll_completed() and
	// the check above, and a CPU build that exceeds the poll budget is handed to
	// the WorkerThreadPool. Keep ticking like the batch manager until the
	// texture is resident or the grace window expires.
	godot::Ref<godot::Texture2D> texture;
	const uint64_t cache_deadline = time->get_ticks_msec() + 10000;
	while (time->get_ticks_msec() < cache_deadline) {
		ds->collect_completed_results();
		cache->poll_completed(tag, 0, 4000);
		texture = cache->get_cached(godot::String(path), godot::DSTextureCache::CACHE_MODE_REUSE);
		if (texture.is_valid()) {
			break;
		}
		os->delay_msec(10);
	}

	// One request per chunk: the tag's denominator must equal the chunk count,
	// not the mip count.
	const godot::Vector2i progress = ds->get_prewarm_progress(tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.y), expected_requests);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.x), static_cast<int64_t>(progress.y));

	if (!texture.is_valid()) {
		GDEX_FAIL(std::string("prewarm texture not cached: enabled=") + (cache->is_enabled() ? "1" : "0") +
				" cached_entries=" + std::to_string(cache->get_cached_count()) +
				" unbuilt_cpu=" + std::to_string(godot::DSPreloader::get_unbuilt_cpu_prewarm_count(tag)) +
				" unbuilt_total=" + std::to_string(godot::DSPreloader::get_unbuilt_prewarm_count(tag)) +
				" progress=(" + std::to_string(progress.x) + "," + std::to_string(progress.y) + ")");
		return;
	}
	GDEX_ASSERT_TRUE(texture.is_valid());
	godot::Ref<godot::ImageTexture> image_texture = texture;
	GDEX_ASSERT_TRUE(image_texture.is_valid());
	const godot::Ref<godot::Image> image = image_texture->get_image();
	GDEX_ASSERT_TRUE(image.is_valid());
	const godot::PackedByteArray decoded = image->get_data();
	GDEX_ASSERT_EQ(decoded.size(), source.size());
	GDEX_EXPECT_TRUE(memcmp(decoded.ptr(), source.ptr(), static_cast<size_t>(source.size())) == 0);
}

// A chunked .dstex whose chunk table is corrupt must fail closed during
// resolution: no payload, no request, nothing tracked. Before that contract
// existed the preloader reclassified the file as unchunked, because a v3 mip
// table already stores the first chunk offset and the summed chunk sizes, so
// the downgraded payload looked valid and expanded to ONE whole-mip request
// over concatenated per-chunk streams (see the 4-vs-1 progress split below).
// Headless-safe and backend-independent: the rejection happens before a
// backend or a GPU path is selected, so the GPU entry point must agree.
GDEX_TEST_T(chunked_prewarm, corrupt_chunk_table_tracks_nothing, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}

	const char *valid_path = "user://gdextest_chunked_corrupt_src.dstex";
	const char *corrupt_path = "user://gdextest_chunked_corrupt_patched.dstex";
	// Registered before the cache: teardowns run LIFO, so the cache is torn
	// down before its request paths disappear.
	track_cleanup(ctx, valid_path);
	track_cleanup(ctx, corrupt_path);

	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	GDEX_ASSERT_EQ((int64_t)writer->write_to_file(godot::String(valid_path), make_noise(), kSize, kSize,
						   godot::Image::FORMAT_RGBA8, kMipCount, 1, false, false, 0, 0, 0, 256),
			(int64_t)godot::OK);

	const godot::Dictionary valid_header = writer->read_header(godot::String(valid_path));
	GDEX_ASSERT_TRUE(!valid_header.is_empty());
	GDEX_ASSERT_TRUE(static_cast<bool>(valid_header["chunked"]));
	const godot::PackedInt32Array counts = valid_header["mip_chunk_counts"];
	GDEX_ASSERT_EQ((int64_t)counts[0], (int64_t)16);

	// Chunk table follows the v3 header + one 24-byte mip entry; each
	// DSChunkEntry is offset(u64) / compressed_size(u32) / uncompressed_size(u32).
	const int64_t chunk_table = (int64_t)sizeof(godot::DSTexHeaderV3) + (int64_t)sizeof(godot::DSTexMipEntryV2);
	godot::PackedByteArray bytes = read_bytes(valid_path);
	GDEX_ASSERT_TRUE(bytes.size() > chunk_table + 16);
	put_u32(bytes, chunk_table + 12, 0); // entry[0].uncompressed_size
	GDEX_ASSERT_TRUE(write_bytes(corrupt_path, bytes));
	GDEX_ASSERT_TRUE(writer->read_header(godot::String(corrupt_path)).is_empty());

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	godot::DSPreloader::shutdown();

	godot::PackedStringArray valid_paths;
	valid_paths.push_back(godot::String(valid_path));
	const uint64_t control_tag = godot::DSPreloader::prewarm_async(valid_paths);
	GDEX_ASSERT_TRUE(control_tag != 0);
	godot::PackedStringArray corrupt_paths;
	corrupt_paths.push_back(godot::String(corrupt_path));
	const uint64_t tag = godot::DSPreloader::prewarm_async(corrupt_paths);
	GDEX_ASSERT_TRUE(tag != 0);
	const uint64_t tag_gpu = godot::DSPreloader::prewarm_gpu_async(corrupt_paths, 16, true);
	GDEX_ASSERT_TRUE(tag_gpu != 0);
	ctx.add_teardown([ds, cache, control_tag, tag, tag_gpu]() {
		ds->cancel_prewarm(control_tag);
		ds->cancel_prewarm(tag);
		ds->cancel_prewarm(tag_gpu);
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	// Positive control: the same writer output, unpatched, still expands one
	// request per chunk. Only the denominator is asserted: the completed count
	// may already be moving on FallbackBackend workers by the time this line
	// runs, while the total is fixed at resolution time and is exactly what
	// separates "chunked" from "downgraded" (16 requests vs 1). Without some
	// control a zero total below could just mean the fixture never resolved.
	const godot::Vector2i control = ds->get_prewarm_progress(control_tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(control.y), (int64_t)16);

	// The corrupt file is rejected during resolution: nothing tracked, nothing
	// pending, no stream work, no texture, and it is not marked in flight.
	GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(tag), 0);
	GDEX_EXPECT_EQ(godot::DSPreloader::get_pending_prewarm_count(tag), 0);
	const godot::Vector2i progress = ds->get_prewarm_progress(tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.x), (int64_t)0);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.y), (int64_t)0);
	GDEX_EXPECT_FALSE(cache->get_cached(godot::String(corrupt_path), godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_texture_pending(godot::String(corrupt_path)));

	// The GPU entry point shares resolution, so it must agree.
	GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(tag_gpu), 0);
	const godot::Vector2i gpu_progress = ds->get_prewarm_progress(tag_gpu);
	GDEX_EXPECT_EQ(static_cast<int64_t>(gpu_progress.x), (int64_t)0);
	GDEX_EXPECT_EQ(static_cast<int64_t>(gpu_progress.y), (int64_t)0);
}

// The paced CPU path locks its tag total at resolution time through
// count_cpu_requests_for_payload(). That helper used to count mips only, while
// expand_requests() emits one request per chunk for a chunked v3 payload, so a
// 4K/8K texture reported complete while the remaining chunks were still
// streaming. No stream work is pumped here: the total is fixed synchronously
// by prewarm_cpu_paced_async(), which keeps the red/green deterministic and
// headless-safe.
GDEX_TEST_T(chunked_prewarm, paced_cpu_prewarm_counts_chunks, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}

	const char *path = "user://gdextest_chunked_paced_prewarm.dstex";
	track_cleanup(ctx, path);

	const godot::PackedByteArray source = make_noise();
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_EQ(dstex->write_to_file(godot::String(path), source, kSize, kSize,
						   godot::Image::FORMAT_RGBA8, kMipCount, 1, false, false, 0, 0, 0, 256),
			godot::OK);
	const godot::Dictionary header = dstex->read_header(godot::String(path));
	GDEX_ASSERT_TRUE(!header.is_empty());
	GDEX_ASSERT_TRUE(static_cast<bool>(header["chunked"]));
	const godot::PackedInt32Array counts = header["mip_chunk_counts"];
	int64_t expected_requests = 0;
	for (int64_t mip = 0; mip < counts.size(); ++mip) {
		expected_requests += counts[mip] > 1 ? counts[mip] : 1;
	}
	GDEX_ASSERT_EQ(expected_requests, (int64_t)16);

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	godot::DSPreloader::shutdown();

	godot::PackedStringArray paths;
	paths.push_back(godot::String(path));
	const uint64_t tag = godot::DSPreloader::prewarm_cpu_paced_async(paths);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, cache, tag]() {
		ds->cancel_prewarm(tag);
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	// Nothing has been pumped yet, so no completion can race the total.
	// At HEAD this is mip_count (1); with the fix it is the chunk count (16).
	GDEX_EXPECT_EQ(godot::DSPreloader::get_queued_cpu_prewarm_count(tag), 1);
	const godot::Vector2i progress = ds->get_prewarm_progress(tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.x), (int64_t)0);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.y), expected_requests);
}

GDEX_TEST_T(layered_prewarm, cpu_prewarm_builds_texture2darray, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::Time *time = godot::Time::get_singleton();
	godot::OS *os = godot::OS::get_singleton();
	if (time == nullptr || os == nullptr) {
		GDEX_SKIP("Time/OS singletons unavailable.");
	}

	const char *path = "user://gdextest_layered_prewarm.dstex";
	track_cleanup(ctx, path);
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	godot::TypedArray<godot::PackedByteArray> layers;
	for (int i = 0; i < 2; ++i) {
		godot::PackedByteArray data;
		data.resize(64 * 64 * 4);
		uint8_t *bytes = data.ptrw();
		for (int64_t b = 0; b < data.size(); ++b) {
			bytes[b] = static_cast<uint8_t>((b * 17 + i * 29) & 0xFF);
		}
		layers.push_back(data);
	}
	GDEX_ASSERT_EQ(static_cast<int64_t>(writer->write_layered_to_file(
			godot::String(path), layers, 64, 64, godot::Image::FORMAT_RGBA8, 1, 0)),
			static_cast<int64_t>(godot::OK));

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	godot::DSPreloader::shutdown();
	godot::PackedStringArray paths;
	paths.push_back(godot::String(path));
	const uint64_t tag = godot::DSPreloader::prewarm_async(paths);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, cache, tag]() {
		ds->cancel_prewarm(tag);
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	const uint64_t deadline = time->get_ticks_msec() + 5000;
	godot::Ref<godot::Texture> texture;
	while (time->get_ticks_msec() < deadline) {
		if (ds->has_stream_pending()) {
			ds->flush_stream_async();
		}
		ds->collect_completed_results();
		cache->poll_completed(tag, 0, 4000);
		texture = cache->get_cached_texture(godot::String(path), godot::DSTextureCache::CACHE_MODE_REUSE);
		if (texture.is_valid()) {
			break;
		}
		os->delay_msec(10);
	}
	if (texture.is_null()) {
		const godot::Vector2i progress = ds->get_prewarm_progress(tag);
		godot::UtilityFunctions::print("[layered_prewarm] done=", progress.x, " total=", progress.y,
				" queued=", godot::DSPreloader::get_queued_cpu_prewarm_count(tag),
				" unbuilt=", cache->get_unbuilt_prewarm_count(tag));
	}
	GDEX_ASSERT_TRUE(texture.is_valid());
	godot::Ref<godot::TextureLayered> layered = texture;
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_EQ(layered->get_layers(), 2);
	GDEX_EXPECT_EQ(layered->get_width(), 64);
	GDEX_EXPECT_EQ(layered->get_height(), 64);
}

// Budget-aware admission: max_entries 2 admits against the soft cap (2), so
// the first two of four paths are queued and resident with zero prewarm
// evictions, while the remaining two are deferred, not marked prewarmed, and
// load on demand afterward.
GDEX_TEST_T(prewarm_budget, truncates_entry_cap_and_defers_tail, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::OS *os = godot::OS::get_singleton();
	godot::Time *time = godot::Time::get_singleton();
	if (os == nullptr || time == nullptr) {
		GDEX_SKIP("OS/Time singletons unavailable.");
	}

	constexpr int kCount = 4;
	godot::String paths[kCount];
	godot::PackedStringArray path_list;
	for (int i = 0; i < kCount; ++i) {
		paths[i] = "user://gdextest_prewarm_budget_entry_" + godot::String::num_int64(i) + ".dstex";
		track_cleanup_string(ctx, paths[i]);
		if (!write_rgba8_dstex(paths[i], 64, 64, 0x1100u + static_cast<uint32_t>(i))) {
			GDEX_ABORT_TEST("fixture DSTex write failed");
		}
		path_list.push_back(paths[i]);
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2); // soft cap = 2
	cache->set_max_vram_mb(0);
	cache->clear();
	godot::DSPreloader::shutdown();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	cache->_reset_prewarm_eviction_stats_for_testing();
#endif
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	const uint64_t tag = godot::DSPreloader::prewarm_async(path_list);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
	});

	const godot::Vector2i admitted_progress = ds->get_prewarm_progress(tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(admitted_progress.y), static_cast<int64_t>(2));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(paths[0]));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(paths[1]));
	GDEX_EXPECT_FALSE(godot::DSPreloader::was_texture_prewarmed(paths[2]));
	GDEX_EXPECT_FALSE(godot::DSPreloader::was_texture_prewarmed(paths[3]));

	if (!settle_prewarm(ds, cache, tag, os, time, 20000)) {
		const godot::Vector2i progress = ds->get_prewarm_progress(tag);
		GDEX_FAIL(std::string("budgeted prewarm did not settle (done=") + std::to_string(progress.x) +
				", total=" + std::to_string(progress.y) + ").");
		return;
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	GDEX_EXPECT_EQ(cache->_get_prewarm_eviction_count_for_testing(), static_cast<int64_t>(0));
#endif
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(2));
	GDEX_EXPECT_TRUE(cache->get_cached(paths[0], godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[1], godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[2], godot::DSTextureCache::CACHE_MODE_REUSE).is_null());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[3], godot::DSTextureCache::CACHE_MODE_REUSE).is_null());

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	const godot::Variant loaded = loader->_load(paths[3], godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_REUSE);
	godot::Ref<godot::Texture2D> loaded_tex(loaded);
	GDEX_ASSERT_TRUE(loaded_tex.is_valid());
	GDEX_EXPECT_EQ(loaded_tex->get_width(), 64);
	GDEX_EXPECT_EQ(loaded_tex->get_height(), 64);
}

// Active-scene prewarm is not deferred by the retention VRAM byte budget: a
// 1 MiB retention cap with four 512 KiB payloads still admits all four through
// the entry cap (16) and keeps them cached (2 MiB, over the retention target)
// with zero prewarm evictions. The retention cap applies to ordinary eviction
// after entries are consumed/cleared.
GDEX_TEST_T(prewarm_budget, retention_byte_cap_does_not_defer_active_prewarm, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::OS *os = godot::OS::get_singleton();
	godot::Time *time = godot::Time::get_singleton();
	if (os == nullptr || time == nullptr) {
		GDEX_SKIP("OS/Time singletons unavailable.");
	}

	constexpr uint64_t kPayloadBytes = 256ULL * 512ULL * 4ULL; // 512 KiB
	constexpr int kCount = 4;
	godot::String paths[kCount];
	godot::PackedStringArray path_list;
	for (int i = 0; i < kCount; ++i) {
		paths[i] = "user://gdextest_prewarm_budget_byte_" + godot::String::num_int64(i) + ".dstex";
		track_cleanup_string(ctx, paths[i]);
		if (!write_rgba8_dstex(paths[i], 256, 512, 0x2200u + static_cast<uint32_t>(i))) {
			GDEX_ABORT_TEST("fixture DSTex write failed");
		}
		GDEX_ASSERT_EQ(dstex_payload_bytes(paths[i]), kPayloadBytes);
		path_list.push_back(paths[i]);
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(16);
	cache->set_max_vram_mb(1); // 1 MiB byte cap
	cache->clear();
	godot::DSPreloader::shutdown();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	cache->_reset_prewarm_eviction_stats_for_testing();
#endif
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	const uint64_t tag = godot::DSPreloader::prewarm_async(path_list);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
	});

	const godot::Vector2i admitted_progress = ds->get_prewarm_progress(tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(admitted_progress.y), static_cast<int64_t>(4));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(paths[0]));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(paths[1]));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(paths[2]));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(paths[3]));

	if (!settle_prewarm(ds, cache, tag, os, time, 20000)) {
		const godot::Vector2i progress = ds->get_prewarm_progress(tag);
		GDEX_FAIL(std::string("byte-budget prewarm did not settle (done=") + std::to_string(progress.x) +
				", total=" + std::to_string(progress.y) + ").");
		return;
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	GDEX_EXPECT_EQ(cache->_get_prewarm_eviction_count_for_testing(), static_cast<int64_t>(0));
#endif
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(4));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(4ULL * kPayloadBytes));
	GDEX_EXPECT_GT(cache->get_cached_bytes(), static_cast<int64_t>(1024LL * 1024LL));
	GDEX_EXPECT_TRUE(cache->get_cached(paths[0], godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[1], godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[2], godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[3], godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
}

// A single payload larger than the retention byte cap is still prewarmed:
// active-scene admission is gated by the entry budget, not retention bytes.
GDEX_TEST_T(prewarm_budget, admits_single_payload_larger_than_byte_cap, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::OS *os = godot::OS::get_singleton();
	godot::Time *time = godot::Time::get_singleton();
	if (os == nullptr || time == nullptr) {
		GDEX_SKIP("OS/Time singletons unavailable.");
	}

	constexpr uint64_t kPayloadBytes = 512ULL * 768ULL * 4ULL; // 1.5 MiB
	const godot::String path = "user://gdextest_prewarm_budget_oversize.dstex";
	track_cleanup_string(ctx, path);
	if (!write_rgba8_dstex(path, 512, 768, 0x3300u)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	GDEX_ASSERT_EQ(dstex_payload_bytes(path), kPayloadBytes);

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(16);
	cache->set_max_vram_mb(1); // 1 MiB byte cap, smaller than the 1.5 MiB payload
	cache->clear();
	godot::DSPreloader::shutdown();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	cache->_reset_prewarm_eviction_stats_for_testing();
#endif
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	godot::PackedStringArray path_list;
	path_list.push_back(path);
	const uint64_t tag = godot::DSPreloader::prewarm_async(path_list);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
	});
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_prewarm_progress(tag).y), static_cast<int64_t>(1));

	if (!settle_prewarm(ds, cache, tag, os, time, 20000)) {
		GDEX_FAIL("single oversize prewarm did not settle.");
		return;
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	GDEX_EXPECT_EQ(cache->_get_prewarm_eviction_count_for_testing(), static_cast<int64_t>(0));
#endif
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(cache->get_cached(path, godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
}

// The paced CPU entry point applies the same prefix admission before queueing.
GDEX_TEST_T(prewarm_budget, cpu_paced_truncates_before_queueing, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}

	constexpr int kCount = 3;
	godot::PackedStringArray path_list;
	for (int i = 0; i < kCount; ++i) {
		const godot::String path = "user://gdextest_prewarm_budget_paced_" + godot::String::num_int64(i) + ".dstex";
		track_cleanup_string(ctx, path);
		if (!write_rgba8_dstex(path, 64, 64, 0x4400u + static_cast<uint32_t>(i))) {
			GDEX_ABORT_TEST("fixture DSTex write failed");
		}
		path_list.push_back(path);
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(1); // soft cap = 1
	cache->set_max_vram_mb(0);
	cache->clear();
	godot::DSPreloader::shutdown();
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	const uint64_t tag = godot::DSPreloader::prewarm_cpu_paced_async(path_list);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
	});

	GDEX_EXPECT_EQ(godot::DSPreloader::get_queued_cpu_prewarm_count(tag), 1);
	const godot::Vector2i progress = ds->get_prewarm_progress(tag);
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.x), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(progress.y), static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(path_list[0]));
	GDEX_EXPECT_FALSE(godot::DSPreloader::was_texture_prewarmed(path_list[1]));
	GDEX_EXPECT_FALSE(godot::DSPreloader::was_texture_prewarmed(path_list[2]));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(0));
}

// The GPU entry point shares admission: with prefer_gpu=false it stays on the
// memory route here, so the test is headless-safe and still exercises the
// prewarm_gpu_async() admission placement.
GDEX_TEST_T(prewarm_budget, gpu_entry_point_truncates_prefix, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::OS *os = godot::OS::get_singleton();
	godot::Time *time = godot::Time::get_singleton();
	if (os == nullptr || time == nullptr) {
		GDEX_SKIP("OS/Time singletons unavailable.");
	}

	constexpr int kCount = 3;
	godot::String paths[kCount];
	godot::PackedStringArray path_list;
	for (int i = 0; i < kCount; ++i) {
		paths[i] = "user://gdextest_prewarm_budget_gpu_" + godot::String::num_int64(i) + ".dstex";
		track_cleanup_string(ctx, paths[i]);
		if (!write_rgba8_dstex(paths[i], 64, 64, 0x5500u + static_cast<uint32_t>(i))) {
			GDEX_ABORT_TEST("fixture DSTex write failed");
		}
		path_list.push_back(paths[i]);
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(1); // soft cap = 1
	cache->set_max_vram_mb(0);
	cache->clear();
	godot::DSPreloader::shutdown();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	cache->_reset_prewarm_eviction_stats_for_testing();
#endif
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	const uint64_t tag = godot::DSPreloader::prewarm_gpu_async(path_list, 16, false);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
	});
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_prewarm_progress(tag).y), static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(godot::DSPreloader::was_texture_prewarmed(paths[0]));
	GDEX_EXPECT_FALSE(godot::DSPreloader::was_texture_prewarmed(paths[1]));
	GDEX_EXPECT_FALSE(godot::DSPreloader::was_texture_prewarmed(paths[2]));

	if (!settle_prewarm(ds, cache, tag, os, time, 20000)) {
		const godot::Vector2i progress = ds->get_prewarm_progress(tag);
		GDEX_FAIL(std::string("gpu-entry prewarm did not settle (done=") + std::to_string(progress.x) +
				", total=" + std::to_string(progress.y) + ").");
		return;
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	GDEX_EXPECT_EQ(cache->_get_prewarm_eviction_count_for_testing(), static_cast<int64_t>(0));
#endif
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(cache->get_cached(paths[0], godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[1], godot::DSTextureCache::CACHE_MODE_REUSE).is_null());
	GDEX_EXPECT_TRUE(cache->get_cached(paths[2], godot::DSTextureCache::CACHE_MODE_REUSE).is_null());
}
