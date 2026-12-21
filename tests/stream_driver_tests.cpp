// Native replacements for the DSRuntime pure-function GUT cases.
//
// These assert the AIMD and backpressure state arithmetic that moved from
// ds_runtime.gd into DSStreamDriver. No backend, disk I/O or render device is
// needed, so they stay TAG_UNIT and run on every platform.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "integration/ds_preloader.h"
#include "integration/ds_stream_driver.h"
#include "integration/ds_texture_cache.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/memory.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

namespace {

const char *const kPacingKeys[10] = {
	"gpu_loading_max_chunks_per_frame",
	"gpu_loading_budget_usec",
	"gpu_bg_max_window_chunks",
	"gpu_bg_budget_usec",
	"gpu_bg_default_chunk_bytes",
	"gpu_pump_stride_mild",
	"gpu_pump_stride_heavy",
	"cpu_bg_max_items",
	"cpu_bg_max_bytes",
	"cpu_bg_max_bytes_per_call",
};

const int64_t kPacingMin[10] = {
	1, 500, 1, 250, 262144, 1, 1, 1, 1048576, 1048576,
};

const int64_t kPacingMax[10] = {
	32, 20000, 16, 10000, 16777216, 16, 32, 128, 134217728, 67108864,
};

int64_t pacing_value(const godot::Dictionary &p_config, const char *p_key) {
	return static_cast<int64_t>(p_config[p_key]);
}

void fill_pacing(godot::Dictionary &r_config, int64_t p_value) {
	for (int i = 0; i < 10; ++i) {
		r_config[kPacingKeys[i]] = p_value;
	}
}

} // namespace

GDEX_TEST_T(stream_driver, effective_label_escalates_on_frame_overshoot, TAG_UNIT) {
	using godot::DSStreamDriver;

	GDEX_EXPECT_TRUE(DSStreamDriver::effective_gpu_slice_label("warm", 8.0, 16.6, 33.3) == "warm");
	GDEX_EXPECT_TRUE(DSStreamDriver::effective_gpu_slice_label("warm", 20.0, 16.6, 33.3) == "mild");
	GDEX_EXPECT_TRUE(DSStreamDriver::effective_gpu_slice_label("warm", 40.0, 16.6, 33.3) == "heavy");
	GDEX_EXPECT_TRUE(DSStreamDriver::effective_gpu_slice_label("mild", 8.0, 16.6, 33.3) == "mild");
	GDEX_EXPECT_TRUE(DSStreamDriver::effective_gpu_slice_label("heavy", 8.0, 16.6, 33.3) == "heavy");
}

GDEX_TEST_T(stream_driver, gpu_pump_cadence_uses_configured_strides, TAG_UNIT) {
	godot::DSStreamDriver driver;
	godot::DSStreamPacingConfig config = driver.get_pacing();
	config.gpu_pump_stride_mild = 3;
	config.gpu_pump_stride_heavy = 8;
	driver.set_pacing(config);

	// Warm frames use stride 1 and pump every frame.
	GDEX_EXPECT_TRUE(driver.should_pump_gpu_now(8.0, 16.6, 33.3));
	GDEX_EXPECT_TRUE(driver.should_pump_gpu_now(8.0, 16.6, 33.3));

	// A 20 ms frame escalates to mild: only the third call pumps.
	GDEX_EXPECT_TRUE(!driver.should_pump_gpu_now(20.0, 16.6, 33.3));
	GDEX_EXPECT_TRUE(!driver.should_pump_gpu_now(20.0, 16.6, 33.3));
	GDEX_EXPECT_TRUE(driver.should_pump_gpu_now(20.0, 16.6, 33.3));
}

GDEX_TEST_T(stream_driver, cpu_aimd_backs_off_on_overshoot, TAG_UNIT) {
	godot::DSStreamDriver driver;
	driver._debug_set_aimd_state_for_testing(0, 16, 16 * 1024 * 1024);

	driver.step_cpu_aimd("heavy", 40.0, 16.6, 33.3, 8, true);
	GDEX_EXPECT_EQ(driver.get_cpu_window_items(), 8);
	GDEX_EXPECT_EQ(driver.get_cpu_window_bytes(), static_cast<int64_t>(8 * 1024 * 1024));

	driver.step_cpu_aimd("mild", 20.0, 16.6, 33.3, 8, false);
	GDEX_EXPECT_EQ(driver.get_cpu_window_items(), 6);
	GDEX_EXPECT_EQ(driver.get_cpu_window_bytes(), static_cast<int64_t>(6 * 1024 * 1024));
}

GDEX_TEST_T(stream_driver, cpu_aimd_floors_hold_on_repeated_backoff, TAG_UNIT) {
	godot::DSStreamDriver driver;
	driver._debug_set_aimd_state_for_testing(0, 1, 1024 * 1024);

	driver.step_cpu_aimd("heavy", 40.0, 16.6, 33.3, 8, true);
	driver.step_cpu_aimd("heavy", 40.0, 16.6, 33.3, 8, true);
	GDEX_EXPECT_EQ(driver.get_cpu_window_items(), 1);
	GDEX_EXPECT_EQ(driver.get_cpu_window_bytes(), static_cast<int64_t>(1024 * 1024));
}

GDEX_TEST_T(stream_driver, cpu_aimd_additive_increase_needs_warm_streak_and_pump, TAG_UNIT) {
	godot::DSStreamDriver driver;
	driver._debug_set_aimd_state_for_testing(2, 8, 8 * 1024 * 1024);

	// Warm streak present but nothing pumped: the window must stay put.
	driver.step_cpu_aimd("warm", 8.0, 16.6, 33.3, 8, false);
	GDEX_EXPECT_EQ(driver.get_cpu_window_items(), 8);

	driver.step_cpu_aimd("warm", 8.0, 16.6, 33.3, 8, true);
	GDEX_EXPECT_EQ(driver.get_cpu_window_items(), 10);
	GDEX_EXPECT_EQ(driver.get_cpu_window_bytes(), static_cast<int64_t>(10 * 1024 * 1024));
}

GDEX_TEST_T(stream_driver, slice_stats_and_shutdown_have_no_tasks, TAG_UNIT) {
	godot::DSStreamDriver driver;
	GDEX_EXPECT_EQ(driver.get_active_task_count(), 0);
	GDEX_EXPECT_TRUE(godot::String(driver.get_slice_stats()["label"]) == "warm");
	driver.shutdown();
	GDEX_EXPECT_EQ(driver.get_active_task_count(), 0);
}

GDEX_TEST_T(stream_driver, initial_state_matches_gdscript_balanced, TAG_UNIT) {
	godot::DSStreamDriver driver;
	GDEX_EXPECT_EQ(driver.get_smooth_streak(), 2);
	GDEX_EXPECT_EQ(driver.get_pacing().cpu_bg_max_items, 32);
	GDEX_EXPECT_EQ(driver.get_pacing().cpu_bg_max_bytes, static_cast<int64_t>(32 * 1024 * 1024));
	driver.reset_stats();
	GDEX_EXPECT_EQ(driver.get_smooth_streak(), 2);
}

