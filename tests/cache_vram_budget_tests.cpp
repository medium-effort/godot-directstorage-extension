// Byte/VRAM budget coverage for DSTextureCache.
//
// The TPS demo used for integration testing generates 48 textures at 2048x2048
// (DemoAssetGenerator.TEX_COUNT / TEX_SIZE in the allowlisted tps-demo project).
// The tests below simulate those footprints with explicit byte counts so CI does
// not need the gitignored generated assets or hundreds of MiB of Image memory.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "integration/ds_texture_cache.h"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/variant/color.hpp>

namespace {

godot::Ref<godot::Texture2D> make_test_texture(float p_red) {
	godot::Ref<godot::Image> img = godot::Image::create_empty(4, 4, false, godot::Image::FORMAT_RGBA8);
	img->fill(godot::Color(p_red, 0.2f, 0.4f, 1.0f));
	return godot::ImageTexture::create_from_image(img);
}

constexpr int64_t kMib = 1024LL * 1024LL;
constexpr int64_t kTpsTextureBytes = 2048LL * 2048LL * 4LL; // 2048x2048 RGBA8
constexpr int kTpsTextureCount = 48;

} // namespace

GDEX_TEST(cache_vram_budget, registered_setting_defaults_to_zero) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps == nullptr || !ps->has_setting("dsgd_extension/texture_cache_max_vram_mb")) {
		GDEX_SKIP("texture_cache_max_vram_mb setting not registered.");
	}
	const godot::Variant value = ps->get_setting("dsgd_extension/texture_cache_max_vram_mb");
	GDEX_EXPECT_EQ(static_cast<int64_t>(value), static_cast<int64_t>(0));
}

GDEX_TEST(cache_vram_budget, constructor_reads_nonzero_project_setting) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps == nullptr || !ps->has_setting("dsgd_extension/texture_cache_max_vram_mb")) {
		GDEX_SKIP("texture_cache_max_vram_mb setting not registered.");
	}
	const godot::StringName setting("dsgd_extension/texture_cache_max_vram_mb");
	const bool had = ps->has_setting(setting);
	const godot::Variant prev = had ? ps->get_setting(setting) : godot::Variant();
	ctx.add_teardown([ps, setting, had, prev]() {
		if (ps != nullptr) {
			if (had) {
				ps->set_setting(setting, prev);
			} else {
				ps->clear(setting);
			}
		}
	});
	ps->set_setting(setting, static_cast<int64_t>(2)); // 2 MiB

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(16);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	GDEX_EXPECT_EQ(cache->get_max_vram_mb(), static_cast<int64_t>(2));
	for (int i = 0; i < 3; ++i) {
		GDEX_EXPECT_EQ(cache->store("res://setting_" + godot::String::num_int64(i) + ".png",
				make_test_texture(0.1f * static_cast<float>(i + 1)),
				godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false,
				static_cast<uint64_t>(kMib)), true);
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(2 * kMib));
}

GDEX_TEST(cache_vram_budget, store_tracks_explicit_byte_count) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	GDEX_EXPECT_EQ(cache->store("res://a.png", make_test_texture(0.1f), godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 1024ULL), true);
	GDEX_EXPECT_EQ(cache->store("res://b.png", make_test_texture(0.2f), godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 2048ULL), true);
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(3072));
}

GDEX_TEST(cache_vram_budget, byte_cap_evicts_oldest_unheld_entry) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(16);
	cache->set_max_vram_mb(1); // 1 MiB
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	GDEX_EXPECT_EQ(cache->store("res://old.png", make_test_texture(0.1f), godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 600ULL * 1024ULL), true);
	GDEX_EXPECT_EQ(cache->store("res://new.png", make_test_texture(0.2f), godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 600ULL * 1024ULL), true);

	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(600ULL * 1024ULL));
	GDEX_EXPECT_TRUE(cache->get_cached("res://old.png").is_null());
	GDEX_EXPECT_TRUE(cache->get_cached("res://new.png").is_valid());
}

GDEX_TEST(cache_vram_budget, held_entries_keep_temporary_over_budget_residency) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(16);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::Texture2D> held[2];
	for (int i = 0; i < 2; ++i) {
		held[i] = make_test_texture(0.1f * static_cast<float>(i + 1));
		GDEX_EXPECT_EQ(cache->store("res://held_" + godot::String::num_int64(i) + ".png", held[i],
				godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 2ULL * 1024ULL * 1024ULL), true);
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(2));

	// Lowering the budget must not force-free a texture an outside holder draws.
	cache->set_max_vram_mb(1);
	GDEX_EXPECT_EQ(cache->get_max_vram_mb(), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(4ULL * 1024ULL * 1024ULL));
}

GDEX_TEST(cache_vram_budget, clear_and_evict_update_byte_total) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(16);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	GDEX_EXPECT_EQ(cache->store("res://a.png", make_test_texture(0.1f), godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 4096ULL), true);
	GDEX_EXPECT_EQ(cache->store("res://b.png", make_test_texture(0.2f), godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false, 8192ULL), true);
	cache->evict("res://a.png");
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(8192));
	cache->clear();
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(0));
}

GDEX_TEST(cache_vram_budget, tps_demo_sized_footprints_are_bounded) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(64);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	// 48 textures at 2048x2048 RGBA8, matching the TPS demo generator.
	for (int i = 0; i < kTpsTextureCount; ++i) {
		GDEX_EXPECT_EQ(cache->store("res://tps/tex_" + godot::String::num_int64(i) + ".png",
				make_test_texture(0.01f * static_cast<float>(i + 1)),
				godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false,
				static_cast<uint64_t>(kTpsTextureBytes)), true);
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(kTpsTextureCount));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), kTpsTextureBytes * kTpsTextureCount);

	// A 256 MiB budget must evict down to 16 demo textures.
	cache->set_max_vram_mb(256);
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(16));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(16 * kTpsTextureBytes));
	GDEX_EXPECT_LE(cache->get_cached_bytes(), 256 * kMib);
}
