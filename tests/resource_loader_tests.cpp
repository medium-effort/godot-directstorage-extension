#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "integration/ds_preloader.h"
#include "integration/ds_resource_format_loader.h"
#include "integration/ds_texture_cache.h"
#include "formats/dspkg_format.h"
#include "formats/dstex_format.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/resource_format_loader.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/texture2d_array.hpp>
#include <godot_cpp/classes/texture2d_array_rd.hpp>
#include <godot_cpp/classes/texture2drd.hpp>
#include <godot_cpp/classes/texture_layered.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

// Live-engine suite for DSResourceFormatLoader (covers the same area as
// project/headless_tests/test_integration.gd loader sections — which stay
// authoritative and are NOT touched — plus the res://textures.dspkg half of
// test_dspkg_alignment.gd).
//
// Real API from src/integration/ds_resource_format_loader.h (verified):
//   _get_recognized_extensions / _recognize_path / _handles_type /
//   _get_resource_type / _exists /
//   _load(p_path, p_original_path, p_use_sub_threads, p_cache_mode).
// Linkage note: compile-in decided, consumer_extension NOT
// configured, so the real extension is absent at runtime — DSContext and
// DSTextureCache singletons are null unless a test provisions them below.
// Consequences, handled explicitly:
// - The loader is instantiated directly (memnew needs no ClassDB
//   registration) and exercised through its real C++ virtuals.
// - DSContext stays null: _load takes the CPU fallback
//   (FileAccess + GDeflate + ImageTexture), which is deterministic headless
//   and exercises the CPU fallback path. No D3D12 device is required.
// - DSTextureCache is self-provisioned per test (instantiate sets the
//   singleton; set_enabled(true) arms store/get which are enabled-gated;
//   ctx.add_teardown() unrefs it so no Ref outlives the test and later
//   tests see a clean singleton).
// - Loader instances are stack Refs: each destructor invalidates the
//   loader-local res://textures.dspkg resolution cache, so staging/removing
//   the archive in one test cannot poison another regardless of run order.
// Fixtures: .dstex/.dspkg files are self-staged at runtime (DSTex writer +
// DSPkg builder + copy to res://textures.dspkg, removed afterwards), so this
// suite needs NO new staged assets. The only static fixture referenced is
// res://project/test_assets/test.png (negative interception case); if it is
// absent that test skips with the missing-asset message.

// Engine <-> cache contract: the loader forwards ResourceFormatLoader cache
// modes straight into DSTextureCache::store/get_cached, so the enumerators
// must agree. Header-only check — no link dependency.
static_assert(godot::ResourceFormatLoader::CACHE_MODE_IGNORE == godot::DSTextureCache::CACHE_MODE_IGNORE, "cache mode IGNORE parity");
static_assert(godot::ResourceFormatLoader::CACHE_MODE_REUSE == godot::DSTextureCache::CACHE_MODE_REUSE, "cache mode REUSE parity");
static_assert(godot::ResourceFormatLoader::CACHE_MODE_REPLACE == godot::DSTextureCache::CACHE_MODE_REPLACE, "cache mode REPLACE parity");

namespace {

constexpr int LOADER_TEX_WIDTH = 64;
constexpr int LOADER_TEX_HEIGHT = 4;
// 64x4 RGBA8 single mip, natural (unpadded) layout: 64*4 bytes/row x 4 rows.
constexpr int64_t LOADER_PAYLOAD_SIZE = 1024;

godot::PackedByteArray make_pattern_payload(int64_t p_size) {
	godot::PackedByteArray payload;
	payload.resize(p_size);
	for (int64_t i = 0; i < p_size; ++i) {
		payload[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
	}
	return payload;
}

// Writes a loose v1 .dstex via the real DSTex writer. Returns false on failure.
bool write_loose_dstex(const char *p_path) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	godot::Error err = dstex->write_to_file(
			godot::String(p_path), make_pattern_payload(LOADER_PAYLOAD_SIZE),
			LOADER_TEX_WIDTH, LOADER_TEX_HEIGHT, godot::Image::FORMAT_RGBA8, 1, 1);
	return err == godot::OK;
}

void remove_user_file(const char *p_path);

bool write_unchunked_zstd_dstex(const char *p_path) {
	const char *source_path = "user://gdextest_loader_zstd_gate_src.dstex";
	remove_user_file(source_path);
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	if (dstex->write_to_file(godot::String(source_path), make_pattern_payload(LOADER_PAYLOAD_SIZE),
				LOADER_TEX_WIDTH, LOADER_TEX_HEIGHT, godot::Image::FORMAT_RGBA8, 1, 0,
				false, false, 0, 0, 0, 0) != godot::OK) {
		return false;
	}
	godot::PackedByteArray repacked = dstex->repack_with_compression_to_buffer(
			godot::String(source_path), static_cast<int>(godot::DSCompressionFormat::ZSTD), 3, -1);
	remove_user_file(source_path);
	if (repacked.is_empty()) {
		return false;
	}
	godot::Ref<godot::FileAccess> out = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::WRITE);
	if (out.is_null() || !out->is_open()) {
		return false;
	}
	out->store_buffer(repacked);
	out->flush();
	out->seek_end(0);
	const bool ok = out->get_error() == godot::OK && out->get_position() == static_cast<uint64_t>(repacked.size());
	out->close();
	return ok;
}

// NPOT v3 fixture: 100x52 RGBA8 storage, 100x50 logical (Phase 3 item 2).
// Natural layout payload: 100*4 bytes/row x 52 rows = 20800 bytes.
constexpr int NPOT_STORAGE_WIDTH = 100;
constexpr int NPOT_STORAGE_HEIGHT = 52;
constexpr int NPOT_LOGICAL_WIDTH = 100;
constexpr int NPOT_LOGICAL_HEIGHT = 50;
constexpr int64_t NPOT_PAYLOAD_SIZE = 20800;

bool write_npot_v3_dstex(const char *p_path) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	godot::Error err = dstex->write_to_file(
			godot::String(p_path), make_pattern_payload(NPOT_PAYLOAD_SIZE),
			NPOT_STORAGE_WIDTH, NPOT_STORAGE_HEIGHT, godot::Image::FORMAT_RGBA8,
			1, 1, false, false, NPOT_LOGICAL_WIDTH, NPOT_LOGICAL_HEIGHT);
	return err == godot::OK;
}

bool write_layered_loader_dstex(const char *p_path) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	godot::TypedArray<godot::PackedByteArray> layers;
	for (int layer = 0; layer < 2; ++layer) {
		godot::PackedByteArray data = make_pattern_payload(LOADER_PAYLOAD_SIZE);
		for (int64_t i = 0; i < data.size(); ++i) {
			data[i] = static_cast<uint8_t>((data[i] + layer * 17) & 0xFF);
		}
		layers.push_back(data);
	}
	return dstex->write_layered_to_file(godot::String(p_path), layers,
			LOADER_TEX_WIDTH, LOADER_TEX_HEIGHT, godot::Image::FORMAT_RGBA8, 1) == godot::OK;
}

void remove_user_file(const char *p_path) {
	godot::Ref<godot::DirAccess> dir = godot::DirAccess::open("user://");
	if (dir.is_valid()) {
		godot::Error err = dir->remove(godot::String(p_path));
		(void)err;
	}
}

// Releases the DirectStorage context so the Win32 backend drops any IDStorageFile
// handle a batch still owns. Handles now close when the owning batch retires, so
// this only matters for a request that is still in flight; keeping it here means
// staging never races a live handle. A file opened by DirectStorage cannot be
// removed or replaced: remove fails with a sharing violation and Godot's
// safe-save copy commit is rolled back while still reporting success. Any test
// that stages over res://textures.dspkg after a GPU load releases first.
void shutdown_ds_singleton() {
	godot::Engine *engine = godot::Engine::get_singleton();
	if (engine && engine->has_singleton(godot::StringName("DSContext"))) {
		godot::Object *ds = engine->get_singleton(godot::StringName("DSContext"));
		if (ds != nullptr) {
			ds->call(godot::StringName("shutdown_ds"));
		}
	}
}

// Builds a single-entry .dspkg at p_dspkg_path indexing p_virtual_path and
// copies it to the well-known res://textures.dspkg logical path (mirrors
// test_dspkg_alignment.gd). Registers a teardown so the archive is removed
// even when the body aborts. Returns false when any step fails.
//
// Staging is release + remove + copy + reopen-verify with one retry, never the
// copy return code alone: a stale or locked res://textures.dspkg poisons every
// later resolve, and the copy has reported success over live scan windows.
// On failure the exact step is logged so a locked destination is
// distinguishable from a corrupt one.
bool stage_textures_dspkg(::gdextest::TestContext &ctx, const char *p_dstex_path, const char *p_dspkg_path, const char *p_virtual_path, bool p_release_context = true, const char *p_second_virtual_path = nullptr, bool p_write_npot_v3 = false, bool p_write_layered = false) {
	if (p_release_context) {
		shutdown_ds_singleton();
	}
	const bool source_ok = p_write_layered ? write_layered_loader_dstex(p_dstex_path)
			: (p_write_npot_v3 ? write_npot_v3_dstex(p_dstex_path) : write_loose_dstex(p_dstex_path));
	if (!source_ok) {
		return false;
	}
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	if (builder.is_null()) {
		return false;
	}
	if (builder->create(godot::String(p_dspkg_path)) != godot::OK) {
		return false;
	}
	if (builder->add_texture(godot::String(p_virtual_path), godot::String(p_dstex_path)) != godot::OK) {
		return false;
	}
	if (p_second_virtual_path != nullptr &&
			builder->add_texture(godot::String(p_second_virtual_path), godot::String(p_dstex_path)) != godot::OK) {
		return false;
	}
	if (builder->finalize() != godot::OK) {
		return false;
	}

	int64_t built_len = -1;
	{
		godot::Ref<godot::FileAccess> built = godot::FileAccess::open(godot::String(p_dspkg_path), godot::FileAccess::READ);
		if (built.is_valid()) {
			built_len = built->get_length();
			built->close();
		}
	}

	auto verify_staged = [&](int64_t &r_staged_len, godot::Error &r_open_err,
			int64_t &r_entries, bool &r_has_texture) -> bool {
		r_staged_len = -1;
		r_open_err = godot::ERR_CANT_OPEN;
		r_entries = -1;
		r_has_texture = false;
		if (!godot::FileAccess::file_exists(godot::String("res://textures.dspkg"))) {
			return false;
		}
		godot::Ref<godot::FileAccess> staged = godot::FileAccess::open(godot::String("res://textures.dspkg"), godot::FileAccess::READ);
		if (staged.is_valid()) {
			r_staged_len = staged->get_length();
			staged->close();
		}
		godot::Ref<godot::DSPkg> verify;
		verify.instantiate();
		if (verify.is_valid()) {
			r_open_err = verify->open(godot::String("res://textures.dspkg"));
			r_entries = verify->get_entry_count();
			r_has_texture = verify->has_texture(godot::String(p_virtual_path));
		}
		// Godot's safe-save commit rolls back when the destination is briefly
		// locked but still reports a successful copy. The byte count is the only
		// cheap proof that the file on disk is the archive we just built.
		return r_open_err == godot::OK && r_has_texture && r_staged_len == built_len;
	};

	auto install_teardown = [&ctx]() {
		ctx.add_teardown([]() {
			shutdown_ds_singleton();
			(void)godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
			(void)godot::DirAccess::remove_absolute(godot::String("res://.gdextest_textures_stage.dspkg"));
		});
	};

	const char *tmp_path = "res://.gdextest_textures_stage.dspkg";
	godot::OS *os = godot::OS::get_singleton();
	auto try_stage = [&]() -> bool {
		for (int attempt = 0; attempt < 3; ++attempt) {
			int64_t staged_len = -1;
			godot::Error open_err = godot::ERR_CANT_OPEN;
			int64_t entries = -1;
			bool has_texture = false;

			godot::Error remove_err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
			godot::Error copy_err = godot::DirAccess::copy_absolute(godot::String(p_dspkg_path), godot::String("res://textures.dspkg"));
			if (verify_staged(staged_len, open_err, entries, has_texture)) {
				return true;
			}
			godot::UtilityFunctions::push_warning(
					"stage_textures_dspkg remove+copy attempt ", attempt,
					": remove=", static_cast<int64_t>(remove_err),
					" copy=", static_cast<int64_t>(copy_err),
					" built_len=", built_len,
					" staged_len=", staged_len,
					" open=", static_cast<int64_t>(open_err),
					" entries=", entries,
					" has_texture=", has_texture);

			// Retry through a different kernel operation: stage a fresh file and
			// rename it over the destination. An AV/editor scan can block the
			// safe-save replacement of an existing file while leaving the rename
			// of a newly created file unaffected.
			(void)godot::DirAccess::remove_absolute(godot::String(tmp_path));
			godot::Error tmp_err = godot::DirAccess::copy_absolute(godot::String(p_dspkg_path), godot::String(tmp_path));
			godot::Error rename_err = godot::DirAccess::rename_absolute(godot::String(tmp_path), godot::String("res://textures.dspkg"));
			if (verify_staged(staged_len, open_err, entries, has_texture)) {
				(void)godot::DirAccess::remove_absolute(godot::String(tmp_path));
				return true;
			}
			godot::UtilityFunctions::push_warning(
					"stage_textures_dspkg temp+rename attempt ", attempt,
					": temp_copy=", static_cast<int64_t>(tmp_err),
					" rename=", static_cast<int64_t>(rename_err),
					" built_len=", built_len,
					" staged_len=", staged_len,
					" open=", static_cast<int64_t>(open_err),
					" entries=", entries,
					" has_texture=", has_texture);
			(void)godot::DirAccess::remove_absolute(godot::String(tmp_path));
			if (os != nullptr) {
				os->delay_msec(250 * (attempt + 1));
			}
		}
		return false;
	};

	if (try_stage()) {
		install_teardown();
		return true;
	}

	// A live cached handle can outlive the batch completion that the no-release
	// contract relies on, and an AV scan can hold the file past the retry window.
	// Release the context once to force every handle closed, then restore it so
	// the caller's loader keeps working. The TOC-refresh assertion still uses a
	// single loader instance across the replacement.
	godot::Engine *engine = godot::Engine::get_singleton();
	godot::Object *ds_obj = (engine != nullptr && engine->has_singleton(godot::StringName("DSContext")))
			? engine->get_singleton(godot::StringName("DSContext")) : nullptr;
	const bool restore_context = ds_obj != nullptr &&
			static_cast<bool>(ds_obj->call(godot::StringName("is_initialized")));
	godot::UtilityFunctions::push_warning("stage_textures_dspkg: no-release staging failed; releasing DSContext to drop live handles.");
	shutdown_ds_singleton();
	if (os != nullptr) {
		os->delay_msec(250);
	}
	if (!try_stage()) {
		return false;
	}
	if (restore_context) {
		ds_obj->call(godot::StringName("initialize_ds"));
	}
	install_teardown();
	return true;
}

bool wait_for_flag(const std::atomic<bool> &p_flag, int p_timeout_ms) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(p_timeout_ms);
	while (!p_flag.load() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return p_flag.load();
}

} // namespace

// --- Interception: recognized extensions -------------------------------------

GDEX_TEST_T(loader, recognized_extensions_cover_dstex_and_dspkg, TAG_INTEGRATION) {
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	godot::PackedStringArray exts = loader->_get_recognized_extensions();
	GDEX_EXPECT_TRUE(exts.has("dstex"));
	GDEX_EXPECT_TRUE(exts.has("dspkg"));
}

// --- Interception: handled types ----------------------------------------------

GDEX_TEST_T(loader, handles_type_accepts_2d_family_rejects_layered, TAG_INTEGRATION) {
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const godot::StringName empty_type(godot::String(""));
	const godot::StringName tex2d(godot::String("Texture2D"));
	const godot::StringName compressed(godot::String("CompressedTexture2D"));
	const godot::StringName resource(godot::String("Resource"));
	const godot::StringName texture(godot::String("Texture"));
	const godot::StringName texture3d(godot::String("Texture3D"));
	const godot::StringName texture2d_array(godot::String("Texture2DArray"));
	const godot::StringName cubemap(godot::String("Cubemap"));

	GDEX_EXPECT_TRUE(loader->_handles_type(empty_type));
	GDEX_EXPECT_TRUE(loader->_handles_type(tex2d));
	GDEX_EXPECT_TRUE(loader->_handles_type(compressed));
	GDEX_EXPECT_TRUE(loader->_handles_type(resource));
	GDEX_EXPECT_TRUE(loader->_handles_type(texture));
	// Rejection is silent by contract: this is a query predicate the engine
	// calls for every registered loader, so no engine error may be logged here.
	GDEX_EXPECT_FALSE(loader->_handles_type(texture3d));
	// Layered 2D textures are served by the same container; 3D and Cubemap stay
	// silent rejections until a consumer exists for them.
	GDEX_EXPECT_TRUE(loader->_handles_type(texture2d_array));
	GDEX_EXPECT_FALSE(loader->_handles_type(cubemap));
}

// --- Interception: .dstex paths, claim-vs-existence split ---------------------