static bool probe_wait_for_active_task(int64_t p_timeout_ms) {
	godot::Time *time = godot::Time::get_singleton();
	const uint64_t deadline = time != nullptr ? time->get_ticks_usec() + static_cast<uint64_t>(p_timeout_ms) * 1000ULL : 0;
	while (deadline != 0 && time->get_ticks_usec() < deadline) {
		if (godot::DSStreamDriver::_debug_active_execute_tasks_for_testing() > 0) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return false;
}

// Pre-fix probe: same-shape legal and wedged shutdown legs. The legal leg
// dispatches a normal bounded CPU_POLL and must reap; the wedged leg holds the
// same task kind inside execute_task past the 2 s join deadline and must leak.
GDEX_TEST_T(stream_driver, probe_deadline_leaks_only_wedged_task, TAG_UNIT) {
	(void)ctx;
	using godot::DSStreamDriver;

	DSStreamDriver legal;
	DSStreamDriver::_debug_reset_shutdown_probe_for_testing();
	legal._debug_dispatch_cpu_poll_for_testing(2, 8000);
	legal.shutdown();
	GDEX_EXPECT_FALSE(DSStreamDriver::_debug_last_shutdown_leaked_for_testing());

	DSStreamDriver wedged;
	DSStreamDriver::_debug_reset_shutdown_probe_for_testing();
	wedged._debug_arm_task_gate_for_testing(5000);
	wedged._debug_dispatch_cpu_poll_for_testing(2, 8000);
	GDEX_EXPECT_TRUE(probe_wait_for_active_task(2000));
	wedged.shutdown();
	GDEX_EXPECT_TRUE(DSStreamDriver::_debug_last_shutdown_leaked_for_testing());
	DSStreamDriver::_debug_release_task_gate_for_testing();
}

GDEX_TEST_T(stream_driver, set_stream_background_pacing_updates_live_driver, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	const bool prev_bg = ds->is_stream_background_pacing();
	ds->set_stream_background_pacing(false);
	ds->tick_stream(0.016, false);
	godot::DSStreamDriver *driver = ds->get_stream_driver();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(driver));
	GDEX_EXPECT_FALSE(driver->get_pacing().background_pacing);

	// The setter queues the request; the driver adopts it at the next tick.
	ds->set_stream_background_pacing(true);
	ds->tick_stream(0.016, false);
	GDEX_EXPECT_TRUE(driver->get_pacing().background_pacing);

	ds->set_stream_background_pacing(false);
	ds->tick_stream(0.016, false);
	GDEX_EXPECT_FALSE(driver->get_pacing().background_pacing);

	ds->set_stream_background_pacing(prev_bg);
	ds->tick_stream(0.016, false);
}

GDEX_TEST_T(stream_driver, cpu_loading_burst_ramps_backs_off_and_resets, TAG_UNIT) {
	(void)ctx;
	godot::DSStreamDriver driver;
	int item_cap = 0;
	int64_t byte_cap = 0;

	// Warm frames ramp 16 -> 32 -> 64 -> queued_cpu (unthrottled).
	driver.step_cpu_loading_burst(200, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(item_cap, 16);
	GDEX_EXPECT_EQ(byte_cap, static_cast<int64_t>(16LL * 1024 * 1024));
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 1);

	driver.step_cpu_loading_burst(200, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(item_cap, 32);
	GDEX_EXPECT_EQ(byte_cap, static_cast<int64_t>(32LL * 1024 * 1024));
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 2);

	driver.step_cpu_loading_burst(200, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(item_cap, 64);
	GDEX_EXPECT_EQ(byte_cap, static_cast<int64_t>(64LL * 1024 * 1024));
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 3);

	driver.step_cpu_loading_burst(200, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(item_cap, 200);
	GDEX_EXPECT_EQ(byte_cap, static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 3);

	// Heavy frame resets streak and clamps back to 16 items / 16 MiB.
	driver.step_cpu_loading_burst(200, 0, 40.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(item_cap, 16);
	GDEX_EXPECT_EQ(byte_cap, static_cast<int64_t>(16LL * 1024 * 1024));
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 0);

	// Advance streak, then verify queue drain with in-flight work preserves streak,
	// and full drain resets it.
	driver.step_cpu_loading_burst(10, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(item_cap, 10);
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 1);

	driver.step_cpu_loading_burst(0, 4, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(item_cap, 0);
	GDEX_EXPECT_EQ(byte_cap, static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 1);

	driver.step_cpu_loading_burst(0, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 0);

	// reset_stats() and set_background_pacing() clear the streak as well.
	driver.step_cpu_loading_burst(50, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 1);
	driver.reset_stats();
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 0);

	driver.step_cpu_loading_burst(50, 0, 8.0, 33.3, item_cap, byte_cap);
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 1);
	driver.set_background_pacing(true);
	GDEX_EXPECT_EQ(driver.get_cpu_loading_burst_streak(), 0);
}

GDEX_TEST_T(stream_driver, background_pacing_toggle_never_tears_tick_state, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	const bool prev_bg = ds->is_stream_background_pacing();

	ctx.add_teardown([ds, prev_bg]() {
		ds->set_stream_background_pacing(prev_bg);
		ds->tick_stream(0.016, false);
		godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
	});

	ds->set_stream_background_pacing(false);
	ds->tick_stream(0.016, false);
	ds->set_stream_background_pacing(true);
	ds->tick_stream(0.016, false);
	godot::DSStreamDriver *driver = ds->get_stream_driver();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(driver));
	GDEX_ASSERT_TRUE(driver->get_pacing().background_pacing);
	driver->_debug_set_aimd_state_for_testing(2, 8, 8 * 1024 * 1024);

	bool setter_done = false;
	bool observed_bg = false;
	godot::DSStreamDriver::_debug_arm_tick_gate_for_testing();
	std::thread worker([ds, driver, &setter_done, &observed_bg]() {
		ds->set_stream_background_pacing(false);
		observed_bg = driver->get_pacing().background_pacing;
		setter_done = true;
		godot::DSStreamDriver::_debug_release_tick_gate_for_testing();
	});

	// The main thread is the tick thread here; the worker toggles while this
	// tick is parked at the gate and releases it after sampling the driver.
	ds->tick_stream(0.016, true);
	worker.join();

	GDEX_EXPECT_TRUE(setter_done);
	// Fails at HEAD: the setter writes the driver field inline, so the parked
	// tick sees the new mode while its AIMD state is still from the old mode.
	GDEX_EXPECT_TRUE(observed_bg);
	ds->tick_stream(0.016, false);
	GDEX_EXPECT_FALSE(driver->get_pacing().background_pacing);
	GDEX_EXPECT_EQ(driver->get_gpu_window_chunks(), 1);
	GDEX_EXPECT_EQ(driver->get_cpu_loading_burst_streak(), 0);
}

