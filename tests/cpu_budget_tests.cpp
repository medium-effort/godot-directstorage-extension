// The shared CPU budget is resolved once at module init, so the cross-platform
// unit is the pure mapping. These pin the contract used by all three consumers:
// auto (0) follows the processor count with a ceiling, an explicit value caps
// every path, and Godot's worker-pool capacity is always an upper bound.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "compression/gdeflate_parallel.h"
#include "core/ds_cpu_budget.h"

#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>

#include <algorithm>

GDEX_TEST(cpu_budget, auto_follows_processors_with_a_ceiling) {
	// 8 logical CPUs (the common laptop/desktop case) keeps the old budget.
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(0, 8, 8)), static_cast<int64_t>(8));
	// Past 16 logical CPUs auto stops growing: extra fallback workers would
	// mostly contend with the render thread and the engine's own pool.
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(0, 32, 32)), static_cast<int64_t>(16));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(0, 64, 64)), static_cast<int64_t>(16));
	// Degenerate inputs still produce a usable budget.
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(0, 1, 1)), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(0, 0, 0)), static_cast<int64_t>(1));
}

GDEX_TEST(cpu_budget, explicit_value_caps_every_path) {
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(16, 32, 32)), static_cast<int64_t>(16));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(32, 32, 32)), static_cast<int64_t>(32));
	// Above GDeflate's 31 tile workers + caller, clamp down.
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(64, 32, 32)), static_cast<int64_t>(32));
	// A negative setting is the same as 0 (auto), never a negative budget.
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(-5, 16, 16)), static_cast<int64_t>(16));
}

GDEX_TEST(cpu_budget, worker_pool_capacity_is_an_upper_bound) {
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(32, 32, 8)), static_cast<int64_t>(8));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(0, 32, 4)), static_cast<int64_t>(4));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_resolve_max_cpu_threads(16, 16, 1)), static_cast<int64_t>(1));
}

// Runtime setter cases mutate a process-wide budget, so every case restores
// the ProjectSettings-derived value on teardown; poll_budget.* depends on it.
static int cpu_pool_cap() {
	return std::max(1, godot::ds_gdeflate_get_pool_capacity());
}

static int cpu_processor_count() {
	godot::OS *os = godot::OS::get_singleton();
	return os != nullptr ? std::max(1, os->get_processor_count()) : 1;
}

GDEX_TEST(cpu_budget, runtime_setter_clamps_and_returns_effective) {
	(void)ctx;
	ctx.add_teardown([]() { godot::ds_reset_max_cpu_threads_override(); });
	const int cap = cpu_pool_cap();
	const int two = godot::ds_set_max_cpu_threads(2);
	GDEX_EXPECT_EQ(static_cast<int64_t>(two), static_cast<int64_t>(std::min(2, cap)));
	const int huge = godot::ds_set_max_cpu_threads(999);
	GDEX_EXPECT_EQ(static_cast<int64_t>(huge), static_cast<int64_t>(std::min(32, cap)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_get_max_cpu_threads()), static_cast<int64_t>(huge));
}

GDEX_TEST(cpu_budget, runtime_setter_zero_restores_auto) {
	(void)ctx;
	ctx.add_teardown([]() { godot::ds_reset_max_cpu_threads_override(); });
	const int expected = godot::ds_resolve_max_cpu_threads(0, cpu_processor_count(), cpu_pool_cap());
	(void)godot::ds_set_max_cpu_threads(4);
	const int got = godot::ds_set_max_cpu_threads(0);
	GDEX_EXPECT_EQ(static_cast<int64_t>(got), static_cast<int64_t>(expected));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_get_max_cpu_threads()), static_cast<int64_t>(expected));
}

GDEX_TEST(cpu_budget, raw_setting_reflects_override_until_reset) {
	(void)ctx;
	ctx.add_teardown([]() { godot::ds_reset_max_cpu_threads_override(); });
	godot::ds_reset_max_cpu_threads_override();
	const int64_t project_value = godot::ds_get_max_cpu_threads_setting();
	(void)godot::ds_set_max_cpu_threads(5);
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_get_max_cpu_threads_setting()), static_cast<int64_t>(5));
	godot::ds_reset_max_cpu_threads_override();
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_get_max_cpu_threads_setting()), project_value);
}

GDEX_TEST(cpu_budget, reset_restores_project_setting_budget) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String key("dsgd_extension/max_cpu_threads");
	const bool had = ps->has_setting(key);
	const godot::Variant prev = had ? ps->get_setting(key) : godot::Variant();
	ctx.add_teardown([ps, key, had, prev]() {
		if (had) {
			ps->set_setting(key, prev);
		} else {
			ps->clear(key);
		}
		godot::ds_reset_max_cpu_threads_override();
	});

	ps->set_setting(key, godot::Variant(int64_t(3)));
	godot::ds_reset_max_cpu_threads_override();
	const int expected = godot::ds_resolve_max_cpu_threads(3, cpu_processor_count(), cpu_pool_cap());
	(void)godot::ds_set_max_cpu_threads(7);
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_get_max_cpu_threads_setting()), static_cast<int64_t>(7));
	godot::ds_reset_max_cpu_threads_override();
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_get_max_cpu_threads_setting()), static_cast<int64_t>(3));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::ds_get_max_cpu_threads()), static_cast<int64_t>(expected));
}
