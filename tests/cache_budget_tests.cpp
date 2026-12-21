// Finding 2.2: the texture cache default must be large enough to hold a whole
// scene prewarm, and evicting a prewarmed entry before its batch finishes must
// be observable instead of silently causing a synchronous reload later.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "integration/ds_texture_cache.h"
#include "core/ds_context.h"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/variant/color.hpp>

#include <climits>

namespace {

godot::Ref<godot::Texture2D> make_test_texture(float p_red) {
	godot::Ref<godot::Image> img = godot::Image::create_empty(4, 4, false, godot::Image::FORMAT_RGBA8);
	img->fill(godot::Color(p_red, 0.2f, 0.4f, 1.0f));
	return godot::ImageTexture::create_from_image(img);
}

} // namespace

GDEX_TEST(cache_budget, registered_default_is_512) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps == nullptr || !ps->has_setting("dsgd_extension/texture_cache_max_entries")) {
		GDEX_SKIP("texture_cache_max_entries setting not registered.");
	}
	const godot::Variant value = ps->get_setting("dsgd_extension/texture_cache_max_entries");
	GDEX_EXPECT_EQ(static_cast<int64_t>(value), static_cast<int64_t>(512));
}

// An extreme max_entries must not wrap the prewarm hard cap (signed overflow UB).
GDEX_TEST(cache_budget, extreme_max_entries_hard_cap_does_not_overflow) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	cache->set_max_entries(128);
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_hard_cap_for_testing()), static_cast<int64_t>(160));

	cache->set_max_entries(INT_MAX);
	const int64_t extreme_cap = static_cast<int64_t>(cache->_get_prewarm_hard_cap_for_testing());
	GDEX_EXPECT_EQ(extreme_cap, static_cast<int64_t>(INT_MAX));
}

// The hard-cap diagnostic needs its own gate: the soft loop always fires first.
GDEX_TEST(cache_budget, hard_cap_warning_is_reachable_when_all_entries_are_held) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2); // hard cap = 3
	cache->_reset_prewarm_eviction_stats_for_testing();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	// External Refs make every entry ineligible for eviction.
	godot::Ref<godot::Texture2D> held[4];
	for (int i = 0; i < 4; ++i) {
		held[i] = make_test_texture(0.1f * static_cast<float>(i + 1));
		GDEX_ASSERT_TRUE(cache->store("res://cache_hard_cap_" + godot::String::num_int64(i),
				held[i], godot::DSTextureCache::CACHE_MODE_REUSE, "", true));
	}
	GDEX_EXPECT_TRUE(cache->_get_prewarm_hard_cap_warning_for_testing());
}

GDEX_TEST(cache_budget, prewarm_origin_eviction_is_counted_and_warned_once) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2);
	cache->_reset_prewarm_eviction_stats_for_testing();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	// A prewarm-origin entry evicted by ordinary pressure must be counted.
	// Prewarm stores now protect their own batch, so the evicting store is a
	// normal one (see prewarm_batch_does_not_evict_its_own_entries below).
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_a", make_test_texture(0.1f), godot::DSTextureCache::CACHE_MODE_REUSE, "", true));
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_b", make_test_texture(0.2f), godot::DSTextureCache::CACHE_MODE_REUSE, "", true));
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_c", make_test_texture(0.3f), godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()), static_cast<int64_t>(1));

	// Ordinary (non-prewarm) eviction must not inflate the diagnostic counter.
	cache->clear();
	cache->_reset_prewarm_eviction_stats_for_testing();
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_d", make_test_texture(0.4f), godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_e", make_test_texture(0.5f), godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_f", make_test_texture(0.6f), godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()), static_cast<int64_t>(0));
}