GDEX_TEST_T(stream_driver, pacing_config_setter_applies_on_next_tick, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	ds->tick_stream(0.016, false);
	godot::DSStreamDriver *driver = ds->get_stream_driver();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(driver));
	const godot::Dictionary prev_config = driver->get_pacing_config();
	ctx.add_teardown([ds, prev_config]() {
		godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
		ds->set_stream_pacing_config(prev_config);
		ds->tick_stream(0.016, false);
		ds->reset_stream_slice_stats();
		ds->tick_stream(0.016, false);
	});

	// Control leg: a normally queued config is adopted on the next tick.
	godot::Dictionary config_a;
	config_a["gpu_loading_max_chunks_per_frame"] = 4;
	config_a["cpu_bg_max_items"] = 16;
	ds->set_stream_pacing_config(config_a);
	ds->tick_stream(0.016, false);
	GDEX_EXPECT_EQ(driver->get_pacing().gpu_loading_max_chunks_per_frame, 4);
	GDEX_EXPECT_EQ(driver->get_pacing().cpu_bg_max_items, 16);
	driver->_debug_set_aimd_state_for_testing(2, 8, 8 * 1024 * 1024);

	godot::Dictionary config_b;
	config_b["gpu_loading_max_chunks_per_frame"] = 12;
	config_b["cpu_bg_max_items"] = 4;
	bool worker_done = false;
	int observed_loading_chunks = -1;
	int observed_cpu_items = -1;
	int observed_window_items = -1;
	godot::DSStreamDriver::_debug_arm_tick_gate_for_testing();
	std::thread worker([&]() {
		ds->set_stream_pacing_config(config_b);
		observed_loading_chunks = driver->get_pacing().gpu_loading_max_chunks_per_frame;
		observed_cpu_items = driver->get_pacing().cpu_bg_max_items;
		observed_window_items = driver->get_cpu_window_items();
		worker_done = true;
		godot::DSStreamDriver::_debug_release_tick_gate_for_testing();
	});
	ds->tick_stream(0.016, true);
	worker.join();

	GDEX_EXPECT_TRUE(worker_done);
	// The parked tick still sees config A, and the setter must not clamp the
	// seeded window while the tick is in flight.
	GDEX_EXPECT_EQ(observed_loading_chunks, 4);
	GDEX_EXPECT_EQ(observed_cpu_items, 16);
	GDEX_EXPECT_EQ(observed_window_items, 8);
	GDEX_EXPECT_EQ(driver->get_pacing().gpu_loading_max_chunks_per_frame, 4);
	GDEX_EXPECT_EQ(driver->get_cpu_window_items(), 8);
	// Next tick adopts config B, including its window clamp.
	ds->tick_stream(0.016, false);
	GDEX_EXPECT_EQ(driver->get_pacing().gpu_loading_max_chunks_per_frame, 12);
	GDEX_EXPECT_EQ(driver->get_pacing().cpu_bg_max_items, 4);
	GDEX_EXPECT_EQ(driver->get_cpu_window_items(), 4);
}

GDEX_TEST_T(stream_driver, slice_debug_and_reset_requests_apply_on_next_tick, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	// Other suites' cache fixtures leave the module singleton null (their
	// teardown memdeletes their per-test cache), and DSStreamDriver::tick()
	// early-returns without a cache. This test asserts tick-path AIMD state, so
	// stage a live cache for the duration; restore teardown runs first (LIFO).
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});
	ds->tick_stream(0.016, false);
	godot::DSStreamDriver *driver = ds->get_stream_driver();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(driver));
	const bool prev_debug = ds->is_stream_slice_debug();
	ctx.add_teardown([ds, prev_debug]() {
		godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
		ds->set_stream_slice_debug(prev_debug);
		ds->tick_stream(0.016, false);
		ds->reset_stream_slice_stats();
		ds->tick_stream(0.016, false);
	});
	ds->set_stream_slice_debug(false);
	ds->tick_stream(0.016, false);
	// Warm the frame-time EMAs so the next ticks take the low-EMA increment
	// branch and the expected smooth_streak values are deterministic.
	for (int i = 0; i < 20; i++) {
		ds->tick_stream(0.0, false);
	}
	driver->_debug_set_aimd_state_for_testing(7, 9, 9 * 1024 * 1024);

	bool worker_done = false;
	bool observed_debug = true;
	int observed_streak = -1;
	godot::DSStreamDriver::_debug_arm_tick_gate_for_testing();
	std::thread worker([&]() {
		ds->set_stream_slice_debug(true);
		ds->reset_stream_slice_stats();
		observed_debug = driver->is_slice_debug();
		observed_streak = driver->get_smooth_streak();
		worker_done = true;
		godot::DSStreamDriver::_debug_release_tick_gate_for_testing();
	});
	ds->tick_stream(0.0, true);
	worker.join();

	GDEX_EXPECT_TRUE(worker_done);
	GDEX_EXPECT_FALSE(observed_debug);
	GDEX_EXPECT_EQ(observed_streak, 7);
	GDEX_EXPECT_FALSE(driver->is_slice_debug());
	// Next tick adopts both requests: debug turns on and the reset restarts
	// smooth_streak at 2 before the low-EMA tick increments it to 3.
	ds->tick_stream(0.0, false);
	GDEX_EXPECT_TRUE(driver->is_slice_debug());
	GDEX_EXPECT_EQ(driver->get_smooth_streak(), 3);
	// Repeated reset requests before one tick coalesce to the same result.
	ds->reset_stream_slice_stats();
	ds->reset_stream_slice_stats();
	ds->tick_stream(0.0, false);
	GDEX_EXPECT_EQ(driver->get_smooth_streak(), 3);
}

GDEX_TEST_T(stream_driver, gpu_window_steps_up_only_after_warm_streak, TAG_UNIT) {
	using godot::DSStreamDriver;
	int streak = 0;
	int window = 1;
	for (int i = 0; i + 1 < DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES; ++i) {
		window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 8192, 4, streak);
	}
	GDEX_EXPECT_EQ(window, 1);
	GDEX_EXPECT_EQ(streak, DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES - 1);

	window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 8192, 4, streak);
	GDEX_EXPECT_EQ(window, 2);
	GDEX_EXPECT_EQ(streak, 0);

	// Another full streak steps up again, never past the configured ceiling.
	for (int i = 0; i < DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES; ++i) {
		window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 8192, 4, streak);
	}
	GDEX_EXPECT_EQ(window, 3);
	for (int i = 0; i < DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES * 4; ++i) {
		window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 8192, 4, streak);
	}
	GDEX_EXPECT_EQ(window, 4);
}

GDEX_TEST_T(stream_driver, gpu_window_mild_and_heavy_collapse_and_reset_streak, TAG_UNIT) {
	using godot::DSStreamDriver;
	int streak = 5;
	int window = 3;
	window = DSStreamDriver::step_gpu_window(window, "mild", 20.0, 16.6, 8192, 4, streak);
	GDEX_EXPECT_EQ(window, 2);
	GDEX_EXPECT_EQ(streak, 0);

	streak = 5;
	window = 3;
	window = DSStreamDriver::step_gpu_window(window, "heavy", 40.0, 16.6, 8192, 4, streak);
	GDEX_EXPECT_EQ(window, 1);
	GDEX_EXPECT_EQ(streak, 0);

	// A warm label on an over-budget frame does not step; it clears the streak.
	streak = 5;
	window = 2;
	window = DSStreamDriver::step_gpu_window(window, "warm", 20.0, 16.6, 8192, 4, streak);
	GDEX_EXPECT_EQ(window, 2);
	GDEX_EXPECT_EQ(streak, 0);
}