GDEX_TEST_T(loader, recognize_path_intercepts_dstex, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_012_loose.dstex";
	if (!write_loose_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const godot::StringName tex2d(godot::String("Texture2D"));
	const godot::String res_path(dstex_path);

	GDEX_EXPECT_TRUE(loader->_recognize_path(res_path, tex2d));
	GDEX_EXPECT_TRUE(loader->_get_resource_type(res_path) == godot::String("Texture2D"));
	GDEX_EXPECT_TRUE(loader->_exists(res_path));

	// Physical source images belong to the importer, not this loader, even
	// when they exist on disk (static fixture asset, no staging needed).
	const godot::String png_fixture("res://project/test_assets/test.png");
	if (!godot::FileAccess::file_exists(png_fixture)) {
		GDEX_SKIP("fixture asset missing: project/test_assets/test.png (assets glob project/test_assets/**/* did not stage it)");
	}
	GDEX_EXPECT_FALSE(loader->_recognize_path(png_fixture, tex2d));

	// Extension claim is path-based: a missing .dstex is still intercepted
	// (recognition true) while existence/load correctly report absent.
	const godot::String missing_dstex("user://gdextest_loader_012_nonexistent.dstex");
	GDEX_EXPECT_TRUE(loader->_recognize_path(missing_dstex, tex2d));
	GDEX_EXPECT_FALSE(loader->_exists(missing_dstex));
	godot::Variant missing_result = loader->_load(missing_dstex, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_EXPECT_TRUE(missing_result.get_type() == godot::Variant::NIL);

	remove_user_file(dstex_path);
}

// --- Load: loose .dstex with CACHE_MODE_IGNORE ---------------------------------

GDEX_TEST_T(loader, load_loose_dstex_ignore_returns_valid_texture, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_012_ignore.dstex";
	if (!write_loose_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	godot::Variant result = loader->_load(godot::String(dstex_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> tex(result);
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(tex->get_height(), LOADER_TEX_HEIGHT);

	// IGNORE must not populate the texture cache: provision + enable one and
	// prove the load left no entry behind.
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::Variant again = loader->_load(godot::String(dstex_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> tex_again(again);
	GDEX_ASSERT_TRUE(tex_again.is_valid());
	GDEX_EXPECT_TRUE(cache->get_cached(godot::String(dstex_path), godot::DSTextureCache::CACHE_MODE_REUSE).is_null());

	remove_user_file(dstex_path);
}

// A writer whose compression loses to the raw footprint stores NONE payloads.
// The loader must take the codec from the header instead of assuming GDeflate,
// or the payload is misread (and the request fails or decodes garbage).
GDEX_TEST_T(loader, load_uncompressed_dstex_returns_source_pixels, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_none.dstex";
	godot::PackedByteArray payload;
	payload.resize(64 * 64 * 4);
	uint32_t state = 0x9E3779B9u;
	for (int64_t i = 0; i < payload.size(); ++i) {
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		payload[i] = static_cast<uint8_t>(state & 0xFF);
	}

	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	GDEX_ASSERT_TRUE(writer.is_valid());
	godot::Error write_err = writer->write_to_file(godot::String(dstex_path), payload, 64, 64,
			godot::Image::FORMAT_RGBA8, 1, 1);
	GDEX_ASSERT_EQ((int64_t)write_err, (int64_t)godot::OK);

	godot::Dictionary header = writer->read_header(godot::String(dstex_path));
	GDEX_ASSERT_TRUE(header.size() > 0);
	GDEX_ASSERT_EQ((int)header["compression_format"],
			static_cast<int>(godot::DSCompressionFormat::NONE));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	godot::Variant result = loader->_load(godot::String(dstex_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> tex(result);
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), 64);
	GDEX_EXPECT_EQ(tex->get_height(), 64);

	// The CPU path hands back an ImageTexture, so the exact bytes are
	// observable. The GPU path wraps a Texture2DRD, which has no CPU image;
	// there the dstex round-trip suite and the child-codec test cover the bytes.
	if (tex->get_class() == godot::String("ImageTexture")) {
		godot::Ref<godot::Image> image = tex->get_image();
		GDEX_ASSERT_TRUE(image.is_valid());
		GDEX_EXPECT_TRUE(image->get_data() == payload);
	}

	remove_user_file(dstex_path);
}

// --- Load: partial mip chain keeps the base without inventing mipmaps (#0039) --

GDEX_TEST_T(loader, load_partial_mip_chain_returns_base_without_mipmaps, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_partial_chain.dstex";
	// 64x64 RGBA8 needs a full chain of 7 for use_mipmaps=true.
	// Write only 2 mips (base 16384 + mip1 4096 = 20480 natural bytes).
	godot::PackedByteArray raw;
	raw.resize(20480);
	uint8_t *w = raw.ptrw();
	for (int64_t i = 0; i < 20480; ++i) {
		w[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
	}
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_TRUE(dstex.is_valid());
	if (dstex->write_to_file(godot::String(dstex_path), raw, 64, 64, godot::Image::FORMAT_RGBA8, 2, 1) != godot::OK) {
		GDEX_ABORT_TEST("fixture partial-chain DSTex write failed");
	}

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	godot::Variant result = loader->_load(godot::String(dstex_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> tex(result);
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), 64);
	GDEX_EXPECT_EQ(tex->get_height(), 64);

	// Two outcomes are legitimate for a partial (2-of-7) chain, and which one
	// applies depends on the load environment, not on the payload:
	//  - GPU path (v2 payload, D3D12 render thread, sub-threads off): a
	//    Texture2DRD holding exactly the two authored mips.
	//  - CPU path (headless, non-D3D12, or a worker-thread load): an
	//    ImageTexture with the base mip only - never a partial mip chain.
	godot::Ref<godot::ImageTexture> img_tex = tex;
	if (img_tex.is_valid()) {
		godot::Ref<godot::Image> img = img_tex->get_image();
		GDEX_ASSERT_TRUE(img.is_valid());
		GDEX_EXPECT_FALSE(img->has_mipmaps());
		GDEX_EXPECT_EQ(img->get_data().size(), 16384);
	} else {
		godot::Ref<godot::Texture2DRD> rd_tex = tex;
		GDEX_ASSERT_TRUE(rd_tex.is_valid());
		GDEX_EXPECT_TRUE(rd_tex->get_texture_rd_rid().is_valid());
	}

	remove_user_file(dstex_path);
}

// --- NPOT parity: v3 writer records logical dims; loads report them --------

GDEX_TEST_T(loader, npot_v3_writer_emits_logical_dimensions, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_npot_v3.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture NPOT v3 DSTex write failed");
	}

	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_TRUE(dstex.is_valid());
	godot::Dictionary header = dstex->read_header(godot::String(dstex_path));
	GDEX_ASSERT_FALSE(header.is_empty());
	GDEX_EXPECT_EQ((int64_t)header["version"], (int64_t)3);
	GDEX_EXPECT_EQ((int64_t)header["width"], (int64_t)NPOT_STORAGE_WIDTH);
	GDEX_EXPECT_EQ((int64_t)header["height"], (int64_t)NPOT_STORAGE_HEIGHT);
	GDEX_EXPECT_EQ((int64_t)header["logical_width"], (int64_t)NPOT_LOGICAL_WIDTH);
	GDEX_EXPECT_EQ((int64_t)header["logical_height"], (int64_t)NPOT_LOGICAL_HEIGHT);

	// Equal dims keep the v2 container byte-identical: no silent migration.
	godot::Error v2_err = dstex->write_to_file(
			godot::String(dstex_path), make_pattern_payload(NPOT_PAYLOAD_SIZE),
			NPOT_STORAGE_WIDTH, NPOT_STORAGE_HEIGHT, godot::Image::FORMAT_RGBA8, 1, 1);
	GDEX_ASSERT_EQ((int64_t)v2_err, (int64_t)godot::OK);
	godot::Dictionary v2_header = dstex->read_header(godot::String(dstex_path));
	GDEX_ASSERT_FALSE(v2_header.is_empty());
	GDEX_EXPECT_EQ((int64_t)v2_header["version"], (int64_t)2);

	// Logical dims past storage are rejected, never emitted.
	godot::Error bad_err = dstex->write_to_file(
			godot::String(dstex_path), make_pattern_payload(NPOT_PAYLOAD_SIZE),
			NPOT_STORAGE_WIDTH, NPOT_STORAGE_HEIGHT, godot::Image::FORMAT_RGBA8,
			1, 1, false, false, NPOT_STORAGE_WIDTH + 4, NPOT_LOGICAL_HEIGHT);
	GDEX_EXPECT_EQ((int64_t)bad_err, (int64_t)godot::ERR_INVALID_PARAMETER);

	remove_user_file(dstex_path);
}

GDEX_TEST_T(loader, npot_v3_load_reports_logical_dimensions, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_npot_load.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture NPOT v3 DSTex write failed");
	}

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	godot::Variant result = loader->_load(godot::String(dstex_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> tex(result);
	GDEX_ASSERT_TRUE(tex.is_valid());
	// Headless suite has no D3D12 device (see file header): the CPU path
	// applies ImageTexture::set_size_override, so the texture reports the
	// authoring size. A GPU-path Texture2DRD would report storage dims
	// (documented engine limitation: Texture2DRD exposes no size setter).
	godot::Ref<godot::ImageTexture> img_tex = tex;
	if (img_tex.is_valid()) {
		GDEX_EXPECT_EQ(img_tex->get_width(), NPOT_LOGICAL_WIDTH);
		GDEX_EXPECT_EQ(img_tex->get_height(), NPOT_LOGICAL_HEIGHT);
	} else {
		godot::Ref<godot::Texture2DRD> rd_tex = tex;
		GDEX_ASSERT_TRUE(rd_tex.is_valid());
	}

	remove_user_file(dstex_path);
}

GDEX_TEST_T(loader, npot_v3_archived_entry_carries_logical_dimensions, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_npot_stage.dstex";
	const char *dspkg_path = "user://gdextest_loader_npot.dspkg";
	const char *virtual_path = "res://gdextest_loader_npot_virtual.png";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path, true, nullptr, true)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("NPOT textures.dspkg staging failed");
	}

	// An NPOT entry forces the v5 writer; aligned-only archives stay v4.
	godot::Ref<godot::DSPkg> reader;
	reader.instantiate();
	GDEX_ASSERT_TRUE(reader.is_valid());
	GDEX_ASSERT_EQ((int64_t)reader->open(godot::String("res://textures.dspkg")), (int64_t)godot::OK);
	godot::Dictionary info = reader->get_entry_info(godot::String(virtual_path));
	GDEX_ASSERT_FALSE(info.is_empty());
	GDEX_EXPECT_EQ((int64_t)info["format_version"], (int64_t)5);
	GDEX_EXPECT_EQ((int64_t)info["width"], (int64_t)NPOT_STORAGE_WIDTH);
	GDEX_EXPECT_EQ((int64_t)info["height"], (int64_t)NPOT_STORAGE_HEIGHT);
	GDEX_EXPECT_EQ((int64_t)info["logical_width"], (int64_t)NPOT_LOGICAL_WIDTH);
	GDEX_EXPECT_EQ((int64_t)info["logical_height"], (int64_t)NPOT_LOGICAL_HEIGHT);

	// The archived texture loads at its logical dims through the real path.
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	godot::Ref<godot::Texture2D> tex(loader->_load(godot::String(virtual_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(tex.is_valid());
	godot::Ref<godot::ImageTexture> img_tex = tex;
	if (img_tex.is_valid()) {
		GDEX_EXPECT_EQ(img_tex->get_width(), NPOT_LOGICAL_WIDTH);
		GDEX_EXPECT_EQ(img_tex->get_height(), NPOT_LOGICAL_HEIGHT);
	} else {
		godot::Ref<godot::Texture2DRD> rd_tex = tex;
		GDEX_ASSERT_TRUE(rd_tex.is_valid());
	}

	godot::Error err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)err;
	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

GDEX_TEST_T(loader, aligned_archive_stays_v4, TAG_INTEGRATION) {
	const char *v4_dstex_path = "user://gdextest_loader_v4stay.dstex";
	const char *v4_dspkg_path = "user://gdextest_loader_v4stay.dspkg";
	const char *v4_virtual_path = "res://gdextest_loader_v4stay_virtual.png";
	if (!stage_textures_dspkg(ctx, v4_dstex_path, v4_dspkg_path, v4_virtual_path)) {
		remove_user_file(v4_dstex_path);
		remove_user_file(v4_dspkg_path);
		GDEX_ABORT_TEST("textures.dspkg staging failed");
	}

	// No entry needs an extension: the writer must stay v4 byte-compatible.
	godot::Ref<godot::DSPkg> v4_reader;
	v4_reader.instantiate();
	GDEX_ASSERT_TRUE(v4_reader.is_valid());
	GDEX_ASSERT_EQ((int64_t)v4_reader->open(godot::String("res://textures.dspkg")), (int64_t)godot::OK);
	godot::Dictionary v4_info = v4_reader->get_entry_info(godot::String(v4_virtual_path));
	GDEX_ASSERT_FALSE(v4_info.is_empty());
	GDEX_EXPECT_EQ((int64_t)v4_info["format_version"], (int64_t)4);
	GDEX_EXPECT_EQ((int64_t)v4_info["logical_width"], (int64_t)LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ((int64_t)v4_info["logical_height"], (int64_t)LOADER_TEX_HEIGHT);

	godot::Error v4_err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)v4_err;
	remove_user_file(v4_dstex_path);
	remove_user_file(v4_dspkg_path);
}

GDEX_TEST_T(loader, cache_mode_reuse_returns_same_ref, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_012_reuse.dstex";
	if (!write_loose_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const godot::String res_path(dstex_path);
	godot::Ref<godot::Texture2D> first(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_ASSERT_TRUE(first.is_valid());
	godot::Ref<godot::Texture2D> second(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_ASSERT_TRUE(second.is_valid());

	// Same Ref: no re-decode, pointer-identical.
	GDEX_EXPECT_TRUE(first.ptr() == second.ptr());

	godot::Ref<godot::Texture2D> cached = cache->get_cached(res_path, godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(cached.is_valid());
	GDEX_EXPECT_TRUE(cached.ptr() == first.ptr());

	remove_user_file(dstex_path);
}

GDEX_TEST_T(loader, load_layered_dstex_returns_texture2darray, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_layered.dstex";
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	godot::TypedArray<godot::PackedByteArray> layers;
	for (int layer = 0; layer < 2; ++layer) {
		godot::PackedByteArray data;
		data.resize(LOADER_PAYLOAD_SIZE);
		for (int64_t i = 0; i < data.size(); ++i) {
			data[i] = static_cast<uint8_t>((i * 41 + layer * 17) & 0xFF);
		}
		layers.push_back(data);
	}
	GDEX_ASSERT_EQ(static_cast<int64_t>(writer->write_layered_to_file(
			godot::String(dstex_path), layers, LOADER_TEX_WIDTH, LOADER_TEX_HEIGHT,
			godot::Image::FORMAT_RGBA8, 1)),
			static_cast<int64_t>(godot::OK));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	GDEX_EXPECT_TRUE(loader->_handles_type(godot::StringName("Texture2DArray")));
	GDEX_EXPECT_TRUE(loader->_handles_type(godot::StringName("CompressedTexture2DArray")));
	GDEX_EXPECT_TRUE(loader->_get_resource_type(godot::String(dstex_path)) ==
			godot::String("Texture2DArray"));

	const godot::Variant result = loader->_load(godot::String(dstex_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> layered(result);
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_EQ(layered->get_layers(), 2);
	GDEX_EXPECT_EQ(layered->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(layered->get_height(), LOADER_TEX_HEIGHT);
	// Headless loads the CPU path and returns a Texture2DArray. A D3D12 host
	// with a live RenderingDevice returns Texture2DArrayRD instead.
	godot::Ref<godot::Texture2DArray> cpu_array = layered;
	godot::Ref<godot::Texture2DArrayRD> rd_array = layered;
	GDEX_EXPECT_TRUE(cpu_array.is_valid() || rd_array.is_valid());
	remove_user_file(dstex_path);
}

// The layered loader must apply the same source gate as the 2D loader: a
// sub-thread contract keeps the load on the CPU path (never a device texture)
// and the CPU outcome records the thread reason instead of a GPU failure.
GDEX_TEST_T(loader, layered_gpu_source_gate_parity, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	if (rs == nullptr || !rs->is_on_render_thread() ||
			rs->get_current_rendering_driver_name().to_lower() != "d3d12" ||
			!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled() ||
			rs->get_rendering_device() == nullptr) {
		GDEX_SKIP("Layered source-gate case requires a live D3D12 RenderingDevice on the render thread.");
	}

	const char *dstex_path = "user://gdextest_loader_source_gate.dstex";

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache, ds, dstex_path]() {
		cache->clear();
		memdelete(cache);
		// The control leg's GPU load leaves an IDStorageFile handle a batch may
		// still own, and a file DirectStorage holds cannot be removed. Release
		// the context first so the delete is real, then bring it back for the
		// suites that run after this one.
		ds->shutdown_ds();
		remove_user_file(dstex_path);
		ds->initialize_ds();
	});

	GDEX_ASSERT_TRUE(write_layered_loader_dstex(dstex_path));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto gpu_loads = [ds]() -> int64_t {
		return static_cast<int64_t>(ds->get_loader_stats()["loader_gpu_loads"]);
	};
	auto reason_count = [ds](const char *p_reason) -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		const godot::String key(p_reason);
		return counts.has(key) ? static_cast<int64_t>(counts[key]) : static_cast<int64_t>(0);
	};

	const godot::String path(dstex_path);

	// Control: a physical source with no sub-thread contract reaches the GPU, so
	// every "unchanged" assertion below has a baseline that is known to move.
	const int64_t gpu_before = gpu_loads();
	const int64_t sub_before = reason_count("sub_threads");
	const int64_t embedded_before = reason_count("embedded_in_pck");
	const int64_t gpu_failed_before = reason_count("gpu_failed");

	godot::Ref<godot::TextureLayered> control(
			loader->_load(path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(control.is_valid());
	GDEX_EXPECT_EQ(gpu_loads(), gpu_before + 1);
	GDEX_EXPECT_EQ(reason_count("gpu_failed"), gpu_failed_before);
	GDEX_EXPECT_EQ(reason_count("sub_threads"), sub_before);
	GDEX_EXPECT_EQ(reason_count("embedded_in_pck"), embedded_before);

	// Same bytes with a sub-thread contract: the source gate must reject the
	// GPU attempt before texture_create, so the outcome is the thread reason
	// and never a GPU failure.
	const int64_t gpu_before_gated = gpu_loads();
	const int64_t sub_before_gated = reason_count("sub_threads");
	const int64_t embedded_before_gated = reason_count("embedded_in_pck");
	const int64_t gpu_failed_before_gated = reason_count("gpu_failed");
	const int64_t gpu_disabled_before_gated = reason_count("gpu_disabled");

	godot::Ref<godot::DSResourceFormatLoader> gated_loader;
	gated_loader.instantiate();
	GDEX_ASSERT_TRUE(gated_loader.is_valid());

	godot::Ref<godot::TextureLayered> gated(
			gated_loader->_load(path, godot::String(""), true, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(gated.is_valid());
	GDEX_EXPECT_EQ(reason_count("sub_threads"), sub_before_gated + 1);
	GDEX_EXPECT_EQ(reason_count("gpu_failed"), gpu_failed_before_gated);
	GDEX_EXPECT_EQ(reason_count("embedded_in_pck"), embedded_before_gated);
	GDEX_EXPECT_EQ(reason_count("gpu_disabled"), gpu_disabled_before_gated);
	GDEX_EXPECT_EQ(gpu_loads(), gpu_before_gated);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// No device texture was created: this observation seam is only written
	// inside the can_attempt_gpu block, which the gated load never entered.
	GDEX_EXPECT_FALSE(gated_loader->_debug_last_failed_gpu_rid_for_testing().is_valid());
#endif

	// The gated load still produced a complete CPU array.
	GDEX_EXPECT_EQ(gated->get_layers(), 2);
	GDEX_EXPECT_EQ(gated->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(gated->get_height(), LOADER_TEX_HEIGHT);
	godot::Ref<godot::Texture2DArray> cpu_array = gated;
	godot::Ref<godot::Texture2DArrayRD> rd_array = gated;
	GDEX_EXPECT_TRUE(cpu_array.is_valid() || rd_array.is_valid());
}

// A layered load on a non-render worker thread (e.g. ResourceLoader.load_threaded_request
// with use_sub_threads=false) must record worker_thread rather than gpu_failed.
GDEX_TEST_T(loader, layered_worker_thread_records_worker_thread_fallback, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	if (rs == nullptr || !rs->is_on_render_thread() ||
			rs->get_current_rendering_driver_name().to_lower() != "d3d12" ||
			!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled() ||
			rs->get_rendering_device() == nullptr) {
		GDEX_SKIP("Layered worker-thread fallback case requires a live D3D12 RenderingDevice on the render thread.");
	}

	const char *dstex_path = "user://gdextest_loader_layered_worker_fallback.dstex";
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache, dstex_path]() {
		cache->clear();
		memdelete(cache);
		remove_user_file(dstex_path);
	});

	GDEX_ASSERT_TRUE(write_layered_loader_dstex(dstex_path));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto reason_count = [ds](const char *p_reason) -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		const godot::String key(p_reason);
		return counts.has(key) ? static_cast<int64_t>(counts[key]) : static_cast<int64_t>(0);
	};

	const int64_t worker_before = reason_count("worker_thread");
	const int64_t gpu_failed_before = reason_count("gpu_failed");

	godot::Variant worker_result;
	std::thread worker([&]() {
		worker_result = loader->_load(
				godot::String(dstex_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	});
	worker.join();

	godot::Ref<godot::TextureLayered> layered(worker_result);
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_EQ(reason_count("worker_thread"), worker_before + 1);
	GDEX_EXPECT_EQ(reason_count("gpu_failed"), gpu_failed_before);
}

// When caller explicitly sets DSContext::set_prefer_gpu(false) while GPU
// decompression is enabled, a worker-thread load must report
// prefer_gpu_disabled rather than worker_thread.
GDEX_TEST_T(loader, prefer_gpu_false_records_prefer_gpu_disabled_on_worker_thread, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	if (rs == nullptr || !rs->is_on_render_thread() ||
			rs->get_current_rendering_driver_name().to_lower() != "d3d12" ||
			!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled() ||
			rs->get_rendering_device() == nullptr) {
		GDEX_SKIP("prefer_gpu telemetry case requires a live D3D12 RenderingDevice on the render thread.");
	}

	const bool prev_prefer_gpu = ds->get_prefer_gpu();
	ds->set_prefer_gpu(false);
	const char *dstex_path = "user://gdextest_loader_prefer_gpu_false.dstex";
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([ds, prev_prefer_gpu, cache, dstex_path]() {
		ds->set_prefer_gpu(prev_prefer_gpu);
		cache->clear();
		memdelete(cache);
		remove_user_file(dstex_path);
	});

	GDEX_ASSERT_TRUE(write_layered_loader_dstex(dstex_path));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto reason_count = [ds](const char *p_reason) -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		const godot::String key(p_reason);
		return counts.has(key) ? static_cast<int64_t>(counts[key]) : static_cast<int64_t>(0);
	};

	const int64_t prefer_gpu_before = reason_count("prefer_gpu_disabled");
	const int64_t worker_before = reason_count("worker_thread");

	godot::Variant worker_result;
	std::thread worker([&]() {
		worker_result = loader->_load(
				godot::String(dstex_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	});
	worker.join();

	godot::Ref<godot::TextureLayered> layered(worker_result);
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_EQ(reason_count("prefer_gpu_disabled"), prefer_gpu_before + 1);
	GDEX_EXPECT_EQ(reason_count("worker_thread"), worker_before);
}

// When caller explicitly sets DSContext::set_prefer_gpu(false) while GPU
// decompression is enabled, a render-thread layered load must skip the GPU
// upload path (returning CPU Texture2DArray, not Texture2DArrayRD) and record
// prefer_gpu_disabled without incrementing loader_gpu_loads.
GDEX_TEST_T(loader, prefer_gpu_false_skips_gpu_for_layered_on_render_thread, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	if (rs == nullptr || !rs->is_on_render_thread() ||
			rs->get_current_rendering_driver_name().to_lower() != "d3d12" ||
			!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled() ||
			rs->get_rendering_device() == nullptr) {
		GDEX_SKIP("prefer_gpu render-thread layered case requires a live D3D12 RenderingDevice on the render thread.");
	}

	const bool prev_prefer_gpu = ds->get_prefer_gpu();
	ds->set_prefer_gpu(false);
	const char *dstex_path = "user://gdextest_loader_prefer_gpu_false_rt.dstex";
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([ds, prev_prefer_gpu, cache, dstex_path]() {
		ds->set_prefer_gpu(prev_prefer_gpu);
		cache->clear();
		memdelete(cache);
		remove_user_file(dstex_path);
	});

	GDEX_ASSERT_TRUE(write_layered_loader_dstex(dstex_path));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto reason_count = [ds](const char *p_reason) -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		const godot::String key(p_reason);
		return counts.has(key) ? static_cast<int64_t>(counts[key]) : static_cast<int64_t>(0);
	};

	const int64_t prefer_gpu_before = reason_count("prefer_gpu_disabled");
	const int64_t gpu_loads_before = static_cast<int64_t>(ds->get_loader_stats()["loader_gpu_loads"]);

	const godot::Variant result = loader->_load(
			godot::String(dstex_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);

	godot::Ref<godot::TextureLayered> layered(result);
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_FALSE(layered->is_class("Texture2DArrayRD"));
	GDEX_EXPECT_EQ(reason_count("prefer_gpu_disabled"), prefer_gpu_before + 1);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_loader_stats()["loader_gpu_loads"]), gpu_loads_before);
}

GDEX_TEST_T(loader, archived_layered_entry_loads_as_texture2darray, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_archived_layered.dstex";
	const char *dspkg_path = "user://gdextest_loader_archived_layered.dspkg";
	const char *virtual_path = "res://gdextest_loader_archived_layered_atlas.dstex";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path, true, nullptr, false, true)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("layered textures.dspkg staging failed");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	// The archive path must report and return an array, not a Texture2D.
	GDEX_EXPECT_TRUE(loader->_get_resource_type(godot::String(virtual_path)) ==
			godot::String("Texture2DArray"));
	const godot::Variant result = loader->_load(godot::String(virtual_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> layered(result);
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_EQ(layered->get_layers(), 2);
	GDEX_EXPECT_EQ(layered->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(layered->get_height(), LOADER_TEX_HEIGHT);

	godot::Error err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)err;
	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

GDEX_TEST_T(loader, layered_cache_mode_reuse_returns_same_ref, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_layered_reuse.dstex";
	GDEX_ASSERT_TRUE(write_layered_loader_dstex(dstex_path));

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	const godot::String res_path(dstex_path);
	godot::Ref<godot::TextureLayered> first(
			loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_ASSERT_TRUE(first.is_valid());
	godot::Ref<godot::TextureLayered> second(
			loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_ASSERT_TRUE(second.is_valid());
	// C2: the REUSE path must find the layered texture through the base accessor.
	GDEX_EXPECT_TRUE(first.ptr() == second.ptr());
	godot::Ref<godot::Texture> cached = cache->get_cached_texture(
			res_path, godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(cached.is_valid());
	GDEX_EXPECT_TRUE(cached.ptr() == first.ptr());
	GDEX_EXPECT_FALSE(cache->get_cached(res_path, godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());

	remove_user_file(dstex_path);
}

// #0424: a prewarmed entry is normally consumed through Godot's ResourceLoader
// path, not only by a direct DSTextureCache::get_cached() call. The prewarm
// store must leave it out of engine ResourceCache so the first CACHE_MODE_REUSE
// load goes through DSResourceFormatLoader::_load() -> get_cached_texture() and
// clears prewarm_origin; otherwise the entry stays pinned against retention
// byte eviction and future prewarm admission forever.
GDEX_TEST_T(loader, prewarmed_texture_consumed_through_resource_loader_clears_protection, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_0424_prewarm_consume.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	ctx.add_teardown([dstex_path]() { remove_user_file(dstex_path); });

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2);
	cache->set_max_vram_mb(1);
	cache->clear();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	auto make_texture = [](float p_red) -> godot::Ref<godot::Texture2D> {
		godot::Ref<godot::Image> img = godot::Image::create_empty(4, 4, false, godot::Image::FORMAT_RGBA8);
		img->fill(godot::Color(p_red, 0.2f, 0.4f, 1.0f));
		return godot::ImageTexture::create_from_image(img);
	};

	const uint64_t entry_bytes = 768ULL * 1024ULL;
	godot::Ref<godot::Texture2D> prewarm_tex = make_texture(0.1f);
	const godot::Texture2D *prewarm_ptr = prewarm_tex.ptr();
	GDEX_ASSERT_TRUE(cache->store(godot::String(dstex_path), prewarm_tex,
			godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), true, entry_bytes));
	prewarm_tex.unref();

	godot::ResourceLoader *rl = godot::ResourceLoader::get_singleton();
	GDEX_ASSERT_TRUE(rl != nullptr);
	// Prewarm entries must not pre-register the engine path; otherwise the next
	// load bypasses our loader and never clears prewarm_origin.
	GDEX_EXPECT_FALSE(rl->has_cached(godot::String(dstex_path)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_prewarm_budget().max_new_entries), static_cast<int64_t>(1));

	{
		godot::Ref<godot::Texture2D> loaded = rl->load(godot::String(dstex_path), "Texture2D",
				godot::ResourceLoader::CACHE_MODE_REUSE);
		GDEX_ASSERT_TRUE(loaded.is_valid());
		GDEX_EXPECT_TRUE(loaded.ptr() == prewarm_ptr);
	}
	GDEX_EXPECT_TRUE(rl->has_cached(godot::String(dstex_path)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_prewarm_budget().max_new_entries), static_cast<int64_t>(2));

	// The consumed entry is ordinary now: byte-cap retention can reclaim it.
	GDEX_ASSERT_TRUE(cache->store("res://gdextest_loader_0424_ordinary", make_texture(0.2f),
			godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 512ULL * 1024ULL));
	GDEX_EXPECT_FALSE(cache->has_cached(godot::String(dstex_path)));
	GDEX_EXPECT_TRUE(cache->has_cached("res://gdextest_loader_0424_ordinary"));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(512ULL * 1024ULL));
}

// Residual #0424 race: a prewarm completion that arrives after an on-demand
// load already registered the path in Godot's ResourceCache must not overwrite
// the live cache entry with a prewarm_origin entry. ResourceCache would keep
// serving the on-demand resource and the new origin would stay pinned.
GDEX_TEST_T(loader, prewarm_store_refuses_engine_resident_path, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_0424_prewarm_after_load.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	ctx.add_teardown([dstex_path]() { remove_user_file(dstex_path); });

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2);
	cache->set_max_vram_mb(0);
	cache->clear();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::ResourceLoader *rl = godot::ResourceLoader::get_singleton();
	GDEX_ASSERT_TRUE(rl != nullptr);
	{
		godot::Ref<godot::Texture2D> loaded = rl->load(godot::String(dstex_path), "Texture2D",
				godot::ResourceLoader::CACHE_MODE_REUSE);
		GDEX_ASSERT_TRUE(loaded.is_valid());
	}
	GDEX_EXPECT_TRUE(rl->has_cached(godot::String(dstex_path)));
	const int64_t bytes_before = cache->get_cached_bytes();
	GDEX_ASSERT_TRUE(bytes_before > 0);
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_prewarm_budget().max_new_entries), static_cast<int64_t>(2));

	godot::Ref<godot::Image> img = godot::Image::create_empty(4, 4, false, godot::Image::FORMAT_RGBA8);
	img->fill(godot::Color(0.9f, 0.1f, 0.3f, 1.0f));
	godot::Ref<godot::Texture2D> duplicate = godot::ImageTexture::create_from_image(img);
	GDEX_EXPECT_FALSE(cache->store(godot::String(dstex_path), duplicate,
			godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), true,
			static_cast<uint64_t>(bytes_before) + 4096ULL));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), bytes_before);
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_prewarm_budget().max_new_entries), static_cast<int64_t>(2));
}

// --- Load-outcome counters: GPU vs cache vs CPU fallback --------------------------

GDEX_TEST_T(loader, load_outcome_counters_track_each_load, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	const bool gpu_active = ds->is_gpu_decompression_enabled();
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	const bool on_render = rs != nullptr && rs->is_on_render_thread();

	// v3 (NPOT) so the D3D12 leg actually qualifies for the GPU path; the v1
	// fixture this file otherwise uses is rejected as legacy before the thread
	// gate, which would make the GPU counter untestable.
	const char *dstex_path = "user://gdextest_loader_012_counters.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto gpu_loads = [ds]() -> int64_t {
		return static_cast<int64_t>(ds->get_loader_stats()["loader_gpu_loads"]);
	};
	auto cache_hits = [ds]() -> int64_t {
		return static_cast<int64_t>(ds->get_loader_stats()["loader_cache_hits"]);
	};
	auto fallback_counts = [ds]() -> godot::Dictionary {
		return ds->get_loader_stats()["loader_cpu_fallbacks"];
	};
	auto fallback_total = [fallback_counts]() -> int64_t {
		godot::Dictionary counts = fallback_counts();
		int64_t total = 0;
		godot::Array keys = counts.keys();
		for (int i = 0; i < keys.size(); i++) {
			total += static_cast<int64_t>(counts[keys[i]]);
		}
		return total;
	};
	auto reason_count = [fallback_counts](const char *p_reason) -> int64_t {
		godot::Dictionary counts = fallback_counts();
		const godot::String key(p_reason);
		return counts.has(key) ? static_cast<int64_t>(counts[key]) : static_cast<int64_t>(0);
	};

	const int64_t fallbacks_before = fallback_total();
	const int64_t gpu_before = gpu_loads();
	const int64_t hits_before = cache_hits();
	const int64_t gpu_disabled_before = reason_count("gpu_disabled");

	const godot::String res_path(dstex_path);
	godot::Ref<godot::Texture2D> first(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_ASSERT_TRUE(first.is_valid());

	// Exactly one outcome per load: the GPU path, or one counted CPU reason.
	const int64_t outcomes = (fallback_total() - fallbacks_before) + (gpu_loads() - gpu_before);
	GDEX_EXPECT_EQ(outcomes, static_cast<int64_t>(1));

	// The reason must match the configuration the load actually ran in, so the
	// counter cannot silently attribute a gate rejection to thread affinity.
	if (!gpu_active) {
		GDEX_EXPECT_EQ(reason_count("gpu_disabled") - gpu_disabled_before, static_cast<int64_t>(1));
	} else {
		// GPU decompression is enabled. Under the default thread model the main
		// thread IS the render thread, so this ordinary load must reach the GPU
		// path; a false `on_render` here means the project is running the
		// experimental Separate model, where every loader load falls back.
		GDEX_EXPECT_TRUE(on_render);
		GDEX_EXPECT_EQ(gpu_loads() - gpu_before, static_cast<int64_t>(1));
	}

	// A REUSE reload is served from the cache: pointer-identical, counted as a hit,
	// and neither a GPU load nor a CPU fallback.
	const int64_t gpu_after_first = gpu_loads();
	const int64_t fallbacks_after_first = fallback_total();
	godot::Ref<godot::Texture2D> second(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_ASSERT_TRUE(second.is_valid());
	GDEX_EXPECT_TRUE(first.ptr() == second.ptr());
	GDEX_EXPECT_EQ(cache_hits() - hits_before, static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(gpu_loads(), gpu_after_first);
	GDEX_EXPECT_EQ(fallback_total(), fallbacks_after_first);

	remove_user_file(dstex_path);
}

GDEX_TEST_T(loader, double_load_counter_tracks_prewarmed_reread, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}

	const char *prewarmed_path = "user://gdextest_loader_double_load_prewarmed.dstex";
	const char *control_path = "user://gdextest_loader_double_load_control.dstex";
	if (!write_npot_v3_dstex(prewarmed_path) || !write_npot_v3_dstex(control_path)) {
		GDEX_ABORT_TEST("DSTex fixture write failed");
	}
	ctx.add_teardown([prewarmed_path]() { remove_user_file(prewarmed_path); });
	ctx.add_teardown([control_path]() { remove_user_file(control_path); });

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto double_loads = [ds]() -> int64_t {
		return static_cast<int64_t>(ds->get_loader_stats()["loader_double_loads"]);
	};

	godot::PackedStringArray paths;
	paths.push_back(godot::String(prewarmed_path));
	const uint64_t tag = godot::DSPreloader::prewarm_async(paths);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
		ds->wait_for_completion(2000);
		ds->collect_completed_results();
	});
	GDEX_ASSERT_TRUE(godot::DSPreloader::was_texture_prewarmed(godot::String(prewarmed_path)));

	// CACHE_MODE_IGNORE bypasses the cache by design, so the loader must read the
	// prewarmed path again. That duplicate load is what the counter records.
	const int64_t before = double_loads();
	godot::Ref<godot::Texture2D> duplicate(
			loader->_load(godot::String(prewarmed_path), godot::String(""), false,
					godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(duplicate.is_valid());
	GDEX_EXPECT_EQ(double_loads() - before, static_cast<int64_t>(1));

	// Control: a path never submitted to prewarm does not increment the counter.
	const int64_t control_before = double_loads();
	godot::Ref<godot::Texture2D> control(
			loader->_load(godot::String(control_path), godot::String(""), false,
					godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(control.is_valid());
	GDEX_EXPECT_EQ(double_loads(), control_before);
}

GDEX_TEST_T(loader, recent_gpu_load_trace_records_entry_context, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_FAIL("DSContext singleton is missing");
		return;
	}
	const godot::Dictionary before = ds->get_loader_stats();
	const int64_t loads_before = static_cast<int64_t>(before["loader_gpu_loads"]);
	ds->note_loader_gpu_load(godot::String("user://gdextest_trace_asset.dstex"),
			godot::String("user://gdextest_trace_asset.png"),
			static_cast<int32_t>(godot::ResourceFormatLoader::CACHE_MODE_REUSE),
			true, false, true);
	const godot::Dictionary after = ds->get_loader_stats();
	GDEX_EXPECT_EQ(static_cast<int64_t>(after["loader_gpu_loads"]), loads_before + 1);
	const godot::Array recent = after["loader_recent_gpu_loads"];
	GDEX_ASSERT_TRUE(recent.size() > 0);
	const godot::Dictionary record = recent[recent.size() - 1];
	GDEX_EXPECT_EQ(static_cast<int64_t>(record["seq"]), loads_before + 1);
	GDEX_ASSERT_TRUE(godot::String(record["path"]) == godot::String("user://gdextest_trace_asset.dstex"));
	GDEX_ASSERT_TRUE(godot::String(record["original_path"]) == godot::String("user://gdextest_trace_asset.png"));
	GDEX_EXPECT_EQ(static_cast<int64_t>(record["cache_mode"]),
			static_cast<int64_t>(godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_EXPECT_EQ(static_cast<bool>(record["prewarmed"]), true);
	GDEX_EXPECT_EQ(static_cast<bool>(record["pending"]), false);
	GDEX_EXPECT_EQ(static_cast<bool>(record["layered"]), true);
	GDEX_EXPECT_EQ(static_cast<bool>(record["main_thread"]), true);
	GDEX_EXPECT_TRUE(record.has("render_thread"));
}

GDEX_TEST_T(loader, zstd_gate_blocks_memory_requests_when_disallowed, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	GDEX_SKIP("The Zstd request-path gate seam is DEBUG/DEV only.");
#elif !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
	const char *path = "user://gdextest_loader_zstd_gate.dstex";
	if (!write_unchunked_zstd_dstex(path)) {
		GDEX_ABORT_TEST("Zstd DSTex fixture write failed");
	}
	ctx.add_teardown([path]() { remove_user_file(path); });

	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	const godot::Dictionary header = dstex->read_header(godot::String(path));
	GDEX_ASSERT_FALSE(header.is_empty());
	GDEX_ASSERT_EQ(static_cast<int64_t>(static_cast<int>(header["compression_format"])),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	GDEX_ASSERT_FALSE(static_cast<bool>(header.get("chunked", true)));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ctx.add_teardown([ds]() { ds->_debug_set_zstd_request_path_disallowed_for_testing(false); });

	ds->_debug_set_zstd_request_path_disallowed_for_testing(true);
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Ref<godot::Texture2D> fallen_back = loader->_load(godot::String(path),
			godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(fallen_back.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));

	if (ds->get_active_backend_name() == "SoftwareFallback") {
		// Control: with the gate open the loader's memory path submits one
		// COMPRESSION_ZSTD request to the FallbackBackend CPU decoder.
		ds->_debug_set_zstd_request_path_disallowed_for_testing(false);
		ds->_debug_reset_zstd_enqueue_request_count_for_testing();
		godot::Ref<godot::Texture2D> control = loader->_load(godot::String(path),
				godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
		GDEX_ASSERT_TRUE(control.is_valid());
		GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(1));
	}
#endif
}

GDEX_TEST_T(loader, zstd_gpu_attempt_observation, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	if (rs == nullptr || !rs->is_on_render_thread() ||
			rs->get_current_rendering_driver_name().to_lower() != "d3d12" ||
			!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
		GDEX_SKIP("Zstd GPU-attempt observation requires live D3D12 on render thread.");
	}
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	GDEX_SKIP("failed-RID observation seam is DEBUG/DEV only.");
#endif

	const char *source_path = "user://gdextest_zstd_source.dstex";
	const char *zstd_path = "user://gdextest_loader_zstd.dstex";
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_TRUE(dstex.is_valid());
	if (dstex->write_to_file(godot::String(source_path), make_pattern_payload(LOADER_PAYLOAD_SIZE),
				LOADER_TEX_WIDTH, LOADER_TEX_HEIGHT, godot::Image::FORMAT_RGBA8,
				1, 0, false, false, 0, 0, 0, 0) != godot::OK) {
		GDEX_ABORT_TEST("source DSTex write failed");
	}

	godot::PackedByteArray repacked = dstex->repack_with_compression_to_buffer(
			godot::String(source_path), static_cast<int>(godot::DSCompressionFormat::ZSTD), 3, -1);
	if (repacked.is_empty()) {
		remove_user_file(source_path);
		GDEX_ABORT_TEST("Zstd repack failed");
	}
	godot::Ref<godot::FileAccess> fa = godot::FileAccess::open(godot::String(zstd_path), godot::FileAccess::WRITE);
	if (fa.is_null()) {
		remove_user_file(source_path);
		GDEX_ABORT_TEST("Zstd DSTex open failed");
	}
	fa->store_buffer(repacked);
	fa->flush();
	fa->seek_end(0);
	const bool short_write = fa->get_error() != godot::OK || fa->get_position() != static_cast<uint64_t>(repacked.size());
	fa->close();
	remove_user_file(source_path);
	if (short_write) {
		remove_user_file(zstd_path);
		GDEX_ABORT_TEST("Zstd DSTex write failed");
	}

	godot::Dictionary header = dstex->read_header(godot::String(zstd_path));
	GDEX_ASSERT_EQ(static_cast<int64_t>(header["compression_format"]), static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	ctx.add_teardown([cache]() { cache->clear(); memdelete(cache); });
	ctx.add_teardown([zstd_path]() { remove_user_file(zstd_path); });

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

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
	ctx.add_teardown([ds]() { ds->clear_codec_routes(); });

	auto reason_count = [ds](const char *p_reason) -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		const godot::String key(p_reason);
		return counts.has(key) ? static_cast<int64_t>(counts[key]) : static_cast<int64_t>(0);
	};

	// Explicit opt-out: the Zstd payload must stay on the CPU loader and record
	// the dedicated zstd_gpu_unavailable fallback reason, not gpu_failed.
	ps->set_setting(loader_gate_key, false);
	const godot::Dictionary before = ds->get_loader_stats();
	const int64_t gpu_loads_before = static_cast<int64_t>(before["loader_gpu_loads"]);
	const int64_t zstd_unavailable_before = reason_count("zstd_gpu_unavailable");

	godot::Ref<godot::Texture2D> texture = loader->_load(
			godot::String(zstd_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(texture.is_valid());

	const godot::Dictionary after = ds->get_loader_stats();
	const int64_t gpu_loads_after = static_cast<int64_t>(after["loader_gpu_loads"]);
	GDEX_EXPECT_EQ(gpu_loads_after, gpu_loads_before);
	GDEX_EXPECT_EQ(reason_count("zstd_gpu_unavailable"), zstd_unavailable_before + 1);

	// With the opt-in and a GPU-capable Zstd tier, the tier-aware default sends
	// Tier 2 to the CPU-worker path; explicitly route this fixture to GPU so the
	// test keeps exercising the GPU Zstd upload contract on Tier 2 hardware.
	if (ds->get_zstd_support_tier() >= 2) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_GPU)),
				static_cast<int64_t>(godot::OK));
		ps->set_setting(loader_gate_key, true);
		const int64_t gpu_before = static_cast<int64_t>(ds->get_loader_stats()["loader_gpu_loads"]);
		godot::Ref<godot::Texture2D> gpu_texture = loader->_load(
				godot::String(zstd_path), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
		GDEX_ASSERT_TRUE(gpu_texture.is_valid());
		const int64_t gpu_after = static_cast<int64_t>(ds->get_loader_stats()["loader_gpu_loads"]);
		GDEX_EXPECT_EQ(gpu_after, gpu_before + 1);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
		GDEX_EXPECT_FALSE(loader->_debug_last_failed_gpu_rid_for_testing().is_valid());
#endif
	}
}

// Option 4 follow-up: a v5 archive carrying DSPKG_FLAG_ZSTD_VALIDATED loads
// through DSResourceFormatLoader; the header bit is writer metadata only, so
// both the flagged and unflagged archives validate payload frames at runtime
// (loader plan / enqueue) and still succeed. Observable contract here is
// end-to-end load success plus a Zstd enqueue on both legs.
GDEX_TEST_T(loader, zstd_archive_flag_loads_flagged_and_unflagged, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
	(void)ctx;
	GDEX_SKIP("Zstd encoder unavailable in this build target.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}

	const char *source_path = "user://gdextest_loader_zstd_flag_src.dstex";
	const char *archive_path = "res://gdextest_loader_zstd_flag.dspkg";
	const char *archive_name = "gdextest_loader_zstd_flag.dspkg";
	const char *entry_path = "res://gdextest_loader_zstd_flag.png";
	remove_user_file(source_path);
	godot::DirAccess::remove_absolute(godot::String(archive_path));
	ctx.add_teardown([source_path, archive_path]() {
		remove_user_file(source_path);
		godot::DirAccess::remove_absolute(godot::String(archive_path));
	});

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String force_key("dsgd_extension/force_archive_resolution");
	const godot::String name_key("dsgd_extension/archive_name");
	const bool had_force = ps->has_setting(force_key);
	const godot::Variant prev_force = had_force ? ps->get_setting(force_key) : godot::Variant();
	const bool had_name = ps->has_setting(name_key);
	const godot::Variant prev_name = had_name ? ps->get_setting(name_key) : godot::Variant();
	ctx.add_teardown([ps, force_key, name_key, had_force, prev_force, had_name, prev_name]() {
		godot::DSPreloader::shutdown();
		if (had_force) {
			ps->set_setting(force_key, prev_force);
		} else {
			ps->clear(force_key);
		}
		if (had_name) {
			ps->set_setting(name_key, prev_name);
		} else {
			ps->clear(name_key);
		}
	});

	// GDeflate source (level 1): an explicit NONE source would be kept as-is
	// by the repack and never become a Zstd entry.
	GDEX_ASSERT_TRUE(write_loose_dstex(source_path));
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_TRUE(dstex.is_valid());
	godot::Dictionary src_hdr = dstex->read_header(godot::String(source_path));
	GDEX_ASSERT_FALSE(src_hdr.is_empty());
	GDEX_ASSERT_EQ(static_cast<int>(src_hdr["compression_format"]),
			static_cast<int>(godot::DSCompressionFormat::GDEFLATE));

	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_ASSERT_TRUE(builder.is_valid());
	GDEX_ASSERT_EQ(static_cast<int64_t>(builder->create(godot::String(archive_path), 0ULL)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_EQ(static_cast<int64_t>(builder->set_repack_compression_format(
						   static_cast<int>(godot::DSCompressionFormat::ZSTD), 3)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_EQ(static_cast<int64_t>(builder->add_texture(
						   godot::String(entry_path), godot::String(source_path), src_hdr)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_EQ(static_cast<int64_t>(builder->finalize()), static_cast<int64_t>(godot::OK));
	{
		godot::Ref<godot::DSPkg> verify;
		verify.instantiate();
		GDEX_ASSERT_EQ(static_cast<int64_t>(verify->open(godot::String(archive_path))),
				static_cast<int64_t>(godot::OK));
		GDEX_ASSERT_TRUE((static_cast<int>(verify->get_archive_info()["flags"]) & static_cast<int>(godot::DSPKG_FLAG_ZSTD_VALIDATED)) != 0);
		GDEX_ASSERT_EQ(static_cast<int>(verify->get_entry_info(godot::String(entry_path))["compression_format"]),
				static_cast<int>(godot::DSCompressionFormat::ZSTD));
	}

	ps->set_setting(force_key, true);
	ps->set_setting(name_key, godot::String(archive_name));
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

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
#endif
	godot::Ref<godot::Texture2D> flagged = loader->_load(godot::String(entry_path),
			godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(flagged.is_valid());
	GDEX_EXPECT_EQ(flagged->get_width(), LOADER_TEX_WIDTH);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	GDEX_EXPECT_TRUE(ds->_debug_zstd_enqueue_request_count_for_testing() >= 1);
#endif

	// Clear DSPKG_FLAG_ZSTD_VALIDATED (1 << 4, low byte at header offset 6):
	// the same archive must still load, now through the validating path.
	{
		godot::Ref<godot::FileAccess> pf = godot::FileAccess::open(godot::String(archive_path), godot::FileAccess::READ);
		GDEX_ASSERT_TRUE(pf.is_valid() && pf->is_open());
		godot::PackedByteArray bytes = pf->get_buffer(pf->get_length());
		pf->close();
		GDEX_ASSERT_TRUE(bytes.size() >= 8);
		bytes[6] = static_cast<uint8_t>(bytes[6] & ~0x10);
		godot::Ref<godot::FileAccess> out = godot::FileAccess::open(godot::String(archive_path), godot::FileAccess::WRITE);
		GDEX_ASSERT_TRUE(out.is_valid() && out->is_open());
		out->store_buffer(bytes);
		GDEX_ASSERT_EQ(static_cast<int64_t>(out->get_error()), static_cast<int64_t>(godot::OK));
		out->close();
	}
	godot::DSPreloader::shutdown();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
#endif
	godot::Ref<godot::Texture2D> unflagged = loader->_load(godot::String(entry_path),
			godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(unflagged.is_valid());
	GDEX_EXPECT_EQ(unflagged->get_width(), LOADER_TEX_WIDTH);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	GDEX_EXPECT_TRUE(ds->_debug_zstd_enqueue_request_count_for_testing() >= 1);
#endif
#endif
}

// Finding 4.2 (high-end hardware scaling audit): a threaded ResourceLoader
// worker that hits a texture already in-flight in DSPreloader must await that
// prewarm instead of decoding a duplicate copy on the CPU. Both paths return a
// valid Texture2D, so the discriminator is the loader outcome counter: the
// awaited result returns via cache_hit(), the old path via a CPU fallback.
// Headless-safe: the FallbackBackend builds the texture in poll_completed(),
// which this test withholds until the worker is already waiting.
GDEX_TEST_T(loader, worker_thread_awaits_in_flight_prewarm, TAG_INTEGRATION) {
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

	const char *dstex_path = "user://gdextest_loader_042_await_prewarm.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	ctx.add_teardown([dstex_path]() { remove_user_file(dstex_path); });

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	// LIFO: the cancel-prewarm teardown registered below runs before this one.
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto fallback_total = [ds]() -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		int64_t total = 0;
		const godot::Array keys = counts.keys();
		for (int i = 0; i < keys.size(); ++i) {
			total += static_cast<int64_t>(counts[keys[i]]);
		}
		return total;
	};

	godot::PackedStringArray paths;
	paths.push_back(godot::String(dstex_path));
	const uint64_t tag = godot::DSPreloader::prewarm_async(paths);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() { ds->cancel_prewarm(tag); });
	// Setup contract: prewarm_async stages + flushes requests but does not build
	// or store the texture - that happens in poll_completed(), withheld here.
	GDEX_ASSERT_TRUE(godot::DSPreloader::is_texture_pending(godot::String(dstex_path)));

	const int64_t hits_before = static_cast<int64_t>(ds->get_loader_stats()["loader_cache_hits"]);
	const int64_t fallbacks_before = fallback_total();

	std::atomic<bool> worker_started{false};
	godot::Variant worker_result;
	std::thread worker([&]() {
		worker_started.store(true);
		worker_result = loader->_load(godot::String(dstex_path), godot::String(""), false,
				godot::ResourceFormatLoader::CACHE_MODE_REUSE);
	});
	if (!wait_for_flag(worker_started, 5000)) {
		worker.join();
		GDEX_FAIL("worker thread did not start");
		return;
	}
	// Let the worker pass the initial cache lookup and enter the bounded await
	// before the prewarm is completed on this thread.
	os->delay_msec(100);

	const uint64_t deadline = time->get_ticks_msec() + 10000;
	while (time->get_ticks_msec() < deadline) {
		if (ds->has_stream_pending()) {
			ds->flush_stream_async();
		}
		ds->collect_completed_results();
		cache->poll_completed(tag, 0, 0);
		if (cache->get_cached(godot::String(dstex_path), godot::DSTextureCache::CACHE_MODE_REUSE).is_valid()) {
			break;
		}
		os->delay_msec(5);
	}
	worker.join();

	const godot::Ref<godot::Texture2D> worker_texture(worker_result);
	GDEX_ASSERT_TRUE(worker_texture.is_valid());
	godot::Ref<godot::Texture2D> cached_tex = cache->get_cached(godot::String(dstex_path), godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(cached_tex.is_valid());
	GDEX_EXPECT_TRUE(worker_texture.ptr() == cached_tex.ptr());
	const int64_t hits_after = static_cast<int64_t>(ds->get_loader_stats()["loader_cache_hits"]);
	const int64_t fallbacks_after = fallback_total();
	// With the fix the worker returns through cache_hit(); without it the worker
	// falls through to a duplicate CPU decode (fallback counter, no cache hit).
	GDEX_EXPECT_GE(hits_after - hits_before, static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(fallbacks_after - fallbacks_before, static_cast<int64_t>(0));
}

GDEX_TEST_T(loader, worker_thread_await_falls_back_on_timeout, TAG_INTEGRATION) {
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

	const char *dstex_path = "user://gdextest_loader_042_await_timeout.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	ctx.add_teardown([dstex_path]() { remove_user_file(dstex_path); });

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto fallback_total = [ds]() -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		int64_t total = 0;
		const godot::Array keys = counts.keys();
		for (int i = 0; i < keys.size(); ++i) {
			total += static_cast<int64_t>(counts[keys[i]]);
		}
		return total;
	};

	godot::PackedStringArray paths;
	paths.push_back(godot::String(dstex_path));
	const uint64_t tag = godot::DSPreloader::prewarm_async(paths);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
		ds->wait_for_completion(2000);
		ds->collect_completed_results();
	});
	GDEX_ASSERT_TRUE(godot::DSPreloader::is_texture_pending(godot::String(dstex_path)));

	const int64_t hits_before = static_cast<int64_t>(ds->get_loader_stats()["loader_cache_hits"]);
	const int64_t fallbacks_before = fallback_total();

	const uint64_t t0 = time->get_ticks_msec();
	std::atomic<bool> worker_started{false};
	godot::Variant worker_result;
	std::thread worker([&]() {
		worker_started.store(true);
		worker_result = loader->_load(godot::String(dstex_path), godot::String(""), false,
				godot::ResourceFormatLoader::CACHE_MODE_REUSE);
	});
	if (!wait_for_flag(worker_started, 5000)) {
		worker.join();
		GDEX_FAIL("worker thread did not start");
		return;
	}
	worker.join();
	const uint64_t elapsed_ms = time->get_ticks_msec() - t0;

	const godot::Ref<godot::Texture2D> worker_texture(worker_result);
	GDEX_ASSERT_TRUE(worker_texture.is_valid());
	GDEX_EXPECT_GE(static_cast<int64_t>(elapsed_ms), static_cast<int64_t>(900));
	GDEX_EXPECT_LT(static_cast<int64_t>(elapsed_ms), static_cast<int64_t>(5000));
	const int64_t hits_after = static_cast<int64_t>(ds->get_loader_stats()["loader_cache_hits"]);
	const int64_t fallbacks_after = fallback_total();
	GDEX_EXPECT_EQ(hits_after - hits_before, static_cast<int64_t>(0));
	GDEX_EXPECT_GE(fallbacks_after - fallbacks_before, static_cast<int64_t>(1));
}

GDEX_TEST_T(loader, worker_thread_await_unblocks_on_shutdown, TAG_INTEGRATION) {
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

	const char *dstex_path = "user://gdextest_loader_042_await_shutdown.dstex";
	if (!write_npot_v3_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	ctx.add_teardown([dstex_path]() { remove_user_file(dstex_path); });

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	ctx.add_teardown([cache]() {
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	auto fallback_total = [ds]() -> int64_t {
		const godot::Dictionary counts = ds->get_loader_stats()["loader_cpu_fallbacks"];
		int64_t total = 0;
		const godot::Array keys = counts.keys();
		for (int i = 0; i < keys.size(); ++i) {
			total += static_cast<int64_t>(counts[keys[i]]);
		}
		return total;
	};

	godot::PackedStringArray paths;
	paths.push_back(godot::String(dstex_path));
	const uint64_t tag = godot::DSPreloader::prewarm_async(paths);
	GDEX_ASSERT_TRUE(tag != 0);
	ctx.add_teardown([ds, tag]() {
		ds->cancel_prewarm(tag);
		ds->wait_for_completion(2000);
		ds->collect_completed_results();
	});
	GDEX_ASSERT_TRUE(godot::DSPreloader::is_texture_pending(godot::String(dstex_path)));

	const int64_t fallbacks_before = fallback_total();

	std::atomic<bool> worker_started{false};
	godot::Variant worker_result;
	std::thread worker([&]() {
		worker_started.store(true);
		worker_result = loader->_load(godot::String(dstex_path), godot::String(""), false,
				godot::ResourceFormatLoader::CACHE_MODE_REUSE);
	});
	if (!wait_for_flag(worker_started, 5000)) {
		worker.join();
		GDEX_FAIL("worker thread did not start");
		return;
	}
	os->delay_msec(100);

	const uint64_t t0 = time->get_ticks_msec();
	godot::DSPreloader::shutdown();
	worker.join();
	const uint64_t wake_ms = time->get_ticks_msec() - t0;

	const godot::Ref<godot::Texture2D> worker_texture(worker_result);
	GDEX_ASSERT_TRUE(worker_texture.is_valid());
	GDEX_EXPECT_LT(static_cast<int64_t>(wake_ms), static_cast<int64_t>(500));
	const int64_t fallbacks_after = fallback_total();
	GDEX_EXPECT_GE(fallbacks_after - fallbacks_before, static_cast<int64_t>(1));
}

GDEX_TEST_T(loader, cache_mode_replace_refreshes_entry, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_012_replace.dstex";
	if (!write_loose_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const godot::String res_path(dstex_path);
	godot::Ref<godot::Texture2D> seeded(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REUSE));
	GDEX_ASSERT_TRUE(seeded.is_valid());

	godot::Ref<godot::Texture2D> replaced(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_REPLACE));
	GDEX_ASSERT_TRUE(replaced.is_valid());
	GDEX_EXPECT_EQ(replaced->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(replaced->get_height(), LOADER_TEX_HEIGHT);

	// The REPLACE result is what the cache now holds.
	godot::Ref<godot::Texture2D> cached = cache->get_cached(res_path, godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(cached.is_valid());
	GDEX_EXPECT_TRUE(cached.ptr() == replaced.ptr());

	remove_user_file(dstex_path);
}

// --- Virtual paths: res://textures.dspkg entries -----------------------------------

GDEX_TEST_T(loader, virtual_dspkg_path_resolves_through_archive, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_012_virtual.dstex";
	const char *dspkg_path = "user://gdextest_loader_012_virtual.dspkg";
	const char *virtual_path = "res://gdextest_loader_packaged_012.png";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("textures.dspkg staging failed");
	}

	// In gdextest (--editor), override editor bypass to verify archive resolution path.
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const godot::StringName tex2d(godot::String("Texture2D"));
	const godot::String res_path(virtual_path);

	// The packaged entry has no physical file, yet resolves via the archive when resolution is active.
	GDEX_EXPECT_FALSE(godot::FileAccess::file_exists(res_path));
	GDEX_EXPECT_TRUE(loader->_exists(res_path));
	GDEX_EXPECT_TRUE(loader->_get_resource_type(res_path) == godot::String("Texture2D"));
	GDEX_EXPECT_TRUE(loader->_recognize_path(res_path, tex2d));

	godot::Ref<godot::Texture2D> tex(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(tex->get_height(), LOADER_TEX_HEIGHT);

	// Entries not in the archive stay absent on every axis.
	const godot::String missing_entry("res://gdextest_loader_missing_012.png");
	GDEX_EXPECT_FALSE(loader->_exists(missing_entry));
	godot::Variant missing_result = loader->_load(missing_entry, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_EXPECT_TRUE(missing_result.get_type() == godot::Variant::NIL);

	godot::Error err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)err;
	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

GDEX_TEST_T(loader, editor_mode_unconditionally_bypasses_dspkg, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_ed_bypass.dstex";
	const char *dspkg_path = "user://gdextest_loader_ed_bypass.dspkg";
	const char *virtual_path = "res://gdextest_loader_ed_bypass.png";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("textures.dspkg staging failed");
	}

	// Ensure force_archive_resolution is explicitly false (default behavior).
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", false);
	}

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	// In editor mode (running under gdextest --editor), archive resolution is bypassed:
	// Virtual paths inside textures.dspkg must NOT be recognized or resolve.
	const godot::String res_path(virtual_path);
	GDEX_EXPECT_FALSE(loader->_exists(res_path));

	godot::Variant load_result = loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_EXPECT_TRUE(load_result.get_type() == godot::Variant::NIL);

	godot::Error err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)err;
	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

GDEX_TEST_T(loader, embedded_pck_detection_warning, TAG_INTEGRATION) {
	// True-embedded (VFS res:// true + physical globalized false) only occurs
	// inside an exported PCK, which unit tests cannot fabricate: in the
	// editor FileAccess::file_exists("res://x") and the globalized probe hit
	// the same disk file. This test exercises both automatable halves of the
	// probe so the warning branch runs without false positives:
	// (1) physical archive present -> resolves, no configuration error;
	// (2) archive absent -> empty resolution (missing path, not embedded).
	// Full embedded verification is manual: export with the .dspkg inside the
	// PCK and confirm the CONFIGURATION ERROR + CPU-decompression fallback.
	const char *dstex_path = "user://gdextest_loader_embedded.dstex";
	const char *dspkg_path = "user://gdextest_loader_embedded.dspkg";
	const char *virtual_path = "res://gdextest_loader_embedded.png";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("textures.dspkg staging failed");
	}

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	// (1) Staged res://textures.dspkg exists physically: the packaged entry
	// resolves through the archive (direct-VFS branch, embedded probe passes
	// silently since the globalized file exists too).
	const godot::String res_path(virtual_path);
	const bool staged_resolves = loader->_exists(res_path);
	if (!staged_resolves) {
		// Distinguish "the archive on disk is not the one just staged" from
		// "the loader refused to resolve it": probe the same file directly.
		godot::Ref<godot::DSPkg> probe;
		probe.instantiate();
		godot::Error probe_err = probe->open(godot::String("res://textures.dspkg"));
		godot::String global_path = ps ? ps->globalize_path(godot::String("res://textures.dspkg")) : godot::String("res://textures.dspkg");
		godot::Engine *engine = godot::Engine::get_singleton();
		godot::UtilityFunctions::push_warning(
				"embedded_pck_detection_warning: loader->_exists=false; res_exists=",
				godot::FileAccess::file_exists(godot::String("res://textures.dspkg")),
				" global_exists=", godot::FileAccess::file_exists(global_path),
				" global_path=", global_path,
				" probe_open=", static_cast<int64_t>(probe_err),
				" entries=", probe->get_entry_count(),
				" has_texture=", probe->has_texture(res_path),
				" force=", ps ? static_cast<bool>(ps->get_setting("dsgd_extension/force_archive_resolution")) : false,
				" editor=", engine ? engine->is_editor_hint() : false);
	}
	GDEX_EXPECT_TRUE(staged_resolves);

	// (2) Remove the archive: the packaged entry no longer resolves (missing,
	// and the loader's candidate-path diagnostic fires when bundle_dspkg set).
	godot::Error err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)err;
	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

// --- Live archive replacement is observed without a restart (#0182) ------------

GDEX_TEST_T(loader, archive_replacement_after_load_is_observed, TAG_INTEGRATION) {
	// The GPU path caches an IDStorageFile for the archive. It used to live for
	// the whole context, so a replacement could not even be written (remove
	// failed, safe-save rolled back) and a new load served the old bytes.
	// Two caches are covered here: the backend handle (released at batch
	// completion) and the loader's parsed TOC (revalidated by size + mtime).
	const char *a_dstex = "user://gdextest_loader_replace_a.dstex";
	const char *a_dspkg = "user://gdextest_loader_replace_a.dspkg";
	const char *a_virtual = "res://gdextest_loader_replace_a.png";
	const char *b_dstex = "user://gdextest_loader_replace_b.dstex";
	const char *b_dspkg = "user://gdextest_loader_replace_b.dspkg";
	const char *b_virtual = "res://gdextest_loader_replace_b.png";
	// Second entry so the replacement differs in size from the archive it
	// replaced: Godot's mtime has one-second granularity, and the size is what
	// makes a fast same-second replacement detectable.
	const char *b_control = "res://gdextest_loader_replace_b_control.png";

	if (!stage_textures_dspkg(ctx, a_dstex, a_dspkg, a_virtual)) {
		remove_user_file(a_dstex);
		remove_user_file(a_dspkg);
		GDEX_ABORT_TEST("archive A staging failed");
	}

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	// One loader instance for the whole test: reusing it is the point, because
	// it caches the parsed TOC as well as going through the backend handle.
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	godot::Ref<godot::Texture2D> first(loader->_load(godot::String(a_virtual), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(first.is_valid());
	GDEX_EXPECT_TRUE(loader->_exists(godot::String(a_virtual)));

	// Replace the archive over the same path WITHOUT releasing the context:
	// the completed batch must already have dropped its handle.
	if (!stage_textures_dspkg(ctx, b_dstex, b_dspkg, b_virtual, false, b_control)) {
		remove_user_file(a_dstex);
		remove_user_file(a_dspkg);
		remove_user_file(b_dstex);
		remove_user_file(b_dspkg);
		GDEX_ABORT_TEST("archive replacement failed: the previous handle is still locking res://textures.dspkg");
	}

	// Same instance: the stale TOC must be dropped and the new archive read.
	GDEX_EXPECT_FALSE(loader->_exists(godot::String(a_virtual)));
	GDEX_EXPECT_TRUE(loader->_exists(godot::String(b_virtual)));
	GDEX_EXPECT_TRUE(loader->_exists(godot::String(b_control)));
	godot::Ref<godot::Texture2D> second(loader->_load(godot::String(b_virtual), godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_EXPECT_TRUE(second.is_valid());

	remove_user_file(a_dstex);
	remove_user_file(a_dspkg);
	remove_user_file(b_dstex);
	remove_user_file(b_dspkg);
}

// --- Runtime archive_name changes must be observed by the sync loader ---------------

namespace {

// Builds an archive at user:// and copies it to a named res:// archive. Mirrors
// stage_textures_dspkg's proven remove + copy + reopen-verify shape.
bool stage_named_archive(const char *p_user_archive, const char *p_res_archive,
		const char *p_dstex_path, const char *p_virtual_path) {
	remove_user_file(p_user_archive);
	(void)godot::DirAccess::remove_absolute(godot::String(p_res_archive));
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	if (builder.is_null() || builder->create(godot::String(p_user_archive)) != godot::OK ||
			builder->add_texture(godot::String(p_virtual_path), godot::String(p_dstex_path)) != godot::OK ||
			builder->finalize() != godot::OK) {
		return false;
	}
	if (godot::DirAccess::copy_absolute(godot::String(p_user_archive), godot::String(p_res_archive)) != godot::OK) {
		return false;
	}
	godot::Ref<godot::DSPkg> verify;
	verify.instantiate();
	return verify.is_valid() && verify->open(godot::String(p_res_archive)) == godot::OK &&
			verify->has_texture(godot::String(p_virtual_path));
}

void call_ds_reinit() {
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

godot::Object *ds_singleton_object() {
	godot::Engine *engine = godot::Engine::get_singleton();
	if (engine == nullptr || !engine->has_singleton(godot::StringName("DSContext"))) {
		return nullptr;
	}
	return engine->get_singleton(godot::StringName("DSContext"));
}

void restore_archive_settings(godot::ProjectSettings *ps, bool p_had_force,
		const godot::Variant &p_prev_force, bool p_had_name, const godot::Variant &p_prev_name) {
	if (ps == nullptr) {
		return;
	}
	if (p_had_force) {
		ps->set_setting("dsgd_extension/force_archive_resolution", p_prev_force);
	} else {
		ps->clear("dsgd_extension/force_archive_resolution");
	}
	if (p_had_name) {
		ps->set_setting("dsgd_extension/archive_name", p_prev_name);
	} else {
		ps->clear("dsgd_extension/archive_name");
	}
}

} // namespace

GDEX_TEST_T(loader, archive_name_change_switches_resolved_archive, TAG_INTEGRATION) {
	const char *a_dstex = "user://gdextest_loader_name_a.dstex";
	const char *a_user_pkg = "user://gdextest_loader_name_a.dspkg";
	const char *a_virtual = "res://gdextest_loader_name_a.png";
	const char *b_dstex = "user://gdextest_loader_name_b.dstex";
	const char *b_user_pkg = "user://gdextest_loader_name_raw.dspkg";
	const char *b_res_pkg = "res://textures_raw.dspkg";
	const char *b_virtual = "res://gdextest_loader_name_b.png";

	if (!stage_textures_dspkg(ctx, a_dstex, a_user_pkg, a_virtual)) {
		remove_user_file(a_dstex);
		GDEX_ABORT_TEST("default archive staging failed");
	}
	if (!write_loose_dstex(b_dstex) || !stage_named_archive(b_user_pkg, b_res_pkg, b_dstex, b_virtual)) {
		remove_user_file(a_dstex);
		remove_user_file(b_dstex);
		GDEX_ABORT_TEST("custom archive staging failed");
	}

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const bool had_force = ps != nullptr && ps->has_setting("dsgd_extension/force_archive_resolution");
	const godot::Variant prev_force = had_force ? ps->get_setting("dsgd_extension/force_archive_resolution") : godot::Variant();
	const bool had_name = ps != nullptr && ps->has_setting("dsgd_extension/archive_name");
	const godot::Variant prev_name = had_name ? ps->get_setting("dsgd_extension/archive_name") : godot::Variant();
	if (ps != nullptr) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
		ps->set_setting("dsgd_extension/archive_name", "textures.dspkg");
	}
	ctx.add_teardown([ps, had_force, prev_force, had_name, prev_name, a_dstex, b_dstex]() {
		godot::Object *ds = ds_singleton_object();
		if (ds != nullptr) {
			ds->call(godot::StringName("shutdown_ds"));
		}
		(void)godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
		(void)godot::DirAccess::remove_absolute(godot::String("res://textures_raw.dspkg"));
		remove_user_file(a_dstex);
		remove_user_file(b_dstex);
		restore_archive_settings(ps, had_force, prev_force, had_name, prev_name);
		if (ds != nullptr) {
			ds->call(godot::StringName("initialize_ds"));
		}
	});

	// One loader instance across both legs: the reported case is a live object
	// that must observe a runtime rename without being reconstructed.
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	GDEX_EXPECT_TRUE(loader->_exists(godot::String(a_virtual)));
	GDEX_EXPECT_FALSE(loader->_exists(godot::String(b_virtual)));

	if (ps != nullptr) {
		ps->set_setting("dsgd_extension/archive_name", "textures_raw.dspkg");
	}
	call_ds_reinit();

	GDEX_EXPECT_FALSE(loader->_exists(godot::String(a_virtual)));
	GDEX_EXPECT_TRUE(loader->_exists(godot::String(b_virtual)));
	godot::Ref<godot::Texture2D> tex(loader->_load(godot::String(b_virtual), godot::String(""), false,
			godot::ResourceLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(tex->get_height(), LOADER_TEX_HEIGHT);
}

GDEX_TEST_T(loader, archive_name_change_invalidates_cached_miss, TAG_INTEGRATION) {
	const char *src = "user://gdextest_loader_name_miss.dstex";
	const char *user_pkg = "user://gdextest_loader_name_miss_raw.dspkg";
	const char *res_pkg = "res://textures_raw.dspkg";
	const char *virtual_path = "res://gdextest_loader_name_miss.png";

	// No archive at any candidate: the first probe caches an empty resolution.
	(void)godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)godot::DirAccess::remove_absolute(godot::String(res_pkg));

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const bool had_force = ps != nullptr && ps->has_setting("dsgd_extension/force_archive_resolution");
	const godot::Variant prev_force = had_force ? ps->get_setting("dsgd_extension/force_archive_resolution") : godot::Variant();
	const bool had_name = ps != nullptr && ps->has_setting("dsgd_extension/archive_name");
	const godot::Variant prev_name = had_name ? ps->get_setting("dsgd_extension/archive_name") : godot::Variant();
	if (ps != nullptr) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
		ps->set_setting("dsgd_extension/archive_name", "textures.dspkg");
	}
	ctx.add_teardown([ps, had_force, prev_force, had_name, prev_name, src, user_pkg, res_pkg]() {
		godot::Object *ds = ds_singleton_object();
		if (ds != nullptr) {
			ds->call(godot::StringName("shutdown_ds"));
		}
		(void)godot::DirAccess::remove_absolute(godot::String(res_pkg));
		remove_user_file(src);
		remove_user_file(user_pkg);
		restore_archive_settings(ps, had_force, prev_force, had_name, prev_name);
		if (ds != nullptr) {
			ds->call(godot::StringName("initialize_ds"));
		}
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	GDEX_EXPECT_FALSE(loader->_exists(godot::String(virtual_path)));

	if (!write_loose_dstex(src) || !stage_named_archive(user_pkg, res_pkg, src, virtual_path)) {
		remove_user_file(src);
		GDEX_ABORT_TEST("custom archive staging failed after cached miss");
	}

	if (ps != nullptr) {
		ps->set_setting("dsgd_extension/archive_name", "textures_raw.dspkg");
	}
	call_ds_reinit();

	GDEX_EXPECT_TRUE(loader->_exists(godot::String(virtual_path)));
	godot::Ref<godot::Texture2D> tex(loader->_load(godot::String(virtual_path), godot::String(""), false,
			godot::ResourceLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(tex.is_valid());
}

// --- .dspkg branch: _load returns the archive resource ---------------------------------

GDEX_TEST_T(loader, load_dspkg_returns_archive_resource, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_012_pkg.dstex";
	const char *dspkg_path = "user://gdextest_loader_012_pkg.dspkg";
	const char *virtual_path = "res://gdextest_loader_pkg_entry_012.png";
	if (!write_loose_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_ASSERT_TRUE(builder.is_valid());
	GDEX_ASSERT_TRUE(builder->create(godot::String(dspkg_path)) == godot::OK);
	GDEX_ASSERT_TRUE(builder->add_texture(godot::String(virtual_path), godot::String(dstex_path)) == godot::OK);
	GDEX_ASSERT_TRUE(builder->finalize() == godot::OK);
	builder.unref();

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const godot::String res_path(dspkg_path);
	GDEX_EXPECT_TRUE(loader->_get_resource_type(res_path) == godot::String("Resource"));
	GDEX_EXPECT_TRUE(loader->_exists(res_path));

	godot::Ref<godot::DSPkg> pkg(loader->_load(res_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(pkg.is_valid());
	GDEX_EXPECT_EQ(pkg->get_entry_count(), 1);
	GDEX_EXPECT_TRUE(pkg->has_texture(godot::String(virtual_path)));

	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

// --- .dspkg instance isolation ------------------------------------------------------
//
// The loader keeps a parsed archive for in-archive .dstex redirection. A public
// .dspkg load must not hand that instance out: DSPkg::open() clears the entry
// tables, so a caller's failed open would silently empty the loader's view and
// every packaged texture after it would load as null. The invariant is that the
// object the resource system returns is never the object the loader keeps.

GDEX_TEST_T(loader, dspkg_resource_instance_isolated_from_loader_cache, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_isolated.dstex";
	const char *dspkg_path = "user://gdextest_loader_isolated.dspkg";
	const char *virtual_path = "res://gdextest_loader_isolated_entry.png";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("textures.dspkg staging failed");
	}

	// In gdextest (--editor), override editor bypass so the archive resolves.
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const godot::String archive_path("res://textures.dspkg");
	const godot::String entry_path(virtual_path);

	// T1: prime the loader's internal archive cache through the redirection path.
	GDEX_EXPECT_TRUE(loader->_exists(entry_path));

	// T2/T3: the public archive load works and returns a usable archive.
	godot::Ref<godot::DSPkg> pub(loader->_load(archive_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(pub.is_valid());
	GDEX_EXPECT_EQ(pub->get_entry_count(), 1);
	GDEX_EXPECT_TRUE(pub->has_texture(entry_path));

	// T4: a second load is a distinct object, not the loader's cache entry.
	godot::Ref<godot::DSPkg> pub_again(loader->_load(archive_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(pub_again.is_valid());
	GDEX_EXPECT_TRUE(pub.ptr() != pub_again.ptr());

	// T5: poison the public handle with an open() that cannot succeed. DSPkg::open()
	// clears the entry tables on entry and leaves them cleared when it fails.
	godot::Error poison_err = pub->open(godot::String("user://gdextest_loader_isolated_missing.dspkg"));
	GDEX_EXPECT_TRUE(poison_err != godot::OK);
	GDEX_EXPECT_EQ(pub->get_entry_count(), 0);

	// T6: the loader's archive view survives the mutation.
	GDEX_EXPECT_TRUE(loader->_exists(entry_path));

	// T7: an in-archive texture still loads through the untouched cache.
	godot::Ref<godot::Texture2D> tex(loader->_load(entry_path, godot::String(""), false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE));
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), LOADER_TEX_WIDTH);
	GDEX_EXPECT_EQ(tex->get_height(), LOADER_TEX_HEIGHT);

	godot::Error err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
	(void)err;
	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

// --- v2 mip-table contract -------------------------------------------------
//
// read_header()/read_from_file() now require a v2 mip table to (a) declare a
// plausible footprint per level, (b) add up to the header totals, and (c) match
// the padded footprint of its own mip level. Before this, the loader expanded
// one destination buffer per mip straight from the table with no aggregate
// bound, so a ~1 KB file could request gigabytes from ResourceLoader.load();
// and the old header-level width*height*32 heuristic refused the writer's own
// output for small or narrow textures, whose padded rows exceed that bound.

namespace {

constexpr int64_t DSTEX_OFF_ORIGINAL = 24;
constexpr int64_t DSTEX_OFF_ENTRY0 = 48;
constexpr int64_t DSTEX_V2_ENTRY_SIZE = 24;
constexpr int64_t DSTEX_ENTRY_OFF_UNCOMPRESSED = 12;

godot::PackedByteArray loader_read_all_bytes(const char *p_path) {
	godot::Ref<godot::FileAccess> file = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::READ);
	godot::PackedByteArray bytes;
	if (file.is_valid()) {
		bytes = file->get_buffer(static_cast<int64_t>(file->get_length()));
		file->close();
	}
	return bytes;
}

bool loader_write_all_bytes(const char *p_path, const godot::PackedByteArray &p_bytes) {
	godot::Ref<godot::FileAccess> file = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::WRITE);
	if (file.is_null()) {
		return false;
	}
	file->store_buffer(p_bytes);
	const bool ok = file->get_error() == godot::OK;
	file->close();
	return ok;
}

void loader_put_u32(godot::PackedByteArray &p_bytes, int64_t p_offset, uint32_t p_value) {
	for (int i = 0; i < 4; ++i) {
		p_bytes[p_offset + i] = static_cast<uint8_t>((p_value >> (8 * i)) & 0xFFu);
	}
}

void loader_put_u64(godot::PackedByteArray &p_bytes, int64_t p_offset, uint64_t p_value) {
	for (int i = 0; i < 8; ++i) {
		p_bytes[p_offset + i] = static_cast<uint8_t>((p_value >> (8 * i)) & 0xFFu);
	}
}

// Copies p_src to p_dst and patches one mip entry's uncompressed_size (p_mip >= 0)
// and/or the header original_size, so a test can break exactly one clause.
bool patch_v2_mip_table(const char *p_src, const char *p_dst, int p_mip, uint32_t p_uncompressed,
		bool p_patch_original, uint64_t p_original) {
	godot::PackedByteArray bytes = loader_read_all_bytes(p_src);
	if (bytes.is_empty()) {
		return false;
	}
	if (p_mip >= 0) {
		loader_put_u32(bytes, DSTEX_OFF_ENTRY0 + DSTEX_V2_ENTRY_SIZE * p_mip + DSTEX_ENTRY_OFF_UNCOMPRESSED, p_uncompressed);
	}
	if (p_patch_original) {
		loader_put_u64(bytes, DSTEX_OFF_ORIGINAL, p_original);
	}
	return loader_write_all_bytes(p_dst, bytes);
}

// Writes a v2 .dstex carrying the natural (unpadded) data of a full RGBA8 mip
// chain for p_width x p_height. The writer pads each level itself.
bool write_rgba8_chain(const char *p_path, int p_width, int p_height) {
	godot::PackedByteArray payload;
	int mip_count = 0;
	int w = p_width;
	int h = p_height;
	while (mip_count < 16) {
		const int64_t size = static_cast<int64_t>(w) * static_cast<int64_t>(h) * 4;
		const int64_t base = payload.size();
		payload.resize(base + size);
		for (int64_t i = 0; i < size; ++i) {
			payload[base + i] = static_cast<uint8_t>((i * 31 + mip_count * 7) & 0xFF);
		}
		++mip_count;
		if (w == 1 && h == 1) {
			break;
		}
		w = w > 1 ? w / 2 : 1;
		h = h > 1 ? h / 2 : 1;
	}
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	return dstex->write_to_file(godot::String(p_path), payload, p_width, p_height,
				   godot::Image::FORMAT_RGBA8, mip_count, 1) == godot::OK;
}

godot::Ref<godot::Texture2D> loader_load(const char *p_path) {
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	const godot::Variant result = loader->_load(godot::String(p_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	return godot::Ref<godot::Texture2D>(result);
}

} // namespace

GDEX_TEST_T(loader, v2_mip_sum_mismatch_rejected, TAG_INTEGRATION) {
	const char *base = "user://gdextest_loader_miptable_base.dstex";
	const char *patched = "user://gdextest_loader_miptable_sum.dstex";
	if (!write_loose_dstex(base)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();
	// Control: the unpatched writer output parses, so a rejection below is
	// attributable to the patched field and not to fixture assembly.
	GDEX_ASSERT_TRUE(!reader->read_header(godot::String(base)).is_empty());

	// One entry claims 4 KiB while the header total stays 1 KiB.
	GDEX_ASSERT_TRUE(patch_v2_mip_table(base, patched, 0, 4096u, false, 0));

	GDEX_EXPECT_TRUE(reader->read_header(godot::String(patched)).is_empty());
	GDEX_EXPECT_TRUE(reader->read_from_file(godot::String(patched)).is_empty());
	GDEX_EXPECT_TRUE(loader_load(patched).is_null());

	remove_user_file(base);
	remove_user_file(patched);
}

GDEX_TEST_T(loader, v2_mip_uncompressed_underflow_rejected, TAG_INTEGRATION) {
	const char *base = "user://gdextest_loader_miptable_base2.dstex";
	const char *patched = "user://gdextest_loader_miptable_underflow.dstex";
	if (!write_loose_dstex(base)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();

	// 0xFFFFFFFF arrives as int32 -1 and would become a 4 GiB uint32 resize.
	GDEX_ASSERT_TRUE(patch_v2_mip_table(base, patched, 0, 0xFFFFFFFFu, false, 0));

	GDEX_EXPECT_TRUE(reader->read_header(godot::String(patched)).is_empty());
	GDEX_EXPECT_TRUE(loader_load(patched).is_null());

	remove_user_file(base);
	remove_user_file(patched);
}

GDEX_TEST_T(loader, v2_mip_footprint_must_match_layout, TAG_INTEGRATION) {
	const char *base = "user://gdextest_loader_miptable_base3.dstex";
	const char *patched = "user://gdextest_loader_miptable_layout.dstex";
	if (!write_loose_dstex(base)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();

	// Sums stay consistent (mip 2048 == original 2048) so only the per-level
	// footprint comparison can reject: 64x4 RGBA8 pads to 1024, not 2048.
	GDEX_ASSERT_TRUE(patch_v2_mip_table(base, patched, 0, 2048u, true, 2048u));

	GDEX_EXPECT_TRUE(reader->read_header(godot::String(patched)).is_empty());
	GDEX_EXPECT_TRUE(loader_load(patched).is_null());

	remove_user_file(base);
	remove_user_file(patched);
}

GDEX_TEST_T(loader, small_mip_chain_loads, TAG_INTEGRATION) {
	// Regression for the too-strict width*height*32 clause: an 8x8 RGBA8 full
	// chain costs 3840 padded bytes against a 2048 heuristic, so the writer's own
	// output used to be refused by every reader.
	const char *path = "user://gdextest_loader_small_chain.dstex";
	if (!write_rgba8_chain(path, 8, 8)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();
	const godot::Dictionary header = reader->read_header(godot::String(path));
	GDEX_ASSERT_TRUE(!header.is_empty());

	godot::Ref<godot::Texture2D> tex = loader_load(path);
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), 8);
	GDEX_EXPECT_EQ(tex->get_height(), 8);

	remove_user_file(path);
}

GDEX_TEST_T(loader, narrow_mip_chain_loads, TAG_INTEGRATION) {
	// A 4-px-wide texture pads every mip row to 256 bytes; its footprint sum
	// (524032) is 4x the width*height*32 heuristic (131072) and used to be
	// rejected outright.
	const char *path = "user://gdextest_loader_narrow_chain.dstex";
	if (!write_rgba8_chain(path, 4, 1024)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();
	GDEX_ASSERT_TRUE(!reader->read_header(godot::String(path)).is_empty());

	godot::Ref<godot::Texture2D> tex = loader_load(path);
	GDEX_ASSERT_TRUE(tex.is_valid());
	GDEX_EXPECT_EQ(tex->get_width(), 4);
	GDEX_EXPECT_EQ(tex->get_height(), 1024);

	remove_user_file(path);
}

// --- Lazy initialization must never publish the software backend --------------
//
// A resource load can reach the loader's lazy initialization on a background
// worker (proved at runtime: the worker prints main_thread=false for both
// load_threaded_request modes). Before this contract, such a caller either burned
// the whole device-acquisition budget or published FallbackBackend for the entire
// process, silently disabling DirectStorage until the next explicit shutdown.

#ifdef _WIN32
namespace {

// The environment gate: these cases only mean anything with a live D3D12 device.
bool loader_worker_gate_d3d12() {
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
	return rd != nullptr && rs->get_current_rendering_driver_name().to_lower() == "d3d12";
}

} // namespace
#endif

GDEX_TEST_T(loader, worker_lazy_init_defers_to_main_thread, TAG_INTEGRATION) {
#ifdef _WIN32
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("Lazy-init decision seams are DEBUG/DEV-only.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!loader_worker_gate_d3d12()) {
		GDEX_SKIP("No live D3D12 RenderingDevice (headless or non-D3D12 driver).");
	}
	ctx.add_teardown([ds]() {
		ds->shutdown_ds();
		ds->initialize_ds();
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	ds->shutdown_ds();
	GDEX_EXPECT_FALSE(ds->is_initialized());

	bool deferred = false;
	{
		std::thread worker([&loader, &deferred]() {
			deferred = loader->_debug_loader_init_decision_for_testing();
		});
		worker.join();
	}

	// The worker must defer, not initialize: an acquisition it cannot serve would
	// publish the software fallback for the whole context.
	GDEX_EXPECT_TRUE(deferred);
	GDEX_EXPECT_FALSE(ds->is_initialized());
	GDEX_EXPECT_STR_NE(ds->get_active_backend_name(), godot::String("SoftwareFallback"));

	// What the main thread does when it drains the deferred call.
	loader->_debug_run_pending_loader_init_for_testing();
	GDEX_EXPECT_TRUE(ds->is_initialized());
	GDEX_EXPECT_TRUE(ds->is_d3d12_backend());
#endif
#else
	(void)ctx;
	GDEX_SKIP("Win32 backend is excluded from the test build on non-Windows.");
#endif
}

GDEX_TEST_T(loader, threaded_load_before_init_keeps_d3d12, TAG_INTEGRATION) {
#ifdef _WIN32
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	godot::ResourceLoader *rl = godot::ResourceLoader::get_singleton();
	if (rl == nullptr) {
		GDEX_SKIP("ResourceLoader singleton unavailable.");
	}
	if (!loader_worker_gate_d3d12()) {
		GDEX_SKIP("No live D3D12 RenderingDevice (headless or non-D3D12 driver).");
	}
	ctx.add_teardown([ds]() {
		ds->shutdown_ds();
		ds->initialize_ds();
	});

	const char *dstex_path = "user://gdextest_loader_worker_init.dstex";
	ctx.add_teardown([dstex_path]() { remove_user_file(dstex_path); });
	if (!write_loose_dstex(dstex_path)) {
		GDEX_ABORT_TEST("fixture DSTex write failed");
	}

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const bool modes[2] = { false, true };
	for (int m = 0; m < 2; ++m) {
		ds->shutdown_ds();
		GDEX_EXPECT_FALSE(ds->is_initialized());

		bool loaded_ok = false;
		for (int attempt = 0; attempt < 3 && !loaded_ok; ++attempt) {
			godot::Error req = rl->load_threaded_request(dstex_path, "Texture2D", modes[m],
					godot::ResourceLoader::CACHE_MODE_IGNORE);
			GDEX_ASSERT_EQ(static_cast<int64_t>(req), static_cast<int64_t>(godot::OK));

			int polls = 0;
			while (polls++ < 20000) {
				godot::ResourceLoader::ThreadLoadStatus status = rl->load_threaded_get_status(dstex_path);
				if (status != godot::ResourceLoader::THREAD_LOAD_IN_PROGRESS) {
					break;
				}
				godot::OS::get_singleton()->delay_usec(1000);
			}
			godot::ResourceLoader::ThreadLoadStatus status = rl->load_threaded_get_status(dstex_path);
			godot::Ref<godot::Resource> loaded = rl->load_threaded_get(dstex_path);
			loaded_ok = status == godot::ResourceLoader::THREAD_LOAD_LOADED && loaded.is_valid();
		}
		GDEX_EXPECT_TRUE(loaded_ok);

		// The load may reach the loader on a worker; it must never have published
		// the software backend. If initialization is still pending, drain it the way
		// the main thread would, then both invariants must hold.
		GDEX_EXPECT_STR_NE(ds->get_active_backend_name(), godot::String("SoftwareFallback"));
		if (!ds->is_initialized()) {
			loader->_debug_run_pending_loader_init_for_testing();
		}
		GDEX_EXPECT_TRUE(ds->is_initialized());
		GDEX_EXPECT_TRUE(ds->is_d3d12_backend());
	}
#else
	(void)ctx;
	GDEX_SKIP("Win32 backend is excluded from the test build on non-Windows.");
#endif
}

#ifdef _WIN32
namespace {

// 64x64 RGBA8, one mip, unchunked (chunk_size_kb 0) and not forced to the CPU
// path: the loader attempts the whole-subresource GPU upload and, when that
// fails, falls back to CPU decompression.
bool write_failed_gpu_release_fixture(const char *p_path) {
	godot::PackedByteArray payload;
	payload.resize(64 * 64 * 4);
	for (int64_t i = 0; i < payload.size(); ++i) {
		payload[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
	}
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	return dstex->write_to_file(godot::String(p_path), payload, 64, 64,
				   godot::Image::FORMAT_RGBA8, 1, 1, false, false) == godot::OK;
}

} // namespace
#endif

// A failed GPU upload must not destroy its device texture inline: the backend can
// still own the RID in a staged or zombie batch slot, and freeing it there is a
// use-after-free against live DMA. The RID goes through the shared release queue
// instead, which re-tests in-flight and defers until the governing fence retires.
GDEX_TEST_T(loader, gpu_failed_upload_defers_rid_release, TAG_INTEGRATION) {
#ifdef _WIN32
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The flush-submission seam is compiled out of release builds.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
		GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver).");
	}
	if (!loader_worker_gate_d3d12()) {
		GDEX_SKIP("No live D3D12 RenderingDevice (headless or non-D3D12 driver).");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	godot::RenderingDevice *rd = rs->get_rendering_device();

	const char *dstex_path = "user://gdextest_loader_failed_gpu_release.dstex";
	// One teardown so the order is explicit: the context goes down (dropping any
	// batch handle on the file) before the fixture is removed, then the backend is
	// restored for the suites that run after this one.
	ctx.add_teardown([ds, dstex_path]() {
		ds->shutdown_ds();
		remove_user_file(dstex_path);
		ds->initialize_ds();
	});
	GDEX_ASSERT_TRUE(write_failed_gpu_release_fixture(dstex_path));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	// The GPU upload's synchronous flush returns without submitting, which is the
	// state submit_batch()'s pre-submit early returns leave behind in production.
	ds->_debug_skip_next_flush_submission_for_testing();

	godot::Variant result = loader->_load(godot::String(dstex_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> texture(result);
	GDEX_ASSERT_TRUE(texture.is_valid());

	const godot::RID failed_rid = loader->_debug_last_failed_gpu_rid_for_testing();
	GDEX_ASSERT_TRUE(failed_rid.is_valid());
	// The premise: at the release decision the backend still reported it in use.
	GDEX_EXPECT_TRUE(loader->_debug_last_failed_gpu_rid_was_in_flight_for_testing());

	// Released, not destroyed, while a backend slot still owns it.
	GDEX_EXPECT_TRUE(rd->texture_is_valid(failed_rid));

	// ... and retired rather than leaked once the fence has and the queue drains.
	ds->wait_for_completion(5000);
	ds->collect_completed_results();
	godot::DSTextureCache::flush_deferred_rid_releases(true);
	GDEX_EXPECT_FALSE(rd->texture_is_valid(failed_rid));
#endif
#else
	(void)ctx;
	GDEX_SKIP("Win32 backend is excluded from the test build on non-Windows.");
#endif
}

GDEX_TEST_T(loader, layered_gpu_failed_upload_defers_rid_release, TAG_INTEGRATION) {
#ifdef _WIN32
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The flush-submission seam is compiled out of release builds.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
		GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver).");
	}
	if (!loader_worker_gate_d3d12()) {
		GDEX_SKIP("No live D3D12 RenderingDevice (headless or non-D3D12 driver).");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	if (rs == nullptr || !rs->is_on_render_thread()) {
		GDEX_SKIP("Loader GPU branch requires the render thread.");
	}
	godot::RenderingDevice *rd = rs->get_rendering_device();

	const char *dstex_path = "user://gdextest_loader_layered_failed_gpu_release.dstex";
	ctx.add_teardown([ds, dstex_path]() {
		ds->shutdown_ds();
		remove_user_file(dstex_path);
		ds->initialize_ds();
	});
	GDEX_ASSERT_TRUE(write_layered_loader_dstex(dstex_path));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	ds->_debug_skip_next_flush_submission_for_testing();

	godot::Variant result = loader->_load(godot::String(dstex_path), godot::String(""), false, godot::ResourceLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> texture(result);
	GDEX_ASSERT_TRUE(texture.is_valid());

	const godot::RID failed_rid = loader->_debug_last_failed_gpu_rid_for_testing();
	GDEX_ASSERT_TRUE(failed_rid.is_valid());
	// The premise: at the release decision the backend still reported it in use.
	GDEX_EXPECT_TRUE(loader->_debug_last_failed_gpu_rid_was_in_flight_for_testing());

	// Released, not destroyed, while a backend slot still owns it.
	GDEX_EXPECT_TRUE(rd->texture_is_valid(failed_rid));

	// ... and retired rather than leaked once the fence has and the queue drains.
	ds->flush_batch();
	ds->wait_for_completion(5000);
	ds->collect_completed_results();
	godot::DSTextureCache::flush_deferred_rid_releases(true);
	GDEX_EXPECT_FALSE(rd->texture_is_valid(failed_rid));
#endif
#else
	(void)ctx;
	GDEX_SKIP("Win32 backend is excluded from the test build on non-Windows.");
#endif
}

// --- Archive lookups must not wait behind another thread's archive I/O ---------
//
// The loader keeps one parsed archive per process and guards the cache with
// archive_mutex, which every archive-backed ResourceLoader query passes through.
// The cache is corrected by kernel I/O: a size/mtime freshness probe per lookup,
// and a full TOC read plus decrypt when the file changed. That I/O used to run
// inside the mutex, so a main-thread query waited for a worker's file I/O. These
// two cases park a worker at each I/O site through the DEBUG hook and ask whether
// the mutex is free there.

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)

GDEX_TEST_T(loader, archive_probe_does_not_run_under_lookup_mutex, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_lock_probe.dstex";
	const char *dspkg_path = "user://gdextest_loader_lock_probe.dspkg";
	const char *virtual_path = "res://gdextest_loader_lock_probe.png";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("textures.dspkg staging failed");
	}

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ctx.add_teardown([loader]() { loader->_debug_set_archive_io_hook_for_testing({}); });

	// Warm the cache on this thread: the case is about a lookup that arrives while
	// another thread is already in the probe, not about the cold open.
	GDEX_ASSERT_TRUE(loader->_exists(godot::String(virtual_path)));

	std::atomic<bool> parked{ false };
	std::atomic<bool> release_park{ false };
	loader->_debug_set_archive_io_hook_for_testing([&parked, &release_park](int p_site) {
		if (p_site != godot::DSResourceFormatLoader::ARCHIVE_IO_PROBE) {
			return;
		}
		parked.store(true);
		// Self-releasing: a broken build must not hang the suite here.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!release_park.load() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});

	std::atomic<bool> lookup_result{ false };
	std::thread worker([&loader, &lookup_result, virtual_path]() {
		lookup_result.store(loader->_exists(godot::String(virtual_path)));
	});

	const bool entered = wait_for_flag(parked, 5000);
	// The invariant: the lock every lookup takes is free while the probe's kernel
	// I/O runs. Held while the I/O is inside the critical section, free once it is not.
	const bool mutex_free = entered && loader->_debug_archive_mutex_is_free_for_testing();

	release_park.store(true);
	worker.join();
	loader->_debug_set_archive_io_hook_for_testing({});

	GDEX_EXPECT_TRUE(entered);
	GDEX_EXPECT_TRUE(mutex_free);
	GDEX_EXPECT_TRUE(lookup_result.load());

	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

GDEX_TEST_T(loader, archive_open_does_not_run_under_lookup_mutex, TAG_INTEGRATION) {
	const char *dstex_path = "user://gdextest_loader_lock_open.dstex";
	const char *dspkg_path = "user://gdextest_loader_lock_open.dspkg";
	const char *virtual_path = "res://gdextest_loader_lock_open.png";
	if (!stage_textures_dspkg(ctx, dstex_path, dspkg_path, virtual_path)) {
		remove_user_file(dstex_path);
		remove_user_file(dspkg_path);
		GDEX_ABORT_TEST("textures.dspkg staging failed");
	}

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps) {
		ps->set_setting("dsgd_extension/force_archive_resolution", true);
	}
	ctx.add_teardown([ps]() {
		if (ps) {
			ps->set_setting("dsgd_extension/force_archive_resolution", false);
		}
	});

	// A fresh instance, so the lookup below is this archive's cold open.
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ctx.add_teardown([loader]() { loader->_debug_set_archive_io_hook_for_testing({}); });

	std::atomic<bool> parked{ false };
	std::atomic<bool> release_park{ false };
	loader->_debug_set_archive_io_hook_for_testing([&parked, &release_park](int p_site) {
		if (p_site != godot::DSResourceFormatLoader::ARCHIVE_IO_OPEN) {
			return;
		}
		parked.store(true);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!release_park.load() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});

	std::atomic<bool> lookup_result{ false };
	std::thread worker([&loader, &lookup_result, virtual_path]() {
		lookup_result.store(loader->_exists(godot::String(virtual_path)));
	});

	const bool entered = wait_for_flag(parked, 5000);
	// The parse is the long one: TOC read plus decrypt. A lookup must not wait for it.
	const bool mutex_free = entered && loader->_debug_archive_mutex_is_free_for_testing();

	release_park.store(true);
	worker.join();
	loader->_debug_set_archive_io_hook_for_testing({});

	GDEX_EXPECT_TRUE(entered);
	GDEX_EXPECT_TRUE(mutex_free);
	// The worker still parsed and published the archive it opened.
	GDEX_EXPECT_TRUE(lookup_result.load());

	remove_user_file(dstex_path);
	remove_user_file(dspkg_path);
}

#else

GDEX_TEST_T(loader, archive_probe_does_not_run_under_lookup_mutex, TAG_INTEGRATION) {
	(void)ctx;
	GDEX_SKIP("The archive I/O parking seam is compiled out of release builds.");
}

GDEX_TEST_T(loader, archive_open_does_not_run_under_lookup_mutex, TAG_INTEGRATION) {
	(void)ctx;
	GDEX_SKIP("The archive I/O parking seam is compiled out of release builds.");
}

#endif

namespace {

godot::PackedByteArray make_chunked_rgba8_chain(int p_width, int p_height, int p_mips, int p_salt) {
	godot::PackedByteArray data;
	int w = p_width;
	int h = p_height;
	for (int mip = 0; mip < p_mips; ++mip) {
		const int64_t old_size = data.size();
		const int64_t mip_bytes = static_cast<int64_t>(w) * static_cast<int64_t>(h) * 4;
		data.resize(old_size + mip_bytes);
		uint8_t *dst = data.ptrw() + old_size;
		for (int y = 0; y < h; ++y) {
			const uint8_t r = static_cast<uint8_t>((y * 7 + mip * 37 + p_salt * 53 + 3) & 0xFF);
			const uint8_t g = static_cast<uint8_t>((y * 11 + mip * 17 + p_salt * 29 + 5) & 0xFF);
			const uint8_t b = static_cast<uint8_t>((y * 13 + mip * 23 + p_salt * 41 + 7) & 0xFF);
			for (int x = 0; x < w; ++x) {
				uint8_t *px = dst + (static_cast<int64_t>(y) * w + x) * 4;
				px[0] = r;
				px[1] = g;
				px[2] = b;
				px[3] = 255;
			}
		}
		w = std::max(1, w / 2);
		h = std::max(1, h / 2);
	}
	return data;
}

godot::PackedByteArray make_chunked_dxt1_payload(int p_width, int p_height) {
	const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(
			static_cast<uint32_t>(p_width), static_cast<uint32_t>(p_height), godot::Image::FORMAT_DXT1);
	godot::PackedByteArray data;
	if (layout.source_row_bytes == 0 || layout.row_count == 0 || layout.source_size == 0) {
		return data;
	}
	data.resize(static_cast<int64_t>(layout.source_size));
	uint8_t *dst = data.ptrw();
	for (uint64_t row = 0; row < layout.row_count; ++row) {
		memset(dst + row * layout.source_row_bytes,
				static_cast<int>((row * 29u + 13u) & 0xFFu),
				static_cast<size_t>(layout.source_row_bytes));
	}
	return data;
}

bool write_chunked_zstd_dstex(const char *p_path, int p_width, int p_height, int p_mips,
		int p_salt, int p_logical_width, int p_logical_height, bool p_as_image_texture,
		godot::Image::Format p_format, const godot::PackedByteArray &p_raw) {
	(void)p_salt;
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	return dstex->write_to_file(godot::String(p_path), p_raw, p_width, p_height, p_format,
			p_mips, 3, false, p_as_image_texture, p_logical_width, p_logical_height,
			0, 0, static_cast<int>(godot::DSCompressionFormat::ZSTD)) == godot::OK;
}

bool write_chunked_zstd_layered_dstex(const char *p_path, int p_width, int p_height,
		int p_mips, int p_layers) {
	godot::TypedArray<godot::PackedByteArray> layers;
	for (int layer = 0; layer < p_layers; ++layer) {
		layers.push_back(make_chunked_rgba8_chain(p_width, p_height, p_mips, layer + 1));
	}
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	return dstex->write_layered_to_file(godot::String(p_path), layers, p_width, p_height,
			godot::Image::FORMAT_RGBA8, p_mips, 3, false, false, 0,
			static_cast<int>(godot::DSCompressionFormat::ZSTD)) == godot::OK;
}

bool read_chunked_header(const char *p_path, godot::Dictionary &r_header) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	r_header = dstex->read_header(godot::String(p_path));
	return !r_header.is_empty();
}

int64_t total_chunk_requests(const godot::PackedInt32Array &p_counts) {
	int64_t total = 0;
	for (int i = 0; i < p_counts.size(); ++i) {
		total += p_counts[i] > 1 ? static_cast<int64_t>(p_counts[i]) : 1;
	}
	return total;
}

bool image_texture_matches_bytes(const godot::Ref<godot::Texture2D> &p_texture,
		const godot::PackedByteArray &p_expected, int p_width, int p_height,
		bool p_expect_mipmaps, std::string &r_detail) {
	godot::Ref<godot::ImageTexture> img_tex = p_texture;
	if (img_tex.is_null()) {
		r_detail = "result is not an ImageTexture";
		return false;
	}
	godot::Ref<godot::Image> image = img_tex->get_image();
	if (image.is_null() || image->is_empty()) {
		r_detail = "ImageTexture has no image";
		return false;
	}
	if (image->get_width() != p_width || image->get_height() != p_height) {
		r_detail = "dimensions " + std::to_string(image->get_width()) + "x" +
				std::to_string(image->get_height());
		return false;
	}
	if (image->has_mipmaps() != p_expect_mipmaps) {
		r_detail = std::string("has_mipmaps=") + (image->has_mipmaps() ? "true" : "false");
		return false;
	}
	const godot::PackedByteArray decoded = image->get_data();
	if (decoded.size() != p_expected.size()) {
		r_detail = "data size " + std::to_string(decoded.size()) + " vs expected " +
				std::to_string(p_expected.size());
		return false;
	}
	if (memcmp(decoded.ptr(), p_expected.ptr(), static_cast<size_t>(p_expected.size())) != 0) {
		int64_t first = -1;
		for (int64_t i = 0; i < decoded.size(); ++i) {
			if (decoded[i] != p_expected[i]) {
				first = i;
				break;
			}
		}
		r_detail = "first differing byte at " + std::to_string(first);
		return false;
	}
	return true;
}

bool flip_file_byte(const char *p_path, uint64_t p_offset) {
	godot::Ref<godot::FileAccess> reader = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::READ);
	if (reader.is_null() || !reader->is_open()) {
		return false;
	}
	const int64_t file_len = reader->get_length();
	if (p_offset >= static_cast<uint64_t>(file_len)) {
		return false;
	}
	godot::PackedByteArray bytes = reader->get_buffer(file_len);
	reader->close();
	if (bytes.size() != file_len) {
		return false;
	}
	bytes.ptrw()[p_offset] = static_cast<uint8_t>(bytes[p_offset] ^ 0xFF);
	godot::Ref<godot::FileAccess> writer = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::WRITE);
	if (writer.is_null() || !writer->is_open()) {
		return false;
	}
	writer->store_buffer(bytes);
	writer->flush();
	writer->seek_end(0);
	const bool ok = writer->get_error() == godot::OK &&
			writer->get_position() == static_cast<uint64_t>(bytes.size());
	writer->close();
	return ok;
}

bool truncate_file_to(const char *p_path, int64_t p_new_size) {
	godot::Ref<godot::FileAccess> reader = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::READ);
	if (reader.is_null() || !reader->is_open()) {
		return false;
	}
	const int64_t file_len = reader->get_length();
	if (p_new_size <= 0 || p_new_size >= file_len) {
		reader->close();
		return false;
	}
	godot::PackedByteArray bytes = reader->get_buffer(p_new_size);
	reader->close();
	if (bytes.size() != p_new_size) {
		return false;
	}
	godot::Ref<godot::FileAccess> writer = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::WRITE);
	if (writer.is_null() || !writer->is_open()) {
		return false;
	}
	writer->store_buffer(bytes);
	writer->flush();
	writer->seek_end(0);
	const bool ok = writer->get_error() == godot::OK &&
			writer->get_position() == static_cast<uint64_t>(bytes.size());
	writer->close();
	return ok;
}

} // namespace

GDEX_TEST_T(loader, chunked_zstd_cpu_request_path_mixed_mips, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked Zstd request-path test requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (ds->is_d3d12_backend()) {
		GDEX_SKIP("Chunked FallbackBackend request path requires a non-D3D12 backend.");
	}
	const char *path = "user://gdextest_loader_chunked_zstd_mixed.dstex";
	ctx.add_teardown([path]() { remove_user_file(path); });
	const int kWidth = 256;
	const int kHeight = 512;
	const int kMips = 10;
	const godot::PackedByteArray source = make_chunked_rgba8_chain(kWidth, kHeight, kMips, 3);
	if (!write_chunked_zstd_dstex(path, kWidth, kHeight, kMips, 3, 0, 0, false,
				godot::Image::FORMAT_RGBA8, source)) {
		GDEX_ABORT_TEST("Chunked Zstd DSTex fixture write failed");
	}

	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(path, header));
	GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	GDEX_ASSERT_EQ(static_cast<int64_t>(counts.size()), static_cast<int64_t>(kMips));
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[0]), static_cast<int64_t>(2));
	for (int i = 1; i < counts.size(); ++i) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(counts[i]), static_cast<int64_t>(1));
	}
	const int64_t expected_requests = total_chunk_requests(counts);

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> texture(result);
	GDEX_ASSERT_TRUE(texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	std::string detail;
	if (!image_texture_matches_bytes(texture, source, kWidth, kHeight, true, detail)) {
		GDEX_FAIL("Chunked Zstd mixed-mip image mismatch: " + detail);
	}
#endif
}

GDEX_TEST_T(loader, chunked_zstd_cpu_request_path_npot_padded, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked Zstd request-path test requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (ds->is_d3d12_backend()) {
		GDEX_SKIP("Chunked FallbackBackend request path requires a non-D3D12 backend.");
	}
	const char *path = "user://gdextest_loader_chunked_zstd_npot.dstex";
	ctx.add_teardown([path]() { remove_user_file(path); });
	const int kWidth = 100;
	const int kHeight = 1400;
	const int kLogicalWidth = 100;
	const int kLogicalHeight = 1398;
	const godot::PackedByteArray source = make_chunked_rgba8_chain(kWidth, kHeight, 1, 5);
	if (!write_chunked_zstd_dstex(path, kWidth, kHeight, 1, 5, kLogicalWidth, kLogicalHeight,
				false, godot::Image::FORMAT_RGBA8, source)) {
		GDEX_ABORT_TEST("Chunked Zstd NPOT DSTex fixture write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(path, header));
	GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	GDEX_ASSERT_EQ(static_cast<int64_t>(counts.size()), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[0]), static_cast<int64_t>(3));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> texture(result);
	GDEX_ASSERT_TRUE(texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(3));
	godot::Ref<godot::ImageTexture> img_tex = texture;
	GDEX_ASSERT_TRUE(img_tex.is_valid());
	GDEX_EXPECT_EQ(img_tex->get_width(), kLogicalWidth);
	GDEX_EXPECT_EQ(img_tex->get_height(), kLogicalHeight);
	std::string detail;
	if (!image_texture_matches_bytes(texture, source, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd NPOT image mismatch: " + detail);
	}
#endif
}

GDEX_TEST_T(loader, chunked_zstd_cpu_request_path_dxt1_row_padding, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked Zstd request-path test requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (ds->is_d3d12_backend()) {
		GDEX_SKIP("Chunked FallbackBackend request path requires a non-D3D12 backend.");
	}
	const char *path = "user://gdextest_loader_chunked_zstd_dxt1.dstex";
	ctx.add_teardown([path]() { remove_user_file(path); });
	const int kWidth = 252;
	const int kHeight = 2052;
	const godot::PackedByteArray source = make_chunked_dxt1_payload(kWidth, kHeight);
	if (source.is_empty() || !write_chunked_zstd_dstex(path, kWidth, kHeight, 1, 0, 0, 0,
				false, godot::Image::FORMAT_DXT1, source)) {
		GDEX_ABORT_TEST("Chunked Zstd DXT1 DSTex fixture write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(path, header));
	GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	GDEX_ASSERT_EQ(static_cast<int64_t>(counts.size()), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[0]), static_cast<int64_t>(2));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> texture(result);
	GDEX_ASSERT_TRUE(texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(2));
	std::string detail;
	if (!image_texture_matches_bytes(texture, source, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd DXT1 image mismatch: " + detail);
	}
#endif
}

GDEX_TEST_T(loader, chunked_zstd_cpu_partial_chain_base_fallback, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked Zstd request-path test requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (ds->is_d3d12_backend()) {
		GDEX_SKIP("Chunked FallbackBackend request path requires a non-D3D12 backend.");
	}
	const char *path = "user://gdextest_loader_chunked_zstd_partial.dstex";
	ctx.add_teardown([path]() { remove_user_file(path); });
	const int kWidth = 256;
	const int kHeight = 512;
	const godot::PackedByteArray source = make_chunked_rgba8_chain(kWidth, kHeight, 2, 7);
	if (!write_chunked_zstd_dstex(path, kWidth, kHeight, 2, 7, 0, 0, false,
				godot::Image::FORMAT_RGBA8, source)) {
		GDEX_ABORT_TEST("Chunked Zstd partial-chain DSTex fixture write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(path, header));
	GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	GDEX_ASSERT_EQ(static_cast<int64_t>(counts.size()), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[0]), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[1]), static_cast<int64_t>(1));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> texture(result);
	GDEX_ASSERT_TRUE(texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(),
			total_chunk_requests(counts));
	const int64_t base_size = static_cast<int64_t>(kWidth) * static_cast<int64_t>(kHeight) * 4;
	GDEX_ASSERT_TRUE(source.size() > base_size);
	godot::PackedByteArray expected;
	expected.resize(base_size);
	memcpy(expected.ptrw(), source.ptr(), static_cast<size_t>(base_size));
	std::string detail;
	if (!image_texture_matches_bytes(texture, expected, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd partial-chain base mip mismatch: " + detail);
	}
#endif
}

GDEX_TEST_T(loader, chunked_zstd_async_and_fallback_gates, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked Zstd request-path test requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (ds->is_d3d12_backend()) {
		GDEX_SKIP("Chunked FallbackBackend request path requires a non-D3D12 backend.");
	}
	const char *path = "user://gdextest_loader_chunked_zstd_gates.dstex";
	ctx.add_teardown([path]() { remove_user_file(path); });
	const int kWidth = 256;
	const int kHeight = 512;
	const godot::PackedByteArray source = make_chunked_rgba8_chain(kWidth, kHeight, 2, 11);
	if (!write_chunked_zstd_dstex(path, kWidth, kHeight, 2, 11, 0, 0, false,
				godot::Image::FORMAT_RGBA8, source)) {
		GDEX_ABORT_TEST("Chunked Zstd gates DSTex fixture write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(path, header));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	const int64_t expected_requests = total_chunk_requests(counts);
	GDEX_EXPECT_EQ(expected_requests, static_cast<int64_t>(3));
	const int64_t base_size = static_cast<int64_t>(kWidth) * static_cast<int64_t>(kHeight) * 4;
	godot::PackedByteArray expected_base;
	expected_base.resize(base_size);
	memcpy(expected_base.ptrw(), source.ptr(), static_cast<size_t>(base_size));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	// Async sub-thread submission path through FallbackBackend.
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant async_result = loader->_load(godot::String(path), godot::String(""), true,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> async_texture(async_result);
	GDEX_ASSERT_TRUE(async_texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	std::string detail;
	if (!image_texture_matches_bytes(async_texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd async image mismatch: " + detail);
	}

	// Mid-batch failure with a valid file: the skipped sync flush leaves staged
	// requests non-terminal; cancellation clears them and FileAccess decodes.
	ds->_debug_skip_next_flush_submission_for_testing();
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant skipped_result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> skipped_texture(skipped_result);
	GDEX_ASSERT_TRUE(skipped_texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	if (!image_texture_matches_bytes(skipped_texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd mid-batch fallback image mismatch: " + detail);
	}

	// Context busy with a pending stream stage: skip DSContext and decode from FileAccess.
	ctx.add_teardown([ds]() { ds->_debug_set_stream_pending_submit_requests_for_testing(0); });
	ds->_debug_set_stream_pending_submit_requests_for_testing(1);
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant busy_result = loader->_load(godot::String(path), godot::String(""), true,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> busy_texture(busy_result);
	GDEX_ASSERT_TRUE(busy_texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	if (!image_texture_matches_bytes(busy_texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd busy-fallback image mismatch: " + detail);
	}
	ds->_debug_set_stream_pending_submit_requests_for_testing(0);

	// Zstd request-path gate disallowed: skip DSContext and decode from FileAccess.
	ctx.add_teardown([ds]() { ds->_debug_set_zstd_request_path_disallowed_for_testing(false); });
	ds->_debug_set_zstd_request_path_disallowed_for_testing(true);
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant gated_result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> gated_texture(gated_result);
	GDEX_ASSERT_TRUE(gated_texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	if (!image_texture_matches_bytes(gated_texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd gate-fallback image mismatch: " + detail);
	}
	ds->_debug_set_zstd_request_path_disallowed_for_testing(false);
#endif
}

GDEX_TEST_T(loader, chunked_zstd_waves_above_single_flush_budget, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked Zstd request-path test requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (ds->is_d3d12_backend()) {
		GDEX_SKIP("Chunked FallbackBackend request path requires a non-D3D12 backend.");
	}
	const char *path = "user://gdextest_loader_chunked_zstd_budget.dstex";
	ctx.add_teardown([path]() { remove_user_file(path); });
	const int kWidth = 193;
	const int kHeight = 16000;
	const int kMips = 1;
	const godot::PackedByteArray source = make_chunked_rgba8_chain(kWidth, kHeight, kMips, 13);
	if (!write_chunked_zstd_dstex(path, kWidth, kHeight, kMips, 13, 0, 0, false,
				godot::Image::FORMAT_RGBA8, source)) {
		GDEX_ABORT_TEST("Chunked Zstd budget DSTex fixture write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(path, header));
	GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	const int64_t expected_requests = total_chunk_requests(counts);
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[0]), static_cast<int64_t>(63));
	GDEX_EXPECT_GT(expected_requests, static_cast<int64_t>(62));

	const uint16_t previous_capacity = ds->get_queue_capacity();
	ctx.add_teardown([ds, previous_capacity]() { ds->set_queue_capacity(previous_capacity); });
	ds->set_queue_capacity(128);
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> texture(result);
	GDEX_ASSERT_TRUE(texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	ds->set_queue_capacity(previous_capacity);
	const int64_t base_size = static_cast<int64_t>(kWidth) * static_cast<int64_t>(kHeight) * 4;
	godot::PackedByteArray expected_base;
	expected_base.resize(base_size);
	memcpy(expected_base.ptrw(), source.ptr(), static_cast<size_t>(base_size));
	std::string detail;
	if (!image_texture_matches_bytes(texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Chunked Zstd wave-split image mismatch: " + detail);
	}
#endif
}

GDEX_TEST_T(loader, chunked_zstd_layered_round_trip, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked layered Zstd test requires the Zstd encoder and DEBUG/DEV seams.");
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
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	ps->set_setting(gate_key, true);
	ctx.add_teardown([ds, ps, gate_key, had_gate, prev_gate]() {
		ds->_debug_set_zstd_support_tier_override_for_testing(-1);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
	});
	const char *path = "user://gdextest_loader_chunked_zstd_layered.dstex";
	ctx.add_teardown([path]() { remove_user_file(path); });
	const int kWidth = 256;
	const int kHeight = 512;
	const int kMips = 10;
	const int kLayers = 2;
	if (!write_chunked_zstd_layered_dstex(path, kWidth, kHeight, kMips, kLayers)) {
		GDEX_ABORT_TEST("Chunked layered Zstd DSTex fixture write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(path, header));
	GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	GDEX_ASSERT_EQ(static_cast<int64_t>(counts.size()), static_cast<int64_t>(kMips * kLayers));
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[0]), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(static_cast<int64_t>(counts[kMips]), static_cast<int64_t>(2));
	const int64_t expected_requests = total_chunk_requests(counts);

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ctx.add_teardown([loader]() { loader->_debug_set_layered_capture_for_testing(false); });
	loader->_debug_set_layered_capture_for_testing(true);
	// Force the CPU layered path so chunked CPU assembly and byte capture run
	// even on GPU-Zstd-capable D3D12 hosts.
	const bool prev_prefer_gpu = ds->get_prefer_gpu();
	ctx.add_teardown([ds, prev_prefer_gpu]() { ds->set_prefer_gpu(prev_prefer_gpu); });
	ds->set_prefer_gpu(false);
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant result = loader->_load(godot::String(path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> layered(result);
	GDEX_ASSERT_TRUE(layered.is_valid());
	GDEX_EXPECT_EQ(layered->get_layers(), kLayers);
	GDEX_EXPECT_EQ(layered->get_width(), kWidth);
	GDEX_EXPECT_EQ(layered->get_height(), kHeight);
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	for (int layer = 0; layer < kLayers; ++layer) {
		const godot::PackedByteArray expected = make_chunked_rgba8_chain(kWidth, kHeight, kMips, layer + 1);
		const godot::PackedByteArray actual = loader->_debug_layered_bytes_for_testing(layer);
		GDEX_ASSERT_EQ(actual.size(), expected.size());
		GDEX_EXPECT_TRUE(memcmp(actual.ptr(), expected.ptr(), static_cast<size_t>(expected.size())) == 0);
	}
#endif
}

GDEX_TEST_T(loader, chunked_zstd_corrupt_or_truncated_fails_cleanly, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Chunked Zstd failure-path test requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (ds->is_d3d12_backend()) {
		GDEX_SKIP("Chunked FallbackBackend request path requires a non-D3D12 backend.");
	}
	const char *corrupt_path = "user://gdextest_loader_chunked_zstd_corrupt.dstex";
	const char *truncated_path = "user://gdextest_loader_chunked_zstd_truncated.dstex";
	ctx.add_teardown([corrupt_path, truncated_path]() {
		remove_user_file(corrupt_path);
		remove_user_file(truncated_path);
	});
	const int kWidth = 256;
	const int kHeight = 512;
	const godot::PackedByteArray source = make_chunked_rgba8_chain(kWidth, kHeight, 2, 17);
	if (!write_chunked_zstd_dstex(corrupt_path, kWidth, kHeight, 2, 17, 0, 0, false,
				godot::Image::FORMAT_RGBA8, source) ||
			!write_chunked_zstd_dstex(truncated_path, kWidth, kHeight, 2, 17, 0, 0, false,
					godot::Image::FORMAT_RGBA8, source)) {
		GDEX_ABORT_TEST("Chunked Zstd failure DSTex fixtures write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(corrupt_path, header));
	const godot::PackedInt64Array chunk_offsets = (godot::PackedInt64Array)header["chunk_offsets"];
	GDEX_ASSERT_TRUE(chunk_offsets.size() > 0);
	GDEX_ASSERT_TRUE(flip_file_byte(corrupt_path, static_cast<uint64_t>(chunk_offsets[0])));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	// Corrupt compressed bytes: all chunk requests stage and fail mid-batch; the
	// per-mip FileAccess retry also fails, with no staged request left behind.
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant corrupt_result = loader->_load(godot::String(corrupt_path), godot::String(""), true,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> corrupt_texture(corrupt_result);
	GDEX_EXPECT_TRUE(corrupt_texture.is_null());
	GDEX_EXPECT_GT(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);

	// Truncated file: header validation rejects it before any request is staged.
	godot::Ref<godot::FileAccess> probe = godot::FileAccess::open(godot::String(truncated_path), godot::FileAccess::READ);
	GDEX_ASSERT_TRUE(probe.is_valid());
	const int64_t full_len = probe->get_length();
	probe->close();
	GDEX_ASSERT_TRUE(truncate_file_to(truncated_path, full_len - 32));
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	godot::Variant truncated_result = loader->_load(godot::String(truncated_path), godot::String(""), true,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> truncated_texture(truncated_result);
	GDEX_EXPECT_TRUE(truncated_texture.is_null());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
#endif
}

GDEX_TEST_T(loader, chunked_zstd_win32_cpu_routes_enqueue_memory_requests, TAG_INTEGRATION) {
#if !defined(_WIN32) || !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("Win32 chunked Zstd route test requires Windows, the Zstd encoder, and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (!ds->is_d3d12_backend() || ds->get_active_backend_name() != "Win32DirectStorage") {
		GDEX_SKIP("Win32 CPU-route test requires a live Win32 DirectStorage backend.");
	}
	if (ds->get_zstd_support_tier() < 2) {
		GDEX_SKIP("Win32 CPU-route test requires DirectStorage 1.4 Zstd queue support.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	ps->set_setting(gate_key, true);
	ctx.add_teardown([ds, ps, gate_key, had_gate, prev_gate]() {
		ds->_debug_set_zstd_support_tier_override_for_testing(-1);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
	});
	const char *normal_path = "user://gdextest_loader_chunked_zstd_win32_normal.dstex";
	const char *image_path = "user://gdextest_loader_chunked_zstd_win32_image.dstex";
	ctx.add_teardown([normal_path, image_path]() {
		remove_user_file(normal_path);
		remove_user_file(image_path);
	});
	const int kWidth = 256;
	const int kHeight = 512;
	const godot::PackedByteArray source = make_chunked_rgba8_chain(kWidth, kHeight, 2, 19);
	if (!write_chunked_zstd_dstex(normal_path, kWidth, kHeight, 2, 19, 0, 0, false,
				godot::Image::FORMAT_RGBA8, source) ||
			!write_chunked_zstd_dstex(image_path, kWidth, kHeight, 2, 19, 0, 0, true,
					godot::Image::FORMAT_RGBA8, source)) {
		GDEX_ABORT_TEST("Win32 chunked Zstd DSTex fixtures write failed");
	}
	godot::Dictionary header;
	GDEX_ASSERT_TRUE(read_chunked_header(normal_path, header));
	const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
	const int64_t expected_requests = total_chunk_requests(counts);
	GDEX_EXPECT_EQ(expected_requests, static_cast<int64_t>(3));
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	const int64_t base_size = static_cast<int64_t>(kWidth) * static_cast<int64_t>(kHeight) * 4;
	godot::PackedByteArray expected_base;
	expected_base.resize(base_size);
	memcpy(expected_base.ptrw(), source.ptr(), static_cast<size_t>(base_size));
	std::string detail;

	// as_image_texture opt-in forces the CPU path and submits memory requests.
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant image_result = loader->_load(godot::String(image_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> image_texture(image_result);
	GDEX_ASSERT_TRUE(image_texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	if (!image_texture_matches_bytes(image_texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Win32 chunked Zstd as_image_texture mismatch: " + detail);
	}

	// prefer_gpu=false keeps the CPU destination path and submits memory requests.
	const bool previous_prefer_gpu = ds->get_prefer_gpu();
	ds->set_prefer_gpu(false);
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant prefer_cpu_result = loader->_load(godot::String(normal_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	ds->set_prefer_gpu(previous_prefer_gpu);
	godot::Ref<godot::Texture2D> prefer_cpu_texture(prefer_cpu_result);
	GDEX_ASSERT_TRUE(prefer_cpu_texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	if (!image_texture_matches_bytes(prefer_cpu_texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Win32 chunked Zstd prefer_gpu=false mismatch: " + detail);
	}

	// Worker-thread CPU load submits and waits on memory requests too.
	godot::Variant worker_result;
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	std::thread worker([&loader, &worker_result, normal_path]() {
		worker_result = loader->_load(godot::String(normal_path), godot::String(""), false,
				godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	});
	worker.join();
	godot::Ref<godot::Texture2D> worker_texture(worker_result);
	GDEX_ASSERT_TRUE(worker_texture.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_requests);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	if (!image_texture_matches_bytes(worker_texture, expected_base, kWidth, kHeight, false, detail)) {
		GDEX_FAIL("Win32 chunked Zstd worker-thread mismatch: " + detail);
	}
#endif
}