// Audit gap 5: a prewarmed entry consumed via get_cached() is no longer "waiting
// for its batch"; a later LRU eviction is ordinary turnover and must not warn.
GDEX_TEST(cache_budget, consumed_prewarm_entry_evicts_without_warning) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2);
	cache->_reset_prewarm_eviction_stats_for_testing();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	GDEX_ASSERT_TRUE(cache->store("res://cache_consumed_a", make_test_texture(0.1f), godot::DSTextureCache::CACHE_MODE_REUSE, "", true));
	// Consuming the entry clears its prewarm origin.
	GDEX_ASSERT_TRUE(cache->get_cached("res://cache_consumed_a").is_valid());
	// Two more stores push the consumed entry out of the 2-entry cache.
	GDEX_ASSERT_TRUE(cache->store("res://cache_consumed_b", make_test_texture(0.2f), godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	GDEX_ASSERT_TRUE(cache->store("res://cache_consumed_c", make_test_texture(0.3f), godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()), static_cast<int64_t>(0));
}

GDEX_TEST(cache_budget, vram_guard_clamps_default_by_adapter_tier) {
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
	save_setting("dsgd_extension/texture_cache_max_entries");
	save_setting("dsgd_extension/auto_tune_for_integrated_gpu");
	save_setting("dsgd_extension/auto_tune_for_low_vram_gpu");
	save_setting("dsgd_extension/texture_cache_max_vram_mb");
	save_setting("dsgd_extension/auto_tune_texture_cache_vram_budget");

	ps->set_setting("dsgd_extension/texture_cache_max_entries", 512);
	ps->set_setting("dsgd_extension/auto_tune_for_integrated_gpu", true);
	ps->set_setting("dsgd_extension/auto_tune_for_low_vram_gpu", true);
	ps->set_setting("dsgd_extension/texture_cache_max_vram_mb", 0);
	ps->set_setting("dsgd_extension/auto_tune_texture_cache_vram_budget", true);

	auto make_cache = [&](bool p_auto_low_vram = true) {
		// Suppress the constructor's live-adapter VRAM guard so the synthetic
		// adapter tests below start from the un-clamped 512 default on any GPU.
		ps->set_setting("dsgd_extension/auto_tune_for_integrated_gpu", false);
		ps->set_setting("dsgd_extension/auto_tune_for_low_vram_gpu", false);
		godot::DSTextureCache *c = memnew(godot::DSTextureCache);
		ps->set_setting("dsgd_extension/auto_tune_for_integrated_gpu", true);
		ps->set_setting("dsgd_extension/auto_tune_for_low_vram_gpu", p_auto_low_vram);
		ctx.add_teardown([c]() {
			c->clear();
			memdelete(c);
		});
		return c;
	};

	// Discrete <3.5 GiB -> clamped to 128, no auto byte budget.
	{
		godot::DSTextureCache *c = make_cache();
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(3583);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(128));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(0));
	}

	// Real 4 GiB DXGI report (~4004 MiB) -> 4-6 GB tier (512 entries + 1280 MiB auto budget).
	{
		godot::DSTextureCache *c = make_cache();
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(4004);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(512));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1280));
	}

	// Discrete 4-6 GiB -> 512 entries + 1280 MiB auto budget.
	{
		godot::DSTextureCache *c = make_cache();
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(6144);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(512));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1280));
	}

	// User-raised ProjectSettings max_entries on 4-6 GiB -> reduction-only 512 cap + auto budget.
	{
		ps->set_setting("dsgd_extension/texture_cache_max_entries", 1024);
		godot::DSTextureCache *c = make_cache();
		ps->set_setting("dsgd_extension/texture_cache_max_entries", 512);
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(4004);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(512));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(1280));
	}

	// Discrete 8 GiB DXGI report (real 8 GiB card ~7900 MiB) -> keeps 512, no auto budget.
	{
		godot::DSTextureCache *c = make_cache();
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(7900);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(512));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(0));
	}

	// Discrete >=8 GiB -> keeps 512, no auto budget.
	{
		godot::DSTextureCache *c = make_cache();
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(8192);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(512));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(0));
	}

	// Integrated/UMA -> clamped to 128, no auto budget.
	{
		godot::DSTextureCache *c = make_cache();
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = true;
		adapter["integrated_gpu_guess"] = true;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(0);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(128));
		GDEX_EXPECT_EQ(c->get_max_vram_mb(), static_cast<int64_t>(0));
	}

	// Explicit user override via set_max_entries() is preserved.
	{
		godot::DSTextureCache *c = make_cache();
		c->set_max_entries(400);
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(2048);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(400));
	}

	// Disabling auto_tune_for_low_vram_gpu keeps 512.
	{
		godot::DSTextureCache *c = make_cache(false);
		godot::Dictionary adapter;
		adapter["available"] = true;
		adapter["is_uma"] = false;
		adapter["integrated_gpu_guess"] = false;
		adapter["dedicated_vram_mb"] = static_cast<int64_t>(2048);
		c->apply_vram_budget_guard(adapter);
		GDEX_EXPECT_EQ(static_cast<int64_t>(c->get_max_entries()), static_cast<int64_t>(512));
	}
}