GDEX_TEST_T(stream_driver, gpu_window_low_vram_caps_warm_depth_at_two, TAG_UNIT) {
	using godot::DSStreamDriver;
	int streak = 0;
	int window = 1;
	for (int i = 0; i < DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES; ++i) {
		window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 4000, 4, streak);
	}
	GDEX_EXPECT_EQ(window, 2);

	// It cannot exceed 2 on a 4 GiB card, however long the streak runs.
	for (int i = 0; i < DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES * 4; ++i) {
		window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 4000, 4, streak);
	}
	GDEX_EXPECT_EQ(window, 2);

	streak = 0;
	window = DSStreamDriver::step_gpu_window(window, "mild", 20.0, 16.6, 4000, 4, streak);
	GDEX_EXPECT_EQ(window, 1);

	// Unknown (0) VRAM keeps the configured ceiling.
	streak = 0;
	window = 1;
	for (int i = 0; i < DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES; ++i) {
		window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 0, 4, streak);
	}
	GDEX_EXPECT_EQ(window, 2);
}

GDEX_TEST_T(stream_driver, gpu_window_never_returns_zero_for_degenerate_config, TAG_UNIT) {
	using godot::DSStreamDriver;
	int streak = 0;

	// A raw set_pacing call can bypass the GDScript 1..16 clamp. A zero ceiling
	// must not become a zero window, which would stop every GPU pump.
	GDEX_EXPECT_EQ(DSStreamDriver::step_gpu_window(0, "warm", 8.0, 16.6, 8192, 0, streak), 1);
	streak = DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES;
	GDEX_EXPECT_EQ(DSStreamDriver::step_gpu_window(3, "warm", 8.0, 16.6, 4000, 0, streak), 1);
	streak = 0;
	GDEX_EXPECT_EQ(DSStreamDriver::step_gpu_window(3, "mild", 20.0, 16.6, 8192, 0, streak), 1);
	streak = 0;
	GDEX_EXPECT_EQ(DSStreamDriver::step_gpu_window(3, "heavy", 40.0, 16.6, 8192, 0, streak), 1);

	// A positive ceiling of one still caps the step after a long streak.
	streak = 0;
	int window = 0;
	for (int i = 0; i < DSStreamDriver::GPU_WARM_STREAK_STEP_FRAMES * 2; ++i) {
		window = DSStreamDriver::step_gpu_window(window, "warm", 8.0, 16.6, 8192, 1, streak);
	}
	GDEX_EXPECT_EQ(window, 1);
}

GDEX_TEST_T(stream_driver, apply_pacing_config_clamps_all_ten_keys, TAG_UNIT) {
	(void)ctx;
	godot::DSStreamDriver driver;

	// Control leg: an in-range config is stored unchanged at HEAD and after.
	godot::Dictionary valid;
	const int64_t valid_values[10] = {
		4, 2500, 2, 1500, 1048576, 4, 10, 16, 16777216, 16777216,
	};
	for (int i = 0; i < 10; ++i) {
		valid[kPacingKeys[i]] = valid_values[i];
	}
	driver.apply_pacing_config(valid);
	godot::Dictionary cfg = driver.get_pacing_config();
	for (int i = 0; i < 10; ++i) {
		GDEX_EXPECT_EQ(pacing_value(cfg, kPacingKeys[i]), valid_values[i]);
	}

	// Low leg: -1 for every key must clamp to kPacingMin[i].
	godot::Dictionary low;
	fill_pacing(low, static_cast<int64_t>(-1));
	driver.apply_pacing_config(low);
	cfg = driver.get_pacing_config();
	for (int i = 0; i < 10; ++i) {
		GDEX_EXPECT_EQ(pacing_value(cfg, kPacingKeys[i]), kPacingMin[i]);
	}

	// High leg: 2^33 exceeds every upper bound and also catches a
	// static_cast<int> narrowing that would wrap to 0 and clamp to min.
	godot::Dictionary high;
	fill_pacing(high, static_cast<int64_t>(8589934592LL));
	driver.apply_pacing_config(high);
	cfg = driver.get_pacing_config();
	for (int i = 0; i < 10; ++i) {
		GDEX_EXPECT_EQ(pacing_value(cfg, kPacingKeys[i]), kPacingMax[i]);
	}

	// Partial config: present key clamps, absent keys keep prior values,
	// unknown key is ignored.
	const godot::Dictionary before_partial = driver.get_pacing_config();
	godot::Dictionary partial;
	partial["cpu_bg_max_items"] = -5;
	partial["not_a_pacing_key"] = 7;
	driver.apply_pacing_config(partial);
	cfg = driver.get_pacing_config();
	GDEX_EXPECT_EQ(pacing_value(cfg, "cpu_bg_max_items"), static_cast<int64_t>(1));
	for (int i = 0; i < 10; ++i) {
		if (i == 7) { // cpu_bg_max_items is index 7 in kPacingKeys.
			continue;
		}
		GDEX_EXPECT_EQ(pacing_value(cfg, kPacingKeys[i]),
				pacing_value(before_partial, kPacingKeys[i]));
	}
	GDEX_EXPECT_FALSE(cfg.has("not_a_pacing_key"));
}

GDEX_TEST_T(stream_driver, thresholds_fast_branches_match_existing, TAG_UNIT) {
	using godot::DSStreamDriver;
	using godot::DSStreamThresholds;

	// Fast uncapped: baseline-aware formula unchanged.
	const DSStreamThresholds uncapped = DSStreamDriver::compute_thresholds_for(
			true, false, false, true, 8.0, 16.67);
	GDEX_EXPECT_NEAR(uncapped.mild_at, 10.8355, 1e-9);
	GDEX_EXPECT_NEAR(uncapped.heavy_at, 15.8365, 1e-9);
	GDEX_EXPECT_NEAR(uncapped.warm_at, 8.126625, 1e-9);
	GDEX_EXPECT_NEAR(uncapped.gpu_mild_budget, 10.8355, 1e-9);
	GDEX_EXPECT_NEAR(uncapped.gpu_heavy_budget, 15.8365, 1e-9);

	// Fast capped: target-headroom formula unchanged.
	const DSStreamThresholds capped = DSStreamDriver::compute_thresholds_for(
			true, true, false, true, 16.5, 16.67);
	GDEX_EXPECT_NEAR(capped.warm_at, 17.67, 1e-9);
	GDEX_EXPECT_NEAR(capped.mild_at, 18.337, 1e-9);
	GDEX_EXPECT_NEAR(capped.heavy_at, 22.5045, 1e-9);
	GDEX_EXPECT_NEAR(capped.gpu_mild_budget, 18.337, 1e-9);
	GDEX_EXPECT_NEAR(capped.gpu_heavy_budget, 22.5045, 1e-9);
}

