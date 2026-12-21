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

godot::Dictionary make_discrete_adapter(int64_t p_dedicated_mb) {
	godot::Dictionary adapter;
	adapter["available"] = true;
	adapter["is_uma"] = false;
	adapter["integrated_gpu_guess"] = false;
	adapter["dedicated_vram_mb"] = p_dedicated_mb;
	return adapter;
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

GDEX_TEST(cache_vram_budget, auto_tune_setting_registered_default_true) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	GDEX_ASSERT_TRUE(ps->has_setting("dsgd_extension/auto_tune_texture_cache_vram_budget"));
	GDEX_EXPECT_EQ(static_cast<bool>(ps->get_setting("dsgd_extension/auto_tune_texture_cache_vram_budget")), true);
}

GDEX_TEST(cache_vram_budget, auto_tune_vram_budget_precedence_matrix) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	auto save_setting = [&](const char *key) {
		bool had = ps->has_setting(key);
		godot::Variant prev = had ? ps->get_setting(key) : godot::Variant();
		ctx.add_teardown([ps, key, had, prev]() {
			if (had) {
				ps->set_setting(key, prev);
			} else {
				ps->clear(key);
			}
		});
	};
	save_setting("dsgd_extension/auto_tune_for_integrated_gpu");
	save_setting("dsgd_extension/auto_tune_for_low_vram_gpu");
	save_setting("dsgd_extension/texture_cache_max_entries");
	save_setting("dsgd_extension/texture_cache_max_vram_mb");
	save_setting("dsgd_extension/auto_tune_texture_cache_vram_budget");

	auto make_cache = [&](int64_t p_configured_vram_mb, bool p_auto_vram_budget) {
		// Suppress the constructor's live-adapter VRAM guard so the synthetic
		// adapter cases start from the configured state on any GPU.
		ps->set_setting("dsgd_extension/texture_cache_max_entries", 512);
		ps->set_setting("dsgd_extension/auto_tune_for_integrated_gpu", false);
		ps->set_setting("dsgd_extension/auto_tune_for_low_vram_gpu", false);
		ps->set_setting("dsgd_extension/texture_cache_max_vram_mb", p_configured_vram_mb);
		ps->set_setting("dsgd_extension/auto_tune_texture_cache_vram_budget", p_auto_vram_budget);
		godot::DSTextureCache *c = memnew(godot::DSTextureCache);
		GDEX_ASSERT_TRUE(c != nullptr);
		ctx.add_teardown([c]() {
			c->clear();
			memdelete(c);
		});
		return c;
	};
	auto apply_guard = [&](godot::DSTextureCache *p_cache, bool p_auto_low_vram, bool p_auto_vram_budget, int64_t p_dedicated_mb = 4004) {
		ps->set_setting("dsgd_extension/auto_tune_for_integrated_gpu", false);
		ps->set_setting("dsgd_extension/auto_tune_for_low_vram_gpu", p_auto_low_vram);
		ps->set_setting("dsgd_extension/auto_tune_texture_cache_vram_budget", p_auto_vram_budget);
		p_cache->apply_vram_budget_guard(make_discrete_adapter(p_dedicated_mb));
	};

	// Default: auto_low_vram=true, auto_vram_budget=true, mb=0 -> auto 1280 MiB.
	{
		godot::DSTextureCache *c = make_cache(0, true);
		apply_guard(c, true, true);
		GDEX_EXPECT_EQ(c->get_max_entries(), 512);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1280));
	}
	// Opt-out: auto_vram_budget=false, mb=0 -> disabled.
	{
		godot::DSTextureCache *c = make_cache(0, false);
		apply_guard(c, true, false);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(0));
	}
	// Low-VRAM auto-tune disabled: no budget even when auto_vram_budget=true.
	{
		godot::DSTextureCache *c = make_cache(0, true);
		apply_guard(c, false, true);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(0));
	}
	// Explicit ProjectSettings value set before construction wins with either toggle value.
	for (int i = 0; i < 2; ++i) {
		const bool auto_vram = i == 0;
		godot::DSTextureCache *c = make_cache(1536, auto_vram);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1536));
		apply_guard(c, true, auto_vram);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1536));
	}
	// Runtime set_max_vram_mb(0) before the guard wins over later auto-tune.
	{
		godot::DSTextureCache *c = make_cache(0, true);
		c->set_max_vram_mb(0);
		apply_guard(c, true, true);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(0));
	}
	// Runtime set_max_vram_mb(640) before the guard wins.
	{
		godot::DSTextureCache *c = make_cache(0, true);
		c->set_max_vram_mb(640);
		apply_guard(c, true, true);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(640));
	}
	// Second guard call is idempotent; turning the toggle off afterward does not clear a latched budget.
	{
		godot::DSTextureCache *c = make_cache(0, true);
		apply_guard(c, true, true);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1280));
		c->apply_vram_budget_guard(make_discrete_adapter(4004));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1280));
		apply_guard(c, true, false);
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1280));
	}
}