GDEX_TEST(cache_budget, initialize_ds_applies_vram_guard_on_live_d3d12) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (!ds || !ds->is_d3d12_backend()) {
		GDEX_SKIP("D3D12 backend unavailable (headless or non-D3D12 driver)");
	}

	// Ensure singleton is restored if prev_cache was replaced; DSTextureCache
	// destructor nulls singleton when fresh_cache is deleted, which matches
	// gdextest's existing per-test DSTextureCache lifecycle.
	godot::DSTextureCache *prev_cache = godot::DSTextureCache::get_singleton();
	(void)prev_cache;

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
	save_setting("dsgd_extension/texture_cache_max_vram_mb");
	save_setting("dsgd_extension/auto_tune_texture_cache_vram_budget");
	ps->set_setting("dsgd_extension/texture_cache_max_vram_mb", 0);
	ps->set_setting("dsgd_extension/auto_tune_texture_cache_vram_budget", true);
	godot::DSTextureCache *fresh_cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(fresh_cache != nullptr);
	ctx.add_teardown([ds, fresh_cache]() {
		ds->shutdown_ds();
		fresh_cache->clear();
		memdelete(fresh_cache);
	});

	GDEX_ASSERT_TRUE(ds->initialize_ds());
	const godot::Dictionary adapter = ds->get_gpu_adapter_info();
	GDEX_ASSERT_TRUE(static_cast<bool>(adapter.get("available", false)));

	const bool integrated = static_cast<bool>(adapter.get("is_uma", false)) ||
			static_cast<bool>(adapter.get("integrated_gpu_guess", false));
	const int64_t dedicated_mb = static_cast<int64_t>(adapter.get("dedicated_vram_mb", static_cast<int64_t>(0)));
	int64_t expected_cap = 512;
	if (integrated || (dedicated_mb > 0 && dedicated_mb < 3584)) {
		expected_cap = 128;
	} else if (dedicated_mb >= 3584 && dedicated_mb < 7168) {
		expected_cap = 512;
	}
	GDEX_EXPECT_LE(static_cast<int64_t>(fresh_cache->get_max_entries()), expected_cap);
	if (!integrated && dedicated_mb >= 3584 && dedicated_mb < 7168) {
		GDEX_EXPECT_EQ(fresh_cache->get_max_vram_mb(), static_cast<int64_t>(1280));
	} else {
		GDEX_EXPECT_EQ(fresh_cache->get_max_vram_mb(), static_cast<int64_t>(0));
	}
}