GDEX_TEST_T(stream_driver, thresholds_slow_baseline_and_outlier_cap, TAG_UNIT) {
	using godot::DSStreamDriver;
	using godot::DSStreamThresholds;

	// Slow capped dogwalk baseline (26.4 ms) and slow uncapped 144 Hz target.
	const DSStreamThresholds dogwalk_capped = DSStreamDriver::compute_thresholds_for(
			true, true, true, true, 26.4, 16.67);
	const DSStreamThresholds dogwalk_uncapped = DSStreamDriver::compute_thresholds_for(
			true, false, true, true, 26.4, 6.94);
	const auto expect_dogwalk = [&](const DSStreamThresholds &t) {
		GDEX_EXPECT_NEAR(t.warm_at, 27.72, 1e-9);
		GDEX_EXPECT_NEAR(t.mild_at, 29.04, 1e-9);
		GDEX_EXPECT_NEAR(t.heavy_at, 35.64, 1e-9);
		GDEX_EXPECT_NEAR(t.gpu_mild_budget, 29.04, 1e-9);
		GDEX_EXPECT_NEAR(t.gpu_heavy_budget, 35.64, 1e-9);
	};
	expect_dogwalk(dogwalk_capped);
	expect_dogwalk(dogwalk_uncapped);

	// Bounded additive headroom on very slow scenes; baseline clamps to 100 ms.
	const DSStreamThresholds base_60 = DSStreamDriver::compute_thresholds_for(
			true, true, true, true, 60.0, 16.67);
	GDEX_EXPECT_NEAR(base_60.warm_at, 62.0, 1e-9);
	GDEX_EXPECT_NEAR(base_60.mild_at, 65.0, 1e-9);
	GDEX_EXPECT_NEAR(base_60.heavy_at, 74.0, 1e-9);
	const DSStreamThresholds base_500 = DSStreamDriver::compute_thresholds_for(
			true, true, true, true, 500.0, 16.67);
	GDEX_EXPECT_NEAR(base_500.warm_at, 102.0, 1e-9);
	GDEX_EXPECT_NEAR(base_500.mild_at, 105.0, 1e-9);
	GDEX_EXPECT_NEAR(base_500.heavy_at, 114.0, 1e-9);

	// Defensive fallback: slow flag with an uninitialized baseline uses the
	// existing target-only formula.
	const DSStreamThresholds fallback_uncapped = DSStreamDriver::compute_thresholds_for(
			true, false, true, false, 100.0, 16.67);
	GDEX_EXPECT_NEAR(fallback_uncapped.mild_at, 10.8355, 1e-9);
	GDEX_EXPECT_NEAR(fallback_uncapped.heavy_at, 15.8365, 1e-9);
	GDEX_EXPECT_NEAR(fallback_uncapped.warm_at, 8.126625, 1e-9);
	const DSStreamThresholds fallback_capped = DSStreamDriver::compute_thresholds_for(
			true, true, true, false, 100.0, 16.67);
	GDEX_EXPECT_NEAR(fallback_capped.warm_at, 17.67, 1e-9);
	GDEX_EXPECT_NEAR(fallback_capped.mild_at, 18.337, 1e-9);
	GDEX_EXPECT_NEAR(fallback_capped.heavy_at, 22.5045, 1e-9);

	// Loading-mode branch stays unchanged.
	const DSStreamThresholds loading = DSStreamDriver::compute_thresholds_for(
			false, true, true, true, 26.4, 16.67);
	GDEX_EXPECT_NEAR(loading.warm_at, 29.04, 1e-9);
	GDEX_EXPECT_NEAR(loading.mild_at, 39.6, 1e-9);
	GDEX_EXPECT_NEAR(loading.heavy_at, 66.0, 1e-9);
	GDEX_EXPECT_NEAR(loading.gpu_mild_budget, 16.6, 1e-9);
	GDEX_EXPECT_NEAR(loading.gpu_heavy_budget, 33.3, 1e-9);
}

GDEX_TEST_T(stream_driver, slow_baseline_hysteresis_uses_bounded_exit, TAG_UNIT) {
	using godot::DSStreamDriver;
	const double target = 16.67;

	GDEX_EXPECT_FALSE(DSStreamDriver::update_slow_baseline_active(false, false, 100.0, target));
	GDEX_EXPECT_FALSE(DSStreamDriver::update_slow_baseline_active(false, true, 17.50, target));
	GDEX_EXPECT_TRUE(DSStreamDriver::update_slow_baseline_active(false, true, 17.51, target));
	// Inside the dead band the latch holds either state until it exits at target.
	GDEX_EXPECT_TRUE(DSStreamDriver::update_slow_baseline_active(true, true, 17.0, target));
	GDEX_EXPECT_FALSE(DSStreamDriver::update_slow_baseline_active(true, true, 16.67, target));
	GDEX_EXPECT_FALSE(DSStreamDriver::update_slow_baseline_active(true, true, 16.5, target));
	GDEX_EXPECT_FALSE(DSStreamDriver::update_slow_baseline_active(true, false, 26.4, target));
}

GDEX_TEST_T(stream_driver, gpu_window_ceiling_caps_slow_baseline_at_two, TAG_UNIT) {
	using godot::DSStreamDriver;
	GDEX_EXPECT_EQ(DSStreamDriver::gpu_bg_window_ceiling(4, true), 2);
	GDEX_EXPECT_EQ(DSStreamDriver::gpu_bg_window_ceiling(16, true), 2);
	GDEX_EXPECT_EQ(DSStreamDriver::gpu_bg_window_ceiling(4, false), 4);
	GDEX_EXPECT_EQ(DSStreamDriver::gpu_bg_window_ceiling(1, true), 1);
	GDEX_EXPECT_EQ(DSStreamDriver::gpu_bg_window_ceiling(0, true), 1);
}

GDEX_TEST_T(stream_driver, effective_gpu_pump_stride_scales_on_slow_baseline, TAG_UNIT) {
	using godot::DSStreamDriver;
	// Fast / uninitialized / at-or-below the 16.6 ms reference keeps configured strides.
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(3, false, true, 32.3), 3);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(8, false, true, 32.3), 8);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(3, true, false, 32.3), 3);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(8, true, false, 32.3), 8);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(3, true, true, 10.0), 3);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(8, true, true, 10.0), 8);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(3, true, true, 16.6), 3);
	// 32.3 ms (~31 FPS) reduces configured strides from 3/8 to 2/4.
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(3, true, true, 32.3), 2);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(8, true, true, 32.3), 4);
	// 10 FPS floor clamps to 1 and never exceeds the configured stride.
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(3, true, true, 100.0), 1);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(8, true, true, 100.0), 1);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(0, true, true, 100.0), 1);
	GDEX_EXPECT_EQ(DSStreamDriver::effective_gpu_pump_stride(1, true, true, 32.3), 1);
}

