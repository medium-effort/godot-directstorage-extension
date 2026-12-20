// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_stream_driver.h"

#include "core/ds_context.h"
#include "core/ds_profiler.h"
#include "integration/ds_preloader.h"
#include "integration/ds_texture_cache.h"
#include "integration/ds_texture_pipeline_common.h"

#include <godot_cpp/classes/display_server.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/worker_thread_pool.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <cmath>

namespace godot {

namespace {
constexpr double GPU_FRAME_BUDGET_MILD_MS = 16.6;
constexpr double GPU_FRAME_BUDGET_HEAVY_MS = 33.3;
// Naturally slow scenes anchor thresholds to their measured idle baseline
// instead of the render target. Headroom above that baseline is bounded so a
// 2 FPS scene cannot drift into an unlimited threshold, and the base is capped
// at 100 ms so thresholds stay within the bounded-deadline range.
constexpr double BASELINE_OUTLIER_MAX_MS = 250.0;
constexpr double BASELINE_FLOOR_MAX_MS = 100.0;
constexpr double SLOW_BASELINE_ENTER_RATIO = 1.05;
constexpr double SLOW_BASELINE_EXIT_RATIO = 1.0;
constexpr double SLOW_WARM_MAX_HEADROOM_MS = 2.0;
constexpr double SLOW_MILD_MAX_HEADROOM_MS = 5.0;
constexpr double SLOW_HEAVY_MAX_HEADROOM_MS = 14.0;
constexpr uint64_t SHUTDOWN_JOIN_TIMEOUT_USEC = 2000000ULL;

// Bounds mirror _PACING_BOUNDS in ds_runtime.gd. Clamp in int64_t before
// narrowing: a raw Dictionary Variant wider than int (for example 2^33) must
// clamp to the upper bound, not truncate to 0 and clamp to the lower bound.
int clamp_pacing_int(const Dictionary &p_config, const char *p_key, int p_min, int p_max, int p_current) {
	if (!p_config.has(p_key)) {
		return p_current;
	}
	const int64_t raw = static_cast<int64_t>(p_config[p_key]);
	const int64_t clamped = std::clamp(raw, static_cast<int64_t>(p_min), static_cast<int64_t>(p_max));
	return static_cast<int>(clamped);
}

int64_t clamp_pacing_i64(const Dictionary &p_config, const char *p_key, int64_t p_min, int64_t p_max, int64_t p_current) {
	if (!p_config.has(p_key)) {
		return p_current;
	}
	const int64_t raw = static_cast<int64_t>(p_config[p_key]);
	return std::clamp(raw, p_min, p_max);
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
std::atomic<int> s_probe_active_tasks{ 0 };
std::atomic<int64_t> s_probe_gate_until_usec{ 0 };
std::atomic<bool> s_probe_last_shutdown_leaked{ false };
std::atomic<bool> s_tick_gate_armed{ false };
std::atomic<bool> s_tick_gate_entered{ false };
std::atomic<bool> s_tick_gate_released{ false };

void ds_debug_wait_in_task_gate() {
	Time *time = Time::get_singleton();
	OS *os = OS::get_singleton();
	const int64_t until = s_probe_gate_until_usec.load(std::memory_order_relaxed);
	if (until == 0 || time == nullptr) {
		return;
	}
	while (time->get_ticks_usec() < until) {
		if (os != nullptr) {
			os->delay_msec(1);
		}
	}
}
} // namespace

int DSStreamDriver::_debug_active_execute_tasks_for_testing() {
	return s_probe_active_tasks.load(std::memory_order_relaxed);
}

bool DSStreamDriver::_debug_last_shutdown_leaked_for_testing() {
	return s_probe_last_shutdown_leaked.load(std::memory_order_relaxed);
}

void DSStreamDriver::_debug_reset_shutdown_probe_for_testing() {
	s_probe_last_shutdown_leaked.store(false, std::memory_order_relaxed);
}

void DSStreamDriver::_debug_arm_task_gate_for_testing(int p_hold_ms) {
	Time *time = Time::get_singleton();
	const int64_t hold_usec = static_cast<int64_t>(std::max(0, p_hold_ms)) * 1000LL;
	s_probe_gate_until_usec.store(time ? (time->get_ticks_usec() + hold_usec) : 0, std::memory_order_relaxed);
}

void DSStreamDriver::_debug_release_task_gate_for_testing() {
	s_probe_gate_until_usec.store(0, std::memory_order_relaxed);
}

void DSStreamDriver::_debug_arm_tick_gate_for_testing() {
	s_tick_gate_entered.store(false, std::memory_order_release);
	s_tick_gate_released.store(false, std::memory_order_release);
	s_tick_gate_armed.store(true, std::memory_order_release);
}

bool DSStreamDriver::_debug_wait_tick_gate_entered_for_testing(int p_timeout_ms) {
	Time *time = Time::get_singleton();
	OS *os = OS::get_singleton();
	const int64_t deadline = time ? (time->get_ticks_usec() + static_cast<int64_t>(std::max(0, p_timeout_ms)) * 1000LL) : 0;
	while (!s_tick_gate_entered.load(std::memory_order_acquire)) {
		if (deadline != 0 && time->get_ticks_usec() >= deadline) {
			return false;
		}
		if (os != nullptr) {
			os->delay_msec(1);
		}
	}
	return true;
}

void DSStreamDriver::_debug_release_tick_gate_for_testing() {
	s_tick_gate_released.store(true, std::memory_order_release);
}

void DSStreamDriver::_debug_clear_tick_gate_for_testing() {
	s_tick_gate_armed.store(false, std::memory_order_release);
	s_tick_gate_released.store(true, std::memory_order_release);
}

void DSStreamDriver::_debug_dispatch_cpu_poll_for_testing(int p_items, int p_usec) {
	dispatch(cpu_poll_task, TaskKind::CPU_POLL, p_items, 0, p_usec);
}
#else
} // namespace
#endif

DSStreamDriver::DSStreamDriver() {}

DSStreamDriver::~DSStreamDriver() {
	shutdown();
}

String DSStreamDriver::effective_gpu_slice_label(const String &p_label, double p_frame_ms,
		double p_mild_budget_ms, double p_heavy_budget_ms) {
	if (p_label == "heavy" || p_frame_ms > p_heavy_budget_ms) {
		return "heavy";
	}
	if (p_label == "mild" || p_frame_ms > p_mild_budget_ms) {
		return "mild";
	}
	return "warm";
}

DSStreamThresholds DSStreamDriver::compute_thresholds_for(bool p_background_pacing, bool p_frame_capped,
		bool p_slow_baseline, bool p_baseline_init, double p_baseline_ema_ms, double p_target_ms) {
	DSStreamThresholds out;
	if (p_background_pacing) {
		if (p_slow_baseline && p_baseline_init) {
			// Scene is naturally below target FPS while idle: pace against
			// bounded regression above its measured baseline instead of locking
			// permanently to "heavy".
			const double base = std::min(p_baseline_ema_ms, BASELINE_FLOOR_MAX_MS);
			out.warm_at = std::min(std::max(base * 1.05, base + 1.0), base + SLOW_WARM_MAX_HEADROOM_MS);
			out.mild_at = std::min(std::max(base * 1.10, base + 1.5), base + SLOW_MILD_MAX_HEADROOM_MS);
			out.heavy_at = std::min(std::max(out.mild_at + 4.0, base * 1.35), base + SLOW_HEAVY_MAX_HEADROOM_MS);
		} else if (p_frame_capped) {
			// delta includes frame-pacer sleep: back off only on real overshoot.
			out.warm_at = std::max(p_target_ms * 1.05, p_target_ms + 1.0);
			out.mild_at = std::max(p_target_ms * 1.10, p_target_ms + 1.5);
			out.heavy_at = std::max(out.mild_at + 4.0, p_target_ms * 1.35);
		} else {
			out.mild_at = p_baseline_init ? std::min(p_target_ms * 0.65, std::max(6.0, p_baseline_ema_ms + 4.0)) : p_target_ms * 0.65;
			out.heavy_at = std::max(out.mild_at + 4.0, p_target_ms * 0.95);
			out.warm_at = std::max(4.0, out.mild_at * 0.75);
		}
		out.gpu_mild_budget = out.mild_at;
		out.gpu_heavy_budget = out.heavy_at;
		return out;
	}
	if (p_baseline_init) {
		out.heavy_at = std::max(45.0, p_baseline_ema_ms * 2.5);
		out.mild_at = std::max(20.0, p_baseline_ema_ms * 1.5);
		out.warm_at = std::max(10.0, p_baseline_ema_ms * 1.1);
	}
	out.gpu_mild_budget = GPU_FRAME_BUDGET_MILD_MS;
	out.gpu_heavy_budget = GPU_FRAME_BUDGET_HEAVY_MS;
	return out;
}

bool DSStreamDriver::update_slow_baseline_active(bool p_current, bool p_baseline_init,
		double p_baseline_ema_ms, double p_target_ms) {
	if (!p_baseline_init) {
		return false;
	}
	if (p_current) {
		return !(p_baseline_ema_ms <= p_target_ms * SLOW_BASELINE_EXIT_RATIO);
	}
	return p_baseline_ema_ms > p_target_ms * SLOW_BASELINE_ENTER_RATIO;
}

int DSStreamDriver::gpu_bg_window_ceiling(int p_configured_max_window, bool p_slow_baseline) {
	if (p_slow_baseline) {
		return std::clamp(p_configured_max_window, 1, 2);
	}
	return p_configured_max_window;
}

int DSStreamDriver::step_gpu_window(int p_current_window, const String &p_label, double p_frame_ms,
		double p_mild_budget_ms, int64_t p_dedicated_vram_mb,
		int p_max_window, int &r_streak) {
	// Clamp both inputs: a 0 ceiling (raw set_pacing bypassing the GDScript
	// 1..16 clamp) must never produce a 0 window, which would stop all pumping.
	const int max_window = std::max(1, p_max_window);
	// Low-VRAM guardrail: cap the background window at 1 chunk on <= 4 GiB
	// discrete GPUs, 2 once the scene is comfortably warm. 0 means "unknown or
	// integrated", which keeps the configured ceiling.
	const int low_vram_cap = (p_label == "warm") ? 2 : 1;
	const int effective_max_window = (p_dedicated_vram_mb > 0 && p_dedicated_vram_mb <= 4096)
			? std::min(max_window, low_vram_cap)
			: max_window;
	int window = std::clamp(p_current_window, 1, effective_max_window);
	if (p_label == "heavy") {
		r_streak = 0;
		return 1;
	}
	if (p_label == "mild") {
		r_streak = 0;
		return std::max(1, window - 1);
	}
	// warm: step up only after a sustained streak. Resetting on step-up keeps at
	// least GPU_WARM_STREAK_STEP_FRAMES warm frames between each +1.
	if (p_frame_ms > p_mild_budget_ms) {
		r_streak = 0;
		return window;
	}
	++r_streak;
	if (r_streak >= GPU_WARM_STREAK_STEP_FRAMES) {
		r_streak = 0;
		window = std::min(effective_max_window, window + 1);
	}
	return window;
}

int DSStreamDriver::effective_gpu_pump_stride(int p_configured_stride, bool p_slow_baseline,
		bool p_baseline_init, double p_baseline_ema_ms) {
	const int configured = std::max(1, p_configured_stride);
	if (!p_slow_baseline || !p_baseline_init || p_baseline_ema_ms <= GPU_FRAME_BUDGET_MILD_MS) {
		return configured;
	}
	const int scaled = static_cast<int>(std::lround(
			static_cast<double>(configured) * (GPU_FRAME_BUDGET_MILD_MS / p_baseline_ema_ms)));
	return std::clamp(scaled, 1, configured);
}

bool DSStreamDriver::should_pump_gpu_now(double p_frame_ms, double p_mild_budget_ms, double p_heavy_budget_ms) {
	const String effective = effective_gpu_slice_label(slice_label, p_frame_ms, p_mild_budget_ms, p_heavy_budget_ms);
	int stride = 1;
	if (effective == "heavy") {
		stride = effective_gpu_pump_stride(pacing.gpu_pump_stride_heavy, slow_baseline_active, baseline_init,
				baseline_ema_ms);
	} else if (effective == "mild") {
		stride = effective_gpu_pump_stride(pacing.gpu_pump_stride_mild, slow_baseline_active, baseline_init,
				baseline_ema_ms);
	}
	gpu_pump_frames_since++;
	if (gpu_pump_frames_since < stride) {
		return false;
	}
	gpu_pump_frames_since = 0;
	return true;
}

void DSStreamDriver::step_cpu_aimd(const String &p_label, double p_frame_ms, double p_mild_at,
		double p_heavy_at, int p_cores, bool p_did_pump) {
	if (p_label == "heavy" || p_frame_ms > p_heavy_at) {
		cpu_window_items = std::max(1, cpu_window_items / 2);
		cpu_window_bytes = std::max<int64_t>(1024 * 1024, cpu_window_bytes / 2);
		// Cooldown is armed in tick() only after a CPU_PUMP dispatch succeeds;
		// arming it here before the cooldown gate flips 0 -> 1 -> 0 every heavy
		// frame and permanently starves background CPU prewarm.
	} else if (p_label == "mild" || p_frame_ms > p_mild_at) {
		cpu_window_items = std::max(2, static_cast<int>(static_cast<double>(cpu_window_items) * 0.75));
		cpu_window_bytes = std::max<int64_t>(2 * 1024 * 1024, static_cast<int64_t>(static_cast<double>(cpu_window_bytes) * 0.75));
	} else if (p_label == "warm" && p_frame_ms <= p_mild_at && smooth_streak >= 2 && p_did_pump) {
		cpu_window_items = std::min(pacing.cpu_bg_max_items, cpu_window_items + std::max(1, p_cores / 4));
		cpu_window_bytes = std::min<int64_t>(pacing.cpu_bg_max_bytes, cpu_window_bytes + 2 * 1024 * 1024);
	}
}

void DSStreamDriver::step_cpu_loading_burst(int p_queued_cpu, int p_in_flight_items,
		double p_frame_ms, double p_heavy_budget_ms, int &r_item_cap, int64_t &r_byte_cap) {
	if (p_queued_cpu <= 0) {
		if (p_in_flight_items <= 0) {
			cpu_loading_burst_streak = 0;
		}
		r_item_cap = 0;
		r_byte_cap = 0;
		return;
	}
	if (p_frame_ms > p_heavy_budget_ms) {
		cpu_loading_burst_streak = 0;
		r_item_cap = std::min(p_queued_cpu, 16);
		r_byte_cap = 16LL * 1024 * 1024;
		return;
	}
	int ramp_items = p_queued_cpu;
	int64_t ramp_bytes = 0;
	if (cpu_loading_burst_streak == 0) {
		ramp_items = 16;
		ramp_bytes = 16LL * 1024 * 1024;
	} else if (cpu_loading_burst_streak == 1) {
		ramp_items = 32;
		ramp_bytes = 32LL * 1024 * 1024;
	} else if (cpu_loading_burst_streak == 2) {
		ramp_items = 64;
		ramp_bytes = 64LL * 1024 * 1024;
	}
	r_item_cap = std::min(p_queued_cpu, ramp_items);
	r_byte_cap = ramp_bytes;
	cpu_loading_burst_streak = std::min(cpu_loading_burst_streak + 1, 3);
}

void DSStreamDriver::record_slice_stat(const String &p_label) {
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	if (p_label == "heavy") {
		heavy_slices++;
	} else if (p_label == "mild") {
		mild_slices++;
	} else {
		warm_slices++;
	}
	drain_reported = false;
}

void DSStreamDriver::update_pressure_label(const String &p_label, double p_ema_ms) {
	String previous_label;
	{
		std::lock_guard<std::mutex> lock(slice_state_mutex);
		if (p_label == slice_label) {
			return;
		}
		previous_label = slice_label;
	}
	if (pacing.slice_debug) {
		UtilityFunctions::print(String("[dsgd Extension] DSRuntime slice: ") + previous_label + " -> " + p_label +
				" (ema " + String::num(p_ema_ms, 1) + " ms)");
	}
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	slice_label = p_label;
	pressure_label_changed = true;
}

Dictionary DSStreamDriver::get_slice_stats() const {
	int warm = 0;
	int mild = 0;
	int heavy = 0;
	String label;
	double ema_ms = 0.0;
	double baseline_ms = 0.0;
	{
		std::lock_guard<std::mutex> lock(slice_state_mutex);
		warm = warm_slices;
		mild = mild_slices;
		heavy = heavy_slices;
		label = slice_label;
		ema_ms = slice_ema_ms;
		baseline_ms = baseline_ema_ms;
	}
	Dictionary out;
	out["warm"] = warm;
	out["mild"] = mild;
	out["heavy"] = heavy;
	out["label"] = label;
	out["ema_ms"] = ema_ms;
	out["baseline_ms"] = baseline_ms;
	return out;
}

int DSStreamDriver::get_warm_slices() const {
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	return warm_slices;
}

int DSStreamDriver::get_mild_slices() const {
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	return mild_slices;
}

int DSStreamDriver::get_heavy_slices() const {
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	return heavy_slices;
}

String DSStreamDriver::get_slice_label() const {
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	return slice_label;
}

double DSStreamDriver::get_slice_ema_ms() const {
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	return slice_ema_ms;
}

double DSStreamDriver::get_baseline_ema_ms() const {
	std::lock_guard<std::mutex> lock(slice_state_mutex);
	return baseline_ema_ms;
}

void DSStreamDriver::apply_pacing_config(const Dictionary &p_config) {
	// Mirror _PACING_BOUNDS in ds_runtime.gd at the native trust boundary: a
	// direct DSContext.set_stream_pacing_config() caller can otherwise push
	// degenerate values (0, negative, or narrowing-overflow ints) into pacing
	// and stop or unbound the GPU/CPU pumps.
	pacing.gpu_loading_max_chunks_per_frame = clamp_pacing_int(p_config, "gpu_loading_max_chunks_per_frame",
			1, 32, pacing.gpu_loading_max_chunks_per_frame);
	pacing.gpu_loading_budget_usec = clamp_pacing_int(p_config, "gpu_loading_budget_usec",
			500, 20000, pacing.gpu_loading_budget_usec);
	pacing.gpu_bg_max_window_chunks = clamp_pacing_int(p_config, "gpu_bg_max_window_chunks",
			1, 16, pacing.gpu_bg_max_window_chunks);
	pacing.gpu_bg_budget_usec = clamp_pacing_int(p_config, "gpu_bg_budget_usec",
			250, 10000, pacing.gpu_bg_budget_usec);
	pacing.gpu_bg_default_chunk_bytes = clamp_pacing_i64(p_config, "gpu_bg_default_chunk_bytes",
			262144, 16777216, pacing.gpu_bg_default_chunk_bytes);
	pacing.gpu_pump_stride_mild = clamp_pacing_int(p_config, "gpu_pump_stride_mild",
			1, 16, pacing.gpu_pump_stride_mild);
	pacing.gpu_pump_stride_heavy = clamp_pacing_int(p_config, "gpu_pump_stride_heavy",
			1, 32, pacing.gpu_pump_stride_heavy);
	pacing.cpu_bg_max_items = clamp_pacing_int(p_config, "cpu_bg_max_items",
			1, 128, pacing.cpu_bg_max_items);
	pacing.cpu_bg_max_bytes = clamp_pacing_i64(p_config, "cpu_bg_max_bytes",
			1048576, 134217728, pacing.cpu_bg_max_bytes);
	pacing.cpu_bg_max_bytes_per_call = clamp_pacing_i64(p_config, "cpu_bg_max_bytes_per_call",
			1048576, 67108864, pacing.cpu_bg_max_bytes_per_call);
	cpu_window_items = std::min(cpu_window_items, pacing.cpu_bg_max_items);
	cpu_window_bytes = std::min<int64_t>(cpu_window_bytes, pacing.cpu_bg_max_bytes);
	gpu_window_chunks = std::min(gpu_window_chunks, pacing.gpu_bg_max_window_chunks);
	gpu_warm_streak = 0;
}

Dictionary DSStreamDriver::get_pacing_config() const {
	Dictionary out;
	out["gpu_loading_max_chunks_per_frame"] = pacing.gpu_loading_max_chunks_per_frame;
	out["gpu_loading_budget_usec"] = pacing.gpu_loading_budget_usec;
	out["gpu_bg_max_window_chunks"] = pacing.gpu_bg_max_window_chunks;
	out["gpu_bg_budget_usec"] = pacing.gpu_bg_budget_usec;
	out["gpu_bg_default_chunk_bytes"] = pacing.gpu_bg_default_chunk_bytes;
	out["gpu_pump_stride_mild"] = pacing.gpu_pump_stride_mild;
	out["gpu_pump_stride_heavy"] = pacing.gpu_pump_stride_heavy;
	out["cpu_bg_max_items"] = pacing.cpu_bg_max_items;
	out["cpu_bg_max_bytes"] = pacing.cpu_bg_max_bytes;
	out["cpu_bg_max_bytes_per_call"] = pacing.cpu_bg_max_bytes_per_call;
	return out;
}

void DSStreamDriver::reset_stats() {
	{
		std::lock_guard<std::mutex> lock(slice_state_mutex);
		warm_slices = 0;
		mild_slices = 0;
		heavy_slices = 0;
	}
	drain_reported = true;
	smooth_streak = 2;
	gpu_pump_frames_since = 0;
	gpu_loading_burst_streak = 0;
	gpu_window_chunks = 1;
	gpu_warm_streak = 0;
	cpu_window_init = false;
	cpu_pump_cooldown_frames = 0;
	cpu_poll_cooldown_frames = 0;
	cpu_loading_burst_streak = 0;
	gpu_loading_burst_streak = 0;
	pressure_label_changed = false;
	// EMA and baseline deliberately survive, matching DSRuntime.reset_slice_stats().
}

void DSStreamDriver::set_background_pacing(bool p_enabled) {
	pacing.background_pacing = p_enabled;
	// Match the old DSRuntime.set_background_pacing() reset so stale AIMD state
	// from loading mode cannot carry into gameplay mode or vice versa.
	gpu_pump_frames_since = 0;
	gpu_loading_burst_streak = 0;
	cpu_poll_cooldown_frames = 0;
	cpu_pump_cooldown_frames = 0;
	cpu_loading_burst_streak = 0;
	gpu_window_chunks = 1;
	gpu_warm_streak = 0;
	cpu_window_init = false;
}

int DSStreamDriver::get_active_task_count() const {
	int count = 0;
	if (stream_flush_task != nullptr) {
		count++;
	}
	if (cpu_pump_task != nullptr) {
		count++;
	}
	if (cpu_poll_task != nullptr) {
		count++;
	}
	return count;
}

bool DSStreamDriver::is_frame_capped() {
	Engine *engine = Engine::get_singleton();
	if (engine != nullptr && engine->get_max_fps() > 0) {
		return true;
	}
	DisplayServer *display = DisplayServer::get_singleton();
	if (display != nullptr && display->get_name() != "headless") {
		return display->window_get_vsync_mode() != DisplayServer::VSYNC_DISABLED;
	}
	return false;
}

double DSStreamDriver::target_frame_ms() {
	Engine *engine = Engine::get_singleton();
	if (engine != nullptr && engine->get_max_fps() > 0) {
		return 1000.0 / static_cast<double>(engine->get_max_fps());
	}
	DisplayServer *display = DisplayServer::get_singleton();
	if (display != nullptr && display->get_name() != "headless") {
		const double hz = static_cast<double>(display->screen_get_refresh_rate());
		if (hz > 1.0) {
			return 1000.0 / hz;
		}
	}
	return GPU_FRAME_BUDGET_MILD_MS;
}

void DSStreamDriver::compute_thresholds(double &r_mild_at, double &r_heavy_at, double &r_warm_at,
		double &r_gpu_mild_budget, double &r_gpu_heavy_budget) const {
	const DSStreamThresholds thresholds = compute_thresholds_for(pacing.background_pacing,
			is_frame_capped(), slow_baseline_active, baseline_init, baseline_ema_ms, target_frame_ms());
	r_mild_at = thresholds.mild_at;
	r_heavy_at = thresholds.heavy_at;
	r_warm_at = thresholds.warm_at;
	r_gpu_mild_budget = thresholds.gpu_mild_budget;
	r_gpu_heavy_budget = thresholds.gpu_heavy_budget;
}

void DSStreamDriver::execute_task(TaskPayload *p_task) {
	if (p_task == nullptr || p_task->shutting_down == nullptr || p_task->shutting_down->load()) {
		return;
	}
	DSContext *ctx = DSContext::get_singleton();
	DSTextureCache *cache = DSTextureCache::get_singleton();
	switch (p_task->kind) {
		case TaskKind::STREAM_FLUSH:
			if (ctx != nullptr) {
				ctx->flush_stream_async();
			}
			break;
		case TaskKind::CPU_PUMP:
			if (cache != nullptr) {
				cache->pump_cpu_prewarm(p_task->items, p_task->bytes);
			}
			break;
		case TaskKind::CPU_POLL:
			if (cache != nullptr) {
				cache->poll_completed(0, p_task->items, p_task->usec, false);
			}
			break;
	}
}

void DSStreamDriver::task_entry(void *p_userdata) {
	TaskPayload *task = static_cast<TaskPayload *>(p_userdata);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_probe_active_tasks.fetch_add(1, std::memory_order_relaxed);
	ds_debug_wait_in_task_gate();
#endif
	execute_task(task);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_probe_active_tasks.fetch_sub(1, std::memory_order_relaxed);
#endif
	if (task != nullptr) {
		task->done.store(true);
	}
}

void DSStreamDriver::dispatch(TaskPayload *&r_slot, TaskKind p_kind, int p_items, int64_t p_bytes, int p_usec) {
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	if (pool == nullptr) {
		return;
	}
	TaskPayload *payload = new TaskPayload();
	payload->kind = p_kind;
	payload->shutting_down = shutting_down;
	payload->items = p_items;
	payload->bytes = p_bytes;
	payload->usec = p_usec;
	const String name = p_kind == TaskKind::STREAM_FLUSH ? "DS_StreamFlush" :
			(p_kind == TaskKind::CPU_PUMP ? "DS_CpuPrewarmPump" : "DS_PollCompleted");
	payload->id = pool->add_native_task(&DSStreamDriver::task_entry, payload, false, name);
	if (payload->id == static_cast<int64_t>(WorkerThreadPool::INVALID_TASK_ID)) {
		// No task was started; leaving the slot set would wedge it forever.
		delete payload;
		return;
	}
	r_slot = payload;
}

bool DSStreamDriver::reap(TaskPayload *&r_slot) {
	if (r_slot == nullptr || !r_slot->done.load()) {
		return false;
	}
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	if (pool != nullptr && r_slot->id != -1) {
		// The id is retired by wait_for_task_completion(); never call
		// is_task_completed() after this (measured at 368f5cb).
		pool->wait_for_task_completion(r_slot->id);
	}
	delete r_slot;
	r_slot = nullptr;
	return true;
}

bool DSStreamDriver::shutdown() {
	if (shutting_down->exchange(true)) {
		return true;
	}
	Time *time = Time::get_singleton();
	OS *os = OS::get_singleton();
	const uint64_t deadline = time != nullptr ? time->get_ticks_usec() + SHUTDOWN_JOIN_TIMEOUT_USEC : 0;
	TaskPayload *slots[3] = { stream_flush_task, cpu_pump_task, cpu_poll_task };
	TaskPayload **owned[3] = { &stream_flush_task, &cpu_pump_task, &cpu_poll_task };
	bool all_reaped = true;
	for (int i = 0; i < 3; i++) {
		TaskPayload *slot = slots[i];
		if (slot == nullptr) {
			continue;
		}
		while (!slot->done.load() && deadline != 0 && time != nullptr && time->get_ticks_usec() < deadline) {
			if (os != nullptr) {
				os->delay_msec(1);
			}
		}
		if (slot->done.load()) {
			reap(*owned[i]);
		} else {
			// The worker may still be inside the payload. Leak it rather than
			// free memory under a live native task; matches DSPreloader shutdown.
			all_reaped = false;
			*owned[i] = nullptr;
		}
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (!all_reaped) {
		s_probe_last_shutdown_leaked.store(true, std::memory_order_relaxed);
	}
#endif
	return all_reaped;
}

bool DSStreamDriver::tick(double p_delta, bool p_streaming_active) {
	if (shutting_down->load()) {
		return false;
	}
	DSContext *ctx = DSContext::get_singleton();
	DSTextureCache *cache = DSTextureCache::get_singleton();
	if (ctx == nullptr || cache == nullptr || !ctx->is_initialized()) {
		return false;
	}
	pressure_label_changed = false;
	Time *time = Time::get_singleton();
	const uint64_t tick_start_usec = (pacing.background_pacing && time != nullptr) ? time->get_ticks_usec() : 0;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (s_tick_gate_armed.load(std::memory_order_acquire)) {
		s_tick_gate_entered.store(true, std::memory_order_release);
		OS *gate_os = OS::get_singleton();
		const int64_t gate_deadline = time ? (time->get_ticks_usec() + 5000000LL) : 0;
		while (!s_tick_gate_released.load(std::memory_order_acquire)) {
			if (gate_deadline != 0 && time->get_ticks_usec() >= gate_deadline) {
				break;
			}
			if (gate_os != nullptr) {
				gate_os->delay_msec(1);
			}
		}
	}
#endif

	// 1. Harvest finished slots and Stage 1 scene prep tasks before the GPU
	//    pump, so textures queued by a prep task can pump on the next frame.
	if (ctx->has_harvestable_results()) {
		ctx->collect_completed_results();
	}
	DSPreloader::reap_scene_prep_tasks();

	// 2. Single-flight stream flush. Memory-only work goes to a native task;
	// GPU destinations stay on the caller's thread (render-thread waits must
	// not be joined from a teardown path).
	reap(stream_flush_task);
	if (ctx->has_stream_pending() && stream_flush_task == nullptr) {
		if (!ctx->has_stream_gpu_pending()) {
			dispatch(stream_flush_task, TaskKind::STREAM_FLUSH, 0, 0, 0);
		} else {
			ctx->flush_stream_async();
		}
	}

	// 3. Frame-time EMA and adaptive slice label.
	const double frame_ms = p_delta * 1000.0;
	const bool update_baseline = !p_streaming_active && !ctx->has_stream_pending() && cache->get_unbuilt_prewarm_count(0) == 0;
	const double target_ms = target_frame_ms();
	{
		std::lock_guard<std::mutex> lock(slice_state_mutex);
		if (!slice_ema_init) {
			slice_ema_ms = frame_ms;
			slice_ema_init = true;
		} else {
			slice_ema_ms = 0.5 * frame_ms + 0.5 * slice_ema_ms;
		}
		// Outlier filter: a single long idle frame (alt-tab, debugger pause,
		// first-use stall) must not seed or poison the baseline. Zero-delta
		// ticks cannot seed it either.
		if (update_baseline && frame_ms > 0.0 && frame_ms <= BASELINE_OUTLIER_MAX_MS) {
			if (!baseline_init) {
				baseline_ema_ms = frame_ms;
				baseline_init = true;
			} else {
				baseline_ema_ms = 0.05 * frame_ms + 0.95 * baseline_ema_ms;
			}
		}
	}
	// Update the hysteresis latch outside the slice-state lock: target_frame_ms()
	// queries Engine/DisplayServer, and the latch is tick-thread-only.
	slow_baseline_active = update_slow_baseline_active(slow_baseline_active, baseline_init,
			baseline_ema_ms, target_ms);

	double mild_at = 20.0;
	double heavy_at = 45.0;
	double warm_at = 10.0;
	double gpu_mild_budget = GPU_FRAME_BUDGET_MILD_MS;
	double gpu_heavy_budget = GPU_FRAME_BUDGET_HEAVY_MS;
	compute_thresholds(mild_at, heavy_at, warm_at, gpu_mild_budget, gpu_heavy_budget);

	OS *os = OS::get_singleton();
	const int cores = os != nullptr ? std::max(2, os->get_processor_count()) : 2;
	const int loading_items = std::clamp(cores, 6, 24);
	int slice_items = 2;
	int slice_usec = 4000;
	String next_label = "mild";
	if (slice_ema_ms > heavy_at) {
		slice_items = 1;
		next_label = "heavy";
		smooth_streak = 0;
	} else if (slice_ema_ms > mild_at) {
		slice_items = 2;
		next_label = "mild";
		smooth_streak = 0;
	} else {
		smooth_streak++;
		if (smooth_streak >= 2) {
			if (slice_ema_ms < warm_at) {
				slice_items = pacing.background_pacing ? 3 : loading_items;
				slice_usec = pacing.background_pacing ? 4000 : 8000;
			} else {
				slice_items = pacing.background_pacing ? 2 : std::max(3, loading_items / 2);
				slice_usec = pacing.background_pacing ? 4000 : 6000;
			}
			next_label = "warm";
		}
	}
	update_pressure_label(next_label, slice_ema_ms);

	// 4. GPU chunk pumping.
	const bool has_gpu_unbuilt = cache->get_unbuilt_gpu_prewarm_count(0) > 0;
	const String gpu_slice_label = effective_gpu_slice_label(next_label, frame_ms, gpu_mild_budget, gpu_heavy_budget);
	if (pacing.background_pacing) {
		const int in_flight_chunks = cache->get_in_flight_gpu_chunk_count(0);
		if (has_gpu_unbuilt) {
			// Pipelined window with warm-streak hysteresis. Keep the step inside
			// the unbuilt gate, like the old AIMD: idle warm frames must not
			// pre-ramp the window and give a new batch a >1 starting depth.
			// The low-VRAM guardrail lives in the pure step so it is testable
			// without real hardware.
			gpu_window_chunks = step_gpu_window(gpu_window_chunks, gpu_slice_label, frame_ms,
					gpu_mild_budget, ctx->get_dedicated_vram_mb(),
					gpu_bg_window_ceiling(pacing.gpu_bg_max_window_chunks, slow_baseline_active),
					gpu_warm_streak);
			if (gpu_slice_label == "warm") {
				const uint64_t bg_budget = static_cast<uint64_t>(std::max(1, pacing.gpu_bg_budget_usec));
				// Top the window up to its depth instead of waiting for every
				// chunk to drain. in_flight_chunks counts chunks until they are
				// wrapped, so pumping cannot outrun completion reaping.
				const int to_pump = gpu_window_chunks - in_flight_chunks;
				for (int i = 0; i < to_pump; i++) {
					if (i > 0 && time != nullptr && (time->get_ticks_usec() - tick_start_usec) >= bg_budget) {
						break;
					}
					cache->pump_gpu_prewarm();
					if (time != nullptr && (time->get_ticks_usec() - tick_start_usec) >= bg_budget) {
						break;
					}
				}
			} else if (in_flight_chunks == 0 && should_pump_gpu_now(frame_ms, gpu_mild_budget, gpu_heavy_budget)) {
				// Rely on configured mild/heavy strides instead of arming a
				// pre-gate cooldown, which flipped 0 -> 1 -> 0 every frame and
				// made should_pump_gpu_now() unreachable on slow scenes.
				cache->pump_gpu_prewarm();
			}
		}
	} else {
		// Loading-screen mode always attempted a pump; pump_gpu_prewarm() is a
		// no-op when no chunk is queued, so do not gate it on the count snapshot.
		// Ramp the burst over the first 3 frames (1 -> 2 -> 4 -> max) and back off
		// on heavy frames so uncapped 3D gameplay avoids a frame-0 8-chunk stall.
		int chunk_cap = pacing.gpu_loading_max_chunks_per_frame;
		if (has_gpu_unbuilt) {
			if (frame_ms > gpu_heavy_budget) {
				chunk_cap = std::min(chunk_cap, 1);
				gpu_loading_burst_streak = 0;
			} else {
				const int ramp = (gpu_loading_burst_streak == 0) ? 1
						: ((gpu_loading_burst_streak == 1) ? 2
						: ((gpu_loading_burst_streak == 2) ? 4 : chunk_cap));
				chunk_cap = std::min(chunk_cap, ramp);
				gpu_loading_burst_streak = std::min(gpu_loading_burst_streak + 1, 3);
			}
		} else if (!cache->has_gpu_requests_in_flight(0)) {
			gpu_loading_burst_streak = 0;
		}
		const uint64_t start = time != nullptr ? time->get_ticks_usec() : 0;
		for (int i = 0; i < chunk_cap; i++) {
			cache->pump_gpu_prewarm();
			if (time != nullptr && time->get_ticks_usec() - start >= static_cast<uint64_t>(pacing.gpu_loading_budget_usec)) {
				break;
			}
		}
	}

	// 5. CPU/RAM prewarm pump with AIMD backpressure.
	const int queued_cpu = cache->get_queued_cpu_prewarm_count(0);
	if (queued_cpu > 0) {
		reap(cpu_pump_task);
		if (pacing.background_pacing) {
			if (!cpu_window_init) {
				cpu_window_items = std::clamp(cores / 2, 2, 16);
				cpu_window_bytes = std::clamp<int>(cores / 4, 1, 8) * 2 * 1024 * 1024;
				cpu_window_init = true;
			}
			const int in_flight_items = cache->get_in_flight_cpu_prewarm_count(0);
			const int64_t in_flight_bytes = cache->get_in_flight_cpu_prewarm_bytes(0);
			const bool heavy_frame = next_label == "heavy" || frame_ms > heavy_at;
			const bool did_pump = cpu_pump_cooldown_frames == 0 && cpu_pump_task == nullptr &&
					cpu_window_items > in_flight_items && cpu_window_bytes > in_flight_bytes;
			step_cpu_aimd(next_label, frame_ms, mild_at, heavy_at, cores, did_pump);
			if (cpu_pump_cooldown_frames > 0) {
				cpu_pump_cooldown_frames--;
			} else {
				const int avail_items = cpu_window_items - in_flight_items;
				const int64_t avail_bytes = cpu_window_bytes - in_flight_bytes;
				if (avail_items > 0 && avail_bytes > 0 && cpu_pump_task == nullptr) {
					dispatch(cpu_pump_task, TaskKind::CPU_PUMP, avail_items,
							std::min<int64_t>(avail_bytes, pacing.cpu_bg_max_bytes_per_call), 0);
					// Skip one frame after a heavy-frame dispatch instead of
					// before it, matching cpu_poll_cooldown_frames.
					if (heavy_frame && cpu_pump_task != nullptr) {
						cpu_pump_cooldown_frames = 1;
					}
				}
			}
		} else if (cpu_pump_task == nullptr) {
			int item_cap = 0;
			int64_t byte_cap = 0;
			step_cpu_loading_burst(queued_cpu, cache->get_in_flight_cpu_prewarm_count(0),
					frame_ms, gpu_heavy_budget, item_cap, byte_cap);
			if (item_cap > 0) {
				dispatch(cpu_pump_task, TaskKind::CPU_PUMP, item_cap, byte_cap, 0);
			}
		}
	} else if (!pacing.background_pacing && cache->get_in_flight_cpu_prewarm_count(0) == 0) {
		cpu_loading_burst_streak = 0;
	}

	// 6. Completion polling: GPU wrappers inline, CPU builds in a bounded slice.
	if (pacing.background_pacing && time != nullptr) {
		const uint64_t bg_budget = static_cast<uint64_t>(std::max(1, pacing.gpu_bg_budget_usec));
		const uint64_t elapsed = time->get_ticks_usec() - tick_start_usec;
		// Keep reaping a bounded batch even on over-budget frames. A full skip
		// wedges completion: terminal requests stop counting as in flight, but
		// the wrapper is still in s.pending, so nothing can refill the window
		// and no tag can finish. One constant-cost GPU wrap is cheap; the 1 us
		// slice keeps the old never-quite-zero bound without a large burst.
		const bool in_budget = elapsed < bg_budget;
		const int max_items = in_budget ? 8 : 1;
		const int remaining_usec = in_budget
				? static_cast<int>(std::min<uint64_t>(2000, bg_budget - elapsed))
				: 1;
		cache->poll_completed(0, max_items, remaining_usec, true);
	} else {
		cache->poll_completed(0, 32, 2000, true);
	}
	const bool reaped_cpu_poll = reap(cpu_poll_task);
	if (pacing.background_pacing && reaped_cpu_poll) {
		cpu_poll_cooldown_frames = 1;
	}
	const bool has_cpu_unbuilt = cache->get_unbuilt_cpu_prewarm_count(0) > 0;
	bool recorded_slice = false;
	if (cpu_poll_task == nullptr && has_cpu_unbuilt) {
		if (pacing.background_pacing && cpu_poll_cooldown_frames > 0) {
			cpu_poll_cooldown_frames--;
			// Wait for the next frame.
		} else {
			const bool dummy_renderer = dsgd_texture_pipeline::is_dummy_renderer();
			if (dummy_renderer) {
				cache->poll_completed(0, slice_items, 0, false);
				record_slice_stat(next_label);
				recorded_slice = true;
			} else {
				dispatch(cpu_poll_task, TaskKind::CPU_POLL, slice_items, 0, slice_usec);
				record_slice_stat(next_label);
				recorded_slice = true;
			}
		}
	}
	if (!recorded_slice && has_gpu_unbuilt) {
		record_slice_stat(gpu_slice_label);
	}
	if (!drain_reported && cpu_poll_task == nullptr && cache->get_unbuilt_prewarm_count(0) == 0) {
		drain_reported = true;
		if (pacing.slice_debug) {
			int warm_snapshot = 0;
			int mild_snapshot = 0;
			int heavy_snapshot = 0;
			{
				std::lock_guard<std::mutex> lock(slice_state_mutex);
				warm_snapshot = warm_slices;
				mild_snapshot = mild_slices;
				heavy_snapshot = heavy_slices;
			}
			UtilityFunctions::print(String("[dsgd Extension] DSRuntime prewarm drained: warm=") +
					String::num(warm_snapshot) + " mild=" + String::num(mild_snapshot) +
					" heavy=" + String::num(heavy_snapshot));
		}
	}

	// 7. Frame-time window: sample every frame, bracket only active streams.
	DSProfiler *profiler = DSProfiler::get_singleton();
	if (profiler != nullptr) {
		profiler->record_frame(p_delta);
		const bool active = p_streaming_active || ctx->has_stream_pending();
		if (active && !frame_window_open) {
			profiler->begin_load_window();
			frame_window_open = true;
		} else if (!active && frame_window_open) {
			profiler->end_load_window();
			frame_window_open = false;
		}
	}
	return pressure_label_changed;
}

} // namespace godot