// A prewarm batch must not evict its own unconsumed entries. With a 2-entry
// cap, three prewarm stores stay resident; only a later ordinary store turns
// the now-consumed entries back into normal LRU victims.
GDEX_TEST(cache_budget, prewarm_batch_does_not_evict_its_own_entries) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2);
	cache->_reset_prewarm_eviction_stats_for_testing();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	GDEX_ASSERT_TRUE(cache->store("res://cache_guard_a", make_test_texture(0.1f), godot::DSTextureCache::CACHE_MODE_REUSE, "", true));
	GDEX_ASSERT_TRUE(cache->store("res://cache_guard_b", make_test_texture(0.2f), godot::DSTextureCache::CACHE_MODE_REUSE, "", true));
	GDEX_ASSERT_TRUE(cache->store("res://cache_guard_c", make_test_texture(0.3f), godot::DSTextureCache::CACHE_MODE_REUSE, "", true));

	// All three survive the batch despite the 2-entry cap. These lookups also
	// consume them, clearing prewarm_origin for the turnover leg below.
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()), static_cast<int64_t>(0));
	GDEX_ASSERT_TRUE(cache->get_cached("res://cache_guard_a").is_valid());
	GDEX_ASSERT_TRUE(cache->get_cached("res://cache_guard_b").is_valid());
	GDEX_ASSERT_TRUE(cache->get_cached("res://cache_guard_c").is_valid());

	// Ordinary pressure can now evict the consumed entries normally.
	cache->_reset_prewarm_eviction_stats_for_testing();
	GDEX_ASSERT_TRUE(cache->store("res://cache_guard_d", make_test_texture(0.4f), godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()), static_cast<int64_t>(0));
	GDEX_ASSERT_FALSE(cache->get_cached("res://cache_guard_a").is_valid());
	GDEX_ASSERT_FALSE(cache->get_cached("res://cache_guard_b").is_valid());
	GDEX_ASSERT_TRUE(cache->get_cached("res://cache_guard_c").is_valid());
	GDEX_ASSERT_TRUE(cache->get_cached("res://cache_guard_d").is_valid());
}

// Six prewarm stores with no consumer must not grow the cache past the bounded
// hard cap. The unfixed tree reached 6 here with zero prewarm evictions; the
// control leg below stays at 2 on both sides of the fix.
GDEX_TEST(cache_budget, prewarm_overshoot_is_bounded) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(2);
	cache->_reset_prewarm_eviction_stats_for_testing();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	// Control leg: six ordinary stores of identical texture shape stay at the cap.
	for (int i = 0; i < 6; ++i) {
		const godot::String path = "res://cache_bounded_ctrl_" + godot::String::num_int64(i);
		GDEX_ASSERT_TRUE(cache->store(path, make_test_texture(0.1f + 0.05f * i),
				godot::DSTextureCache::CACHE_MODE_REUSE, "", false));
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(2)); // A1

	cache->clear();
	cache->_reset_prewarm_eviction_stats_for_testing();

	// Defect leg: six prewarm stores, no consumer clears prewarm_origin.
	for (int i = 0; i < 6; ++i) {
		const godot::String path = "res://cache_bounded_pw_" + godot::String::num_int64(i);
		GDEX_ASSERT_TRUE(cache->store(path, make_test_texture(0.1f + 0.05f * i),
				godot::DSTextureCache::CACHE_MODE_REUSE, "", true));
	}

	// The cap-2 hard ceiling is 3 (cap + max(1, cap/4)); pin it so a later
	// tuning change cannot silently move the bound this case asserts.
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_hard_cap_for_testing()), static_cast<int64_t>(3)); // A2a
	GDEX_EXPECT_LE(static_cast<int64_t>(cache->get_cached_count()),
			static_cast<int64_t>(cache->_get_prewarm_hard_cap_for_testing()));                                 // A2b
	GDEX_EXPECT_GE(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()),
			static_cast<int64_t>(1));                                                        // A3
	GDEX_EXPECT_TRUE(cache->get_cached("res://cache_bounded_pw_5").is_valid());                // A4
}