GDEX_TEST_T(stream_driver, set_stream_pacing_config_clamps_bound_dictionary, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	ds->tick_stream(0.016, false);
	godot::DSStreamDriver *driver = ds->get_stream_driver();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(driver));
	const godot::Dictionary prev_cfg = ds->get_stream_pacing_config();
	ctx.add_teardown([ds, driver, prev_cfg]() {
		ds->set_stream_pacing_config(prev_cfg);
		driver->reset_stats();
		ds->tick_stream(0.016, false);
	});

	// Degenerate values through the ClassDB-bound setter, then tick, then read
	// what the native coordinator reports.
	godot::Dictionary low;
	fill_pacing(low, static_cast<int64_t>(-1));
	ds->set_stream_pacing_config(low);
	ds->tick_stream(0.016, false);
	godot::Dictionary cfg = ds->get_stream_pacing_config();
	for (int i = 0; i < 10; ++i) {
		GDEX_EXPECT_EQ(pacing_value(cfg, kPacingKeys[i]), kPacingMin[i]);
	}

	godot::Dictionary high;
	fill_pacing(high, static_cast<int64_t>(8589934592LL));
	ds->set_stream_pacing_config(high);
	ds->tick_stream(0.016, false);
	cfg = ds->get_stream_pacing_config();
	for (int i = 0; i < 10; ++i) {
		GDEX_EXPECT_EQ(pacing_value(cfg, kPacingKeys[i]), kPacingMax[i]);
	}

	godot::Dictionary valid;
	const int64_t valid_values[10] = {
		4, 2500, 2, 1500, 1048576, 4, 10, 16, 16777216, 16777216,
	};
	for (int i = 0; i < 10; ++i) {
		valid[kPacingKeys[i]] = valid_values[i];
	}
	ds->set_stream_pacing_config(valid);
	ds->tick_stream(0.016, false);
	cfg = ds->get_stream_pacing_config();
	for (int i = 0; i < 10; ++i) {
		GDEX_EXPECT_EQ(pacing_value(cfg, kPacingKeys[i]), valid_values[i]);
	}
}

namespace godot {

// Uses cancelled tags so pump_cpu_prewarm()/pump_gpu_prewarm() drain the
// injected entries immediately without disk I/O or render-thread dispatch.
struct StreamDriverTickTest {
	static void inject_cancelled_cpu_item(uint64_t p_tag) {
		std::lock_guard<std::mutex> lock(DSPreloader::state().mutex);
		DSPreloader::State &s = DSPreloader::state();
		const int64_t id = s.next_id++;
		if (s.next_id == 0) {
			s.next_id = 1;
		}
		DSPreloader::Payload meta;
		meta.engine_path = String("res://__gdex_stream_cpu_") + String::num_uint64(p_tag) + ".png";
		meta.payload_key = meta.engine_path;
		meta.width = 4;
		meta.height = 4;
		DSPreloader::Tracked tracked;
		tracked.tag = p_tag;
		tracked.meta = meta;
		tracked.is_gpu = false;
		tracked.cpu_queued = true;
		s.pending[id] = tracked;
		s.pending_paths[meta.engine_path]++;
		DSPreloader::CpuQueueItem item;
		item.pending_id = id;
		item.tag = p_tag;
		item.meta = meta;
		s.cpu_queue.push_back(item);
	}

	static void inject_cancelled_gpu_chunk(uint64_t p_tag) {
		std::lock_guard<std::mutex> lock(DSPreloader::state().mutex);
		DSPreloader::State &s = DSPreloader::state();
		const int64_t id = s.next_id++;
		if (s.next_id == 0) {
			s.next_id = 1;
		}
		const uint64_t chunk_id = s.next_gpu_chunk_id++;
		if (s.next_gpu_chunk_id == 0) {
			s.next_gpu_chunk_id = 1;
		}
		DSPreloader::Payload meta;
		meta.engine_path = String("res://__gdex_stream_gpu_") + String::num_uint64(p_tag) + ".png";
		meta.payload_key = meta.engine_path;
		meta.width = 4;
		meta.height = 4;
		DSPreloader::Tracked tracked;
		tracked.tag = p_tag;
		tracked.meta = meta;
		tracked.is_gpu = true;
		tracked.gpu_chunk_id = chunk_id;
		s.pending[id] = tracked;
		s.pending_paths[meta.engine_path]++;
		DSPreloader::GpuChunkItem item;
		item.pending_id = id;
		item.meta = meta;
		DSPreloader::GpuChunk chunk;
		chunk.tag = p_tag;
		chunk.chunk_id = chunk_id;
		chunk.items.push_back(item);
		s.gpu_chunks.push_back(chunk);
	}

	static int queued_cpu_count(uint64_t p_tag) {
		return DSPreloader::get_queued_cpu_prewarm_count(p_tag);
	}

	static int queued_gpu_chunk_count(uint64_t p_tag) {
		std::lock_guard<std::mutex> lock(DSPreloader::state().mutex);
		const DSPreloader::State &s = DSPreloader::state();
		int count = 0;
		for (size_t i = 0; i < s.gpu_chunks.size(); ++i) {
			if (s.gpu_chunks[i].tag == p_tag) {
				count++;
			}
		}
		return count;
	}

	static void cleanup_tag(uint64_t p_tag) {
		std::lock_guard<std::mutex> lock(DSPreloader::state().mutex);
		DSPreloader::State &s = DSPreloader::state();
		for (std::deque<DSPreloader::CpuQueueItem>::iterator it = s.cpu_queue.begin(); it != s.cpu_queue.end();) {
			if (it->tag == p_tag) {
				it = s.cpu_queue.erase(it);
			} else {
				++it;
			}
		}
		for (std::deque<DSPreloader::GpuChunk>::iterator it = s.gpu_chunks.begin(); it != s.gpu_chunks.end();) {
			if (it->tag == p_tag) {
				it = s.gpu_chunks.erase(it);
			} else {
				++it;
			}
		}
		for (std::unordered_map<int64_t, DSPreloader::Tracked>::iterator it = s.pending.begin(); it != s.pending.end();) {
			if (it->second.tag == p_tag) {
				DSPreloader::unblock_pending_paths_locked(it->second);
				it = s.pending.erase(it);
			} else {
				++it;
			}
		}
	}
};

} // namespace godot

namespace {

void run_heavy_cooldown_livelock_case(::gdextest::TestContext &ctx, int p_max_fps) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	godot::Engine *engine = godot::Engine::get_singleton();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(engine));
	const int prev_max_fps = engine->get_max_fps();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	const uint64_t cpu_tag = ds->prewarm_async(godot::PackedStringArray());
	const uint64_t gpu_tag = ds->prewarm_async(godot::PackedStringArray());
	ds->cancel_prewarm(cpu_tag);
	ds->cancel_prewarm(gpu_tag);
	ctx.add_teardown([engine, prev_max_fps, cache, cpu_tag, gpu_tag]() {
		godot::StreamDriverTickTest::cleanup_tag(cpu_tag);
		godot::StreamDriverTickTest::cleanup_tag(gpu_tag);
		engine->set_max_fps(prev_max_fps);
		cache->clear();
		memdelete(cache);
	});

	engine->set_max_fps(p_max_fps);
	godot::DSStreamDriver driver;
	godot::DSStreamPacingConfig cfg = driver.get_pacing();
	cfg.gpu_pump_stride_mild = 3;
	cfg.gpu_pump_stride_heavy = 8;
	driver.set_pacing(cfg);
	driver.set_background_pacing(true);

	godot::StreamDriverTickTest::inject_cancelled_cpu_item(cpu_tag);
	godot::StreamDriverTickTest::inject_cancelled_gpu_chunk(gpu_tag);

	// Tick 1 at 26.4 ms stays heavy in both capped (heavy_at=22.5 ms) and
	// uncapped headless (heavy_at=15.77 ms) modes. CPU must dispatch on tick 1
	// and arm its 1-frame post-dispatch cooldown; GPU must wait for stride 8.
	driver.tick(0.0264, true);
	GDEX_EXPECT_TRUE(driver.get_slice_label() == "heavy");
	GDEX_EXPECT_EQ(driver.get_cpu_pump_cooldown_frames(), 1);
	GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 1);

	for (int tick = 2; tick <= cfg.gpu_pump_stride_heavy; ++tick) {
		driver.tick(0.0264, true);
	}
	GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 0);

	// Wait boundedly for the dispatched CPU_PUMP native task to drain cpu_queue.
	const std::chrono::steady_clock::time_point deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (godot::StreamDriverTickTest::queued_cpu_count(cpu_tag) > 0 &&
			std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		driver.tick(0.0264, true);
	}
	GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_cpu_count(cpu_tag), 0);
	driver.shutdown();
}

} // namespace