GDEX_TEST(cache_vram_budget, high_entry_count_mixed_sizes_and_prewarm_retention) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(512);
	cache->set_max_vram_mb(1280);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	const int64_t large_bytes = 16 * kMib;
	const int64_t small_bytes = 2 * kMib;

	// Ordinary unheld mixed-size entries evict back to the byte budget.
	for (int i = 0; i < 280; ++i) {
		const int64_t footprint = (i % 3 == 0) ? large_bytes : small_bytes;
		const godot::String path = "res://mixed_ordinary_" + godot::String::num_int64(i) + ".png";
		GDEX_EXPECT_EQ(cache->store(path, make_test_texture(0.1f),
				godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false,
				static_cast<uint64_t>(footprint)), true);
	}
	GDEX_EXPECT_LE(cache->get_cached_bytes(), static_cast<int64_t>(1280 * kMib));
	GDEX_EXPECT_LE(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(512));
	GDEX_EXPECT_LT(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(280));
	GDEX_EXPECT_TRUE(cache->get_cached("res://mixed_ordinary_279.png").is_valid());

	// Unconsumed prewarm entries are not evicted by the retention byte cap:
	// 110 x 16 MiB (1760 MiB) exceeds the 1280 MiB target but stays resident
	// with zero prewarm evictions while the batch waits for consumption.
	cache->clear();
	cache->_reset_prewarm_eviction_stats_for_testing();
	const int kPrewarmCount = 110;
	for (int i = 0; i < kPrewarmCount; ++i) {
		const godot::String path = "res://prewarm_wait_" + godot::String::num_int64(i) + ".png";
		GDEX_EXPECT_EQ(cache->store(path, make_test_texture(0.2f),
				godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), true,
				static_cast<uint64_t>(large_bytes)), true);
	}
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(kPrewarmCount * large_bytes));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(kPrewarmCount));
	GDEX_EXPECT_EQ(cache->_get_prewarm_eviction_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_TRUE(cache->has_cached("res://prewarm_wait_0.png"));
	GDEX_EXPECT_TRUE(cache->has_cached("res://prewarm_wait_109.png"));

	// Externally held entries are never evicted by byte-budget pressure.
	cache->clear();
	cache->set_max_vram_mb(1280);
	godot::Ref<godot::Texture2D> held[2];
	for (int i = 0; i < 2; ++i) {
		held[i] = make_test_texture(0.3f + 0.1f * static_cast<float>(i));
		GDEX_EXPECT_EQ(cache->store("res://held_budget_" + godot::String::num_int64(i) + ".png", held[i],
				godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false,
				static_cast<uint64_t>(800 * kMib)), true);
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(1600 * kMib));
	GDEX_EXPECT_GT(cache->get_cached_bytes(), static_cast<int64_t>(1280 * kMib));
}

GDEX_TEST(cache_vram_budget, set_max_vram_mb_protects_unconsumed_prewarm_entries) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(64);
	cache->set_max_vram_mb(0);
	cache->clear();
	cache->_reset_prewarm_eviction_stats_for_testing();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	const int64_t kEntryBytes = 4 * kMib;
	GDEX_ASSERT_TRUE(cache->store("res://pw_budget_ord_0.png", make_test_texture(0.1f),
			godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false,
			static_cast<uint64_t>(kEntryBytes)));
	GDEX_ASSERT_TRUE(cache->store("res://pw_budget_ord_1.png", make_test_texture(0.2f),
			godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), false,
			static_cast<uint64_t>(kEntryBytes)));
	GDEX_ASSERT_TRUE(cache->store("res://pw_budget_pw_0.png", make_test_texture(0.3f),
			godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), true,
			static_cast<uint64_t>(kEntryBytes)));
	GDEX_ASSERT_TRUE(cache->store("res://pw_budget_pw_1.png", make_test_texture(0.4f),
			godot::DSTextureCache::CACHE_MODE_REUSE, godot::String(), true,
			static_cast<uint64_t>(kEntryBytes)));

	cache->set_max_vram_mb(4);
	GDEX_EXPECT_FALSE(cache->has_cached("res://pw_budget_ord_0.png"));
	GDEX_EXPECT_FALSE(cache->has_cached("res://pw_budget_ord_1.png"));
	GDEX_EXPECT_TRUE(cache->has_cached("res://pw_budget_pw_0.png"));
	GDEX_EXPECT_TRUE(cache->has_cached("res://pw_budget_pw_1.png"));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(8 * kMib));
	GDEX_EXPECT_EQ(cache->_get_prewarm_eviction_count_for_testing(), static_cast<int64_t>(0));

	// Consuming prewarm entries clears prewarm_origin, making them eligible for
	// ordinary byte-cap eviction on the next budget update.
	GDEX_ASSERT_TRUE(cache->get_cached("res://pw_budget_pw_0.png", godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_ASSERT_TRUE(cache->get_cached("res://pw_budget_pw_1.png", godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	cache->set_max_vram_mb(4);
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(4 * kMib));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(1));
}