// Prewarm admission budget counts only the entries a prewarm batch must fit
// around: unconsumed prewarm-origin entries and non-evictable entries (held
// outside the cache). Ordinary evictable entries are reclaimed by
// store_texture()'s soft pass and must not shrink the batch budget.
GDEX_TEST(cache_budget, prewarm_budget_counts_protected_entries_and_bytes) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(4);
	cache->set_max_vram_mb(2);
	cache->clear();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	const uint64_t mib = 1024ULL * 1024ULL;
	godot::DSTextureCache::PrewarmBudget budget = cache->get_prewarm_budget();
	// Admission uses the soft max_entries cap (4), not prewarm_hard_cap() (5).
	GDEX_EXPECT_EQ(static_cast<int64_t>(budget.max_new_entries), static_cast<int64_t>(4));
	GDEX_EXPECT_EQ(budget.protected_bytes, static_cast<uint64_t>(0));
	GDEX_EXPECT_EQ(budget.byte_cap, static_cast<uint64_t>(2) * mib);

	// Ordinary evictable entry: reclaimable, not charged to the batch budget.
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_ordinary", make_test_texture(0.1f),
			godot::DSTextureCache::CACHE_MODE_REUSE, "", false, mib));
	budget = cache->get_prewarm_budget();
	GDEX_EXPECT_EQ(static_cast<int64_t>(budget.max_new_entries), static_cast<int64_t>(4));
	GDEX_EXPECT_EQ(budget.protected_bytes, static_cast<uint64_t>(0));

	// Unconsumed prewarm-origin entry: protected until consumed.
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_prewarm", make_test_texture(0.2f),
			godot::DSTextureCache::CACHE_MODE_REUSE, "", true, mib / 2));
	budget = cache->get_prewarm_budget();
	GDEX_EXPECT_EQ(static_cast<int64_t>(budget.max_new_entries), static_cast<int64_t>(3));
	GDEX_EXPECT_EQ(budget.protected_bytes, mib / 2);

	// Externally held ordinary entry: non-evictable, counts once.
	godot::Ref<godot::Texture2D> held = make_test_texture(0.3f);
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_held", held,
			godot::DSTextureCache::CACHE_MODE_REUSE, "", false, mib / 4));
	budget = cache->get_prewarm_budget();
	GDEX_EXPECT_EQ(static_cast<int64_t>(budget.max_new_entries), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(budget.protected_bytes, mib / 2 + mib / 4);

	// Held prewarm entry carries both flags but is still one slot and one byte charge.
	godot::Ref<godot::Texture2D> held_prewarm = make_test_texture(0.4f);
	GDEX_ASSERT_TRUE(cache->store("res://cache_budget_held_prewarm", held_prewarm,
			godot::DSTextureCache::CACHE_MODE_REUSE, "", true, mib / 8));
	budget = cache->get_prewarm_budget();
	GDEX_EXPECT_EQ(static_cast<int64_t>(budget.max_new_entries), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(budget.protected_bytes, mib / 2 + mib / 4 + mib / 8);

	// Consuming the unheld prewarm entry clears prewarm_origin and returns it
	// to ordinary reclaimable residency.
	GDEX_ASSERT_TRUE(cache->get_cached("res://cache_budget_prewarm", godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	budget = cache->get_prewarm_budget();
	GDEX_EXPECT_EQ(static_cast<int64_t>(budget.max_new_entries), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(budget.protected_bytes, mib / 4 + mib / 8);

	// Disabling the byte cap zeroes both byte fields while entry slots stay honest.
	cache->set_max_vram_mb(0);
	budget = cache->get_prewarm_budget();
	GDEX_EXPECT_EQ(static_cast<int64_t>(budget.max_new_entries), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(budget.protected_bytes, static_cast<uint64_t>(0));
	GDEX_EXPECT_EQ(budget.byte_cap, static_cast<uint64_t>(0));
}

// Deferred on-demand (non-prewarm) loads that overshoot the soft byte_cap
// within the +25% cushion must not evict unconsumed prewarm-origin entries
// ahead of the loader cursor. Past the bounded hard limit, eviction resumes
// so VRAM stays capped.
GDEX_TEST(cache_budget, deferred_on_demand_loads_do_not_cascade_evict_prewarm_entries) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->set_max_entries(64);
	cache->set_max_vram_mb(10); // soft cap = 10 MiB, hard limit = 12.5 MiB for 1 MiB entries
	cache->clear();
	cache->_reset_prewarm_eviction_stats_for_testing();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	const uint64_t kMib = 1024ULL * 1024ULL;
	const int kPrewarmCount = 10;
	for (int i = 0; i < kPrewarmCount; ++i) {
		const godot::String path = "res://cache_cascade_pw_" + godot::String::num_int64(i);
		GDEX_ASSERT_TRUE(cache->store(path, make_test_texture(0.1f + 0.01f * i),
				godot::DSTextureCache::CACHE_MODE_REUSE, "", true, kMib));
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(kPrewarmCount));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>(kPrewarmCount * kMib));

	// Simulate deferred tail textures loaded on-demand (p_prewarm = false)
	// before the prewarmed entries are consumed. The soft pass evicts ordinary
	// entries first and never touches unconsumed prewarm-origin entries within
	// the +25% cushion: deferred_0 pushes total to 11 MiB; deferred_1 reclaims
	// ordinary deferred_0 and stays at 11 MiB with zero prewarm evictions.
	for (int i = 0; i < 2; ++i) {
		const godot::String path = "res://cache_cascade_deferred_" + godot::String::num_int64(i);
		GDEX_ASSERT_TRUE(cache->store(path, make_test_texture(0.5f + 0.01f * i),
				godot::DSTextureCache::CACHE_MODE_REUSE, "", false, kMib));
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(cache->get_cached_count()), static_cast<int64_t>(kPrewarmCount + 1));
	GDEX_EXPECT_EQ(cache->get_cached_bytes(), static_cast<int64_t>((kPrewarmCount + 1) * kMib));
	GDEX_EXPECT_FALSE(cache->has_cached("res://cache_cascade_deferred_0"));
	GDEX_EXPECT_TRUE(cache->has_cached("res://cache_cascade_deferred_1"));
	// Probe with has_cached() so prewarm_origin stays intact for the hard-cap check below.
	for (int i = 0; i < kPrewarmCount; ++i) {
		const godot::String path = "res://cache_cascade_pw_" + godot::String::num_int64(i);
		GDEX_EXPECT_TRUE(cache->has_cached(path));
	}

	// When protected prewarm entries already overshoot byte_cap (e.g. 12 MiB in
	// a 10 MiB cap), an on-demand insert that crosses hard_limit (12.5 MiB)
	// resumes eviction so VRAM stays bounded.
	cache->clear();
	cache->_reset_prewarm_eviction_stats_for_testing();
	for (int i = 0; i < 12; ++i) {
		const godot::String path = "res://cache_cascade_over_" + godot::String::num_int64(i);
		GDEX_ASSERT_TRUE(cache->store(path, make_test_texture(0.2f + 0.01f * i),
				godot::DSTextureCache::CACHE_MODE_REUSE, "", true, kMib));
	}
	GDEX_ASSERT_TRUE(cache->store("res://cache_cascade_over_trigger", make_test_texture(0.9f),
			godot::DSTextureCache::CACHE_MODE_REUSE, "", false, kMib));
	const int64_t hard_limit = static_cast<int64_t>(10 * kMib + (10 * kMib) / 4);
	GDEX_EXPECT_LE(cache->get_cached_bytes(), hard_limit);
	GDEX_EXPECT_GE(static_cast<int64_t>(cache->_get_prewarm_eviction_count_for_testing()), static_cast<int64_t>(1));
	GDEX_EXPECT_FALSE(cache->has_cached("res://cache_cascade_over_0"));
	GDEX_EXPECT_TRUE(cache->has_cached("res://cache_cascade_over_trigger"));
}