GDEX_TEST_T(stream_driver, heavy_capped_tick_dispatches_cpu_and_gpu, TAG_INTEGRATION) {
	run_heavy_cooldown_livelock_case(ctx, 60);
}

GDEX_TEST_T(stream_driver, heavy_uncapped_tick_dispatches_cpu_and_gpu, TAG_INTEGRATION) {
	run_heavy_cooldown_livelock_case(ctx, 0);
}

GDEX_TEST_T(stream_driver, mild_capped_tick_pumps_gpu_on_stride, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	godot::Engine *engine = godot::Engine::get_singleton();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(engine));
	const int prev_max_fps = engine->get_max_fps();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	const uint64_t gpu_tag = ds->prewarm_async(godot::PackedStringArray());
	ds->cancel_prewarm(gpu_tag);
	ctx.add_teardown([engine, prev_max_fps, cache, gpu_tag]() {
		godot::StreamDriverTickTest::cleanup_tag(gpu_tag);
		engine->set_max_fps(prev_max_fps);
		cache->clear();
		memdelete(cache);
	});

	engine->set_max_fps(60);
	godot::DSStreamDriver driver;
	godot::DSStreamPacingConfig cfg = driver.get_pacing();
	cfg.gpu_pump_stride_mild = 3;
	cfg.gpu_pump_stride_heavy = 8;
	driver.set_pacing(cfg);
	driver.set_background_pacing(true);

	// 20.0 ms sits between capped 60 FPS mild_at (18.33 ms) and heavy_at (22.50 ms).
	for (int i = 0; i < 4; ++i) {
		driver.tick(0.0200, true);
	}
	GDEX_EXPECT_TRUE(driver.get_slice_label() == "mild");

	godot::StreamDriverTickTest::inject_cancelled_gpu_chunk(gpu_tag);
	driver.tick(0.0200, true);
	GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 1);
	driver.tick(0.0200, true);
	GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 1);
	driver.tick(0.0200, true);
	GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 0);
	driver.shutdown();
}

GDEX_TEST_T(stream_driver, slow_baseline_tick_uses_scaled_gpu_pump_stride, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	godot::Engine *engine = godot::Engine::get_singleton();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(engine));
	const int prev_max_fps = engine->get_max_fps();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	const uint64_t gpu_tag = ds->prewarm_async(godot::PackedStringArray());
	ds->cancel_prewarm(gpu_tag);
	ctx.add_teardown([engine, prev_max_fps, cache, gpu_tag]() {
		godot::StreamDriverTickTest::cleanup_tag(gpu_tag);
		engine->set_max_fps(prev_max_fps);
		cache->clear();
		memdelete(cache);
	});

	engine->set_max_fps(60);
	const auto seed_slow_driver = [&](godot::DSStreamDriver &r_driver) {
		godot::DSStreamPacingConfig cfg = r_driver.get_pacing();
		cfg.gpu_pump_stride_mild = 3;
		cfg.gpu_pump_stride_heavy = 8;
		r_driver.set_pacing(cfg);
		r_driver.set_background_pacing(true);
		r_driver.tick(0.0323, false);
		GDEX_EXPECT_NEAR(r_driver.get_baseline_ema_ms(), 32.3, 1e-9);
		GDEX_EXPECT_TRUE(r_driver.get_slow_baseline_active());
	};

	// Mild: 36.5 ms exceeds mild_at (35.53 ms) but stays below heavy_at (43.605 ms).
	// Slow-baseline stride is 3 -> 2, so the queued chunk pumps on the second tick.
	{
		godot::DSStreamDriver driver;
		seed_slow_driver(driver);
		godot::StreamDriverTickTest::inject_cancelled_gpu_chunk(gpu_tag);
		driver.tick(0.0365, true);
		GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 1);
		driver.tick(0.0365, true);
		GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 0);
		driver.shutdown();
	}
	godot::StreamDriverTickTest::cleanup_tag(gpu_tag);

	// Heavy: 45.0 ms exceeds heavy_at (43.605 ms). Slow-baseline stride is 8 -> 4,
	// so the queued chunk remains until the fourth tick.
	{
		godot::DSStreamDriver driver;
		seed_slow_driver(driver);
		godot::StreamDriverTickTest::inject_cancelled_gpu_chunk(gpu_tag);
		for (int i = 0; i < 3; ++i) {
			driver.tick(0.045, true);
			GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 1);
		}
		driver.tick(0.045, true);
		GDEX_EXPECT_EQ(godot::StreamDriverTickTest::queued_gpu_chunk_count(gpu_tag), 0);
		driver.shutdown();
	}
}

GDEX_TEST_T(stream_driver, baseline_outlier_guard_and_slow_latch_via_tick, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_ASSERT_NOT_NULL(static_cast<void *>(ds));
		return;
	}
	if (!ds->is_initialized()) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}
	godot::Engine *engine = godot::Engine::get_singleton();
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(engine));
	const int prev_max_fps = engine->get_max_fps();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	ctx.add_teardown([engine, prev_max_fps, cache]() {
		engine->set_max_fps(prev_max_fps);
		cache->clear();
		memdelete(cache);
	});

	engine->set_max_fps(60);
	godot::DSStreamDriver driver;

	// A zero-delta idle tick cannot seed baseline_init.
	driver.tick(0.0, false);
	GDEX_EXPECT_NEAR(driver.get_baseline_ema_ms(), 0.0, 1e-9);
	GDEX_EXPECT_FALSE(driver.get_slow_baseline_active());

	// A 500 ms outlier cannot seed baseline_init on frame 0.
	driver.tick(0.5, false);
	GDEX_EXPECT_NEAR(driver.get_baseline_ema_ms(), 0.0, 1e-9);
	GDEX_EXPECT_FALSE(driver.get_slow_baseline_active());

	// First valid idle frame initializes the baseline and enters slow mode for
	// a 38 FPS scene (26.4 ms > 16.6667 ms * 1.05).
	driver.tick(0.0264, false);
	GDEX_EXPECT_NEAR(driver.get_baseline_ema_ms(), 26.4, 1e-9);
	GDEX_EXPECT_TRUE(driver.get_slow_baseline_active());

	// Another outlier leaves the established baseline and latch untouched.
	driver.tick(0.5, false);
	GDEX_EXPECT_NEAR(driver.get_baseline_ema_ms(), 26.4, 1e-9);
	GDEX_EXPECT_TRUE(driver.get_slow_baseline_active());

	// A valid fast idle frame moves the EMA and keeps the latch until target.
	driver.tick(0.008, false);
	GDEX_EXPECT_NEAR(driver.get_baseline_ema_ms(), 0.05 * 8.0 + 0.95 * 26.4, 1e-9);
	GDEX_EXPECT_TRUE(driver.get_slow_baseline_active());
	driver.shutdown();
}

GDEX_TEST_T(stream_driver, join_stream_tasks_waits_for_in_flight_tick, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	const bool was_initialized = ds->is_initialized();
	if (!was_initialized) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	auto bug_detected = std::make_shared<std::atomic<bool>>(false);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});
	ctx.add_teardown([ds, was_initialized, bug_detected]() {
		if (bug_detected->load()) {
			return;
		}
		godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
		if (was_initialized) {
			if (!ds->is_initialized()) {
				ds->initialize_ds();
			}
		} else if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
	});

	const auto elapsed_ms = [](std::chrono::steady_clock::time_point p_start) -> int64_t {
		return std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - p_start).count();
	};

	// Control leg: a sequential join_stream_tasks() on a live driver is fast
	// and leaves the context initialized.
	ds->tick_stream(0.016, false);
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(ds->get_stream_driver()));
	const auto control_start = std::chrono::steady_clock::now();
	const bool control_joined = ds->join_stream_tasks();
	const int64_t control_ms = elapsed_ms(control_start);
	GDEX_EXPECT_TRUE(control_joined);
	GDEX_EXPECT_TRUE(ds->get_stream_driver() == nullptr);
	GDEX_EXPECT_TRUE(ds->is_initialized());
	GDEX_EXPECT_TRUE(control_ms < 1000);

	// Reset and create a driver for the parked-tick race.
	ds->shutdown_ds();
	GDEX_ASSERT_TRUE(ds->initialize_ds());
	ds->tick_stream(0.016, false);
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(ds->get_stream_driver()));

	constexpr int64_t kReleaseDelayMs = 400;
	constexpr int64_t kThresholdMs = 250;
	godot::DSStreamDriver::_debug_arm_tick_gate_for_testing();
	std::thread ticker([ds]() {
		ds->tick_stream(0.016, false);
	});
	const bool gate_entered = godot::DSStreamDriver::_debug_wait_tick_gate_entered_for_testing(2000);
	if (!gate_entered) {
		godot::DSStreamDriver::_debug_release_tick_gate_for_testing();
		ticker.join();
		godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
		GDEX_EXPECT_TRUE(gate_entered);
		return;
	}

	std::thread releaser([bug_detected, kReleaseDelayMs]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(kReleaseDelayMs));
		if (!bug_detected->load()) {
			godot::DSStreamDriver::_debug_release_tick_gate_for_testing();
		}
	});

	const auto race_start = std::chrono::steady_clock::now();
	const bool joined = ds->join_stream_tasks();
	const int64_t elapsed = elapsed_ms(race_start);
	if (elapsed < kThresholdMs) {
		bug_detected->store(true);
	}

	GDEX_EXPECT_TRUE(gate_entered);
	GDEX_EXPECT_TRUE(elapsed >= kThresholdMs);
	GDEX_EXPECT_TRUE(joined);
	GDEX_EXPECT_TRUE(ds->get_stream_driver() == nullptr);
	GDEX_EXPECT_TRUE(ds->is_initialized());

	if (bug_detected->load()) {
		ticker.detach();
		releaser.detach();
		return;
	}
	ticker.join();
	releaser.join();
	godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
	ds->shutdown_ds();
	GDEX_ASSERT_TRUE(ds->initialize_ds());
}

GDEX_TEST_T(stream_driver, shutdown_ds_waits_for_in_flight_tick, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton absent.");
	}
	const bool was_initialized = ds->is_initialized();
	if (!was_initialized) {
		GDEX_ASSERT_TRUE(ds->initialize_ds());
	}

	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	auto bug_detected = std::make_shared<std::atomic<bool>>(false);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});
	ctx.add_teardown([ds, was_initialized, bug_detected]() {
		if (bug_detected->load()) {
			return;
		}
		godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
		if (was_initialized) {
			if (!ds->is_initialized()) {
				ds->initialize_ds();
			}
		} else if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
	});

	const auto elapsed_ms = [](std::chrono::steady_clock::time_point p_start) -> int64_t {
		return std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - p_start).count();
	};

	// Control leg: measure the fixture backend's healthy teardown cost.
	ds->tick_stream(0.016, false);
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(ds->get_stream_driver()));
	const auto control_start = std::chrono::steady_clock::now();
	ds->shutdown_ds();
	const int64_t control_ms = elapsed_ms(control_start);
	GDEX_EXPECT_TRUE(ds->was_last_shutdown_clean());
	GDEX_EXPECT_FALSE(ds->is_initialized());
	GDEX_EXPECT_TRUE(ds->get_stream_driver() == nullptr);
	GDEX_EXPECT_TRUE(control_ms < 5000);

	// Reset and create a driver for the parked-tick race.
	GDEX_ASSERT_TRUE(ds->initialize_ds());
	ds->tick_stream(0.016, false);
	GDEX_ASSERT_NOT_NULL(static_cast<void *>(ds->get_stream_driver()));

	const int64_t release_delay_ms = std::clamp<int64_t>(control_ms * 8 + 500, 1500, 3000);
	const int64_t threshold_ms = std::clamp<int64_t>(control_ms * 4 + 200, 800, 1500);

	godot::DSStreamDriver::_debug_arm_tick_gate_for_testing();
	std::thread ticker([ds]() {
		ds->tick_stream(0.016, false);
	});
	const bool gate_entered = godot::DSStreamDriver::_debug_wait_tick_gate_entered_for_testing(2000);
	if (!gate_entered) {
		godot::DSStreamDriver::_debug_release_tick_gate_for_testing();
		ticker.join();
		godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
		GDEX_EXPECT_TRUE(gate_entered);
		return;
	}

	std::thread releaser([bug_detected, release_delay_ms]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(release_delay_ms));
		if (!bug_detected->load()) {
			godot::DSStreamDriver::_debug_release_tick_gate_for_testing();
		}
	});

	const auto race_start = std::chrono::steady_clock::now();
	ds->shutdown_ds();
	const int64_t elapsed = elapsed_ms(race_start);
	if (elapsed < threshold_ms) {
		bug_detected->store(true);
	}

	GDEX_EXPECT_TRUE(gate_entered);
	GDEX_EXPECT_TRUE(elapsed >= threshold_ms);
	GDEX_EXPECT_TRUE(elapsed < 5000);
	GDEX_EXPECT_TRUE(ds->was_last_shutdown_clean());
	GDEX_EXPECT_FALSE(ds->is_initialized());
	GDEX_EXPECT_TRUE(ds->get_stream_driver() == nullptr);

	if (bug_detected->load()) {
		ticker.detach();
		releaser.detach();
		return;
	}
	ticker.join();
	releaser.join();
	godot::DSStreamDriver::_debug_clear_tick_gate_for_testing();
	GDEX_ASSERT_TRUE(ds->initialize_ds());
}
