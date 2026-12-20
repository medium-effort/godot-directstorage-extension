// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_STREAM_DRIVER_H
#define DS_STREAM_DRIVER_H

#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace godot {

// Mirrors the ten live-tunable DSRuntime pacing keys plus the two mode flags.
// Defaults are the BALANCED preset values from ds_runtime.gd.
struct DSStreamPacingConfig {
	int gpu_loading_max_chunks_per_frame = 8;
	int gpu_loading_budget_usec = 5000;
	int gpu_bg_max_window_chunks = 4;
	int gpu_bg_budget_usec = 2000;
	int64_t gpu_bg_default_chunk_bytes = 2 * 1024 * 1024;
	int gpu_pump_stride_mild = 3;
	int gpu_pump_stride_heavy = 8;
	int cpu_bg_max_items = 32;
	int64_t cpu_bg_max_bytes = 32 * 1024 * 1024;
	int64_t cpu_bg_max_bytes_per_call = 16 * 1024 * 1024;
	bool background_pacing = false;
	bool slice_debug = false;
};

// Adaptive slice thresholds for one tick. Pure result of compute_thresholds_for().
struct DSStreamThresholds {
	double mild_at = 20.0;
	double heavy_at = 45.0;
	double warm_at = 10.0;
	double gpu_mild_budget = 16.6;
	double gpu_heavy_budget = 33.3;
};

// Per-frame stream coordinator. Owned by DSContext, which creates it lazily on
// the first tick_stream() and joins every native task before backend teardown.
// This class is deliberately not ClassDB-bound: the thin DSRuntime autoload
// reaches it through DSContext forwarding methods, and native tests call it
// directly.
class DSStreamDriver {
public:
	DSStreamDriver();
	~DSStreamDriver();

	// Returns true only on frames where the pressure label changed, so the
	// GDScript shell can emit its signal without allocating a Dictionary.
	bool tick(double p_delta, bool p_streaming_active);
	// Returns false when a payload had to be deliberately leaked because its
	// worker was still inside it at the join deadline.
	bool shutdown();
	void reset_stats();

	const DSStreamPacingConfig &get_pacing() const { return pacing; }
	void set_pacing(const DSStreamPacingConfig &p_config) { pacing = p_config; }
	void set_background_pacing(bool p_enabled);
	void set_slice_debug(bool p_enabled) { pacing.slice_debug = p_enabled; }
	bool is_slice_debug() const { return pacing.slice_debug; }
	// Applies the ten known pacing keys, clamping each to the ranges in ds_runtime.gd;
	// unknown keys are ignored and absent keys keep their current values.
	void apply_pacing_config(const Dictionary &p_config);
	Dictionary get_pacing_config() const;

	// Pure state arithmetic, kept public so gdextest can assert the same
	// transitions the GUT suite used to assert in GDScript.
	static String effective_gpu_slice_label(const String &p_label, double p_frame_ms,
			double p_mild_budget_ms, double p_heavy_budget_ms);
	// Consecutive warm frames required before the background GPU window steps up.
	static constexpr int GPU_WARM_STREAK_STEP_FRAMES = 6;
	// Background GPU window step with warm-streak hysteresis. Returns the next
	// window depth and advances r_streak in place. Pure so gdextest can pin the
	// transitions without a device, a RenderingDevice or a real VRAM query.
	static int step_gpu_window(int p_current_window, const String &p_label, double p_frame_ms,
			double p_mild_budget_ms, int64_t p_dedicated_vram_mb,
			int p_max_window, int &r_streak);
	// Pure threshold computation shared by tick() and gdextest. The slow branch
	// runs only when both p_slow_baseline and p_baseline_init are true.
	static DSStreamThresholds compute_thresholds_for(bool p_background_pacing, bool p_frame_capped,
			bool p_slow_baseline, bool p_baseline_init, double p_baseline_ema_ms, double p_target_ms);
	// Enter slow-baseline pacing above target * 1.05; exit at or below target.
	static bool update_slow_baseline_active(bool p_current, bool p_baseline_init,
			double p_baseline_ema_ms, double p_target_ms);
	// Slow-baseline scenes cap the background GPU window at 2 chunks.
	static int gpu_bg_window_ceiling(int p_configured_max_window, bool p_slow_baseline);
	// Scales configured mild/heavy GPU pump strides toward the 16.6 ms reference
	// frame time on slow baselines. Pure so gdextest can pin the formula.
	static int effective_gpu_pump_stride(int p_configured_stride, bool p_slow_baseline,
			bool p_baseline_init, double p_baseline_ema_ms);
	bool should_pump_gpu_now(double p_frame_ms, double p_mild_budget_ms, double p_heavy_budget_ms);
	void step_cpu_aimd(const String &p_label, double p_frame_ms, double p_mild_at,
			double p_heavy_at, int p_cores, bool p_did_pump);
	/// Ramp CPU loading-mode bursts across the first 3 warm frames and back off on heavy frames.
	void step_cpu_loading_burst(int p_queued_cpu, int p_in_flight_items,
			double p_frame_ms, double p_heavy_budget_ms, int &r_item_cap, int64_t &r_byte_cap);

	Dictionary get_slice_stats() const;
	int get_warm_slices() const;
	int get_mild_slices() const;
	int get_heavy_slices() const;
	String get_slice_label() const;
	double get_slice_ema_ms() const;
	int get_smooth_streak() const { return smooth_streak; }
	int get_cpu_pump_cooldown_frames() const { return cpu_pump_cooldown_frames; }
	int get_cpu_poll_cooldown_frames() const { return cpu_poll_cooldown_frames; }
	double get_baseline_ema_ms() const;
	bool get_slow_baseline_active() const { return slow_baseline_active; }
	int get_cpu_window_items() const { return cpu_window_items; }
	int64_t get_cpu_window_bytes() const { return cpu_window_bytes; }
	int get_cpu_loading_burst_streak() const { return cpu_loading_burst_streak; }
	int get_gpu_window_chunks() const { return gpu_window_chunks; }
	int get_gpu_warm_streak() const { return gpu_warm_streak; }
	int get_active_task_count() const;

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// C++-only test seam, never bound: lets gdextest seed the AIMD warm streak
	// without driving frames. Mirrors the GUT cases moved out of ds_runtime.gd.
	void _debug_set_aimd_state_for_testing(int p_streak, int p_items, int64_t p_bytes) {
		smooth_streak = p_streak;
		cpu_window_items = p_items;
		cpu_window_bytes = p_bytes;
	}

	// Probe-only seams: arm a bounded worker gate, dispatch a direct CPU_POLL
	// payload into this driver, and read the shared probe counters. Never bound.
	void _debug_arm_task_gate_for_testing(int p_hold_ms);
	static void _debug_release_task_gate_for_testing();
	void _debug_dispatch_cpu_poll_for_testing(int p_items, int p_usec);
	static int _debug_active_execute_tasks_for_testing();
	static bool _debug_last_shutdown_leaked_for_testing();
	static void _debug_reset_shutdown_probe_for_testing();

	// C++-only tick gate: parks a tick just after it reads the pacing mode so a
	// second thread can attempt a mode toggle while that tick is in flight.
	// Never bound; compiled out of release with the rest of this block.
	static void _debug_arm_tick_gate_for_testing();
	static bool _debug_wait_tick_gate_entered_for_testing(int p_timeout_ms);
	static void _debug_release_tick_gate_for_testing();
	static void _debug_clear_tick_gate_for_testing();
#endif

private:
	enum class TaskKind {
		STREAM_FLUSH,
		CPU_PUMP,
		CPU_POLL,
	};

	struct TaskPayload {
		TaskKind kind = TaskKind::STREAM_FLUSH;
		// Shared with the driver so a late worker never dereferences a destroyed driver.
		std::shared_ptr<std::atomic<bool>> shutting_down;
		int items = 0;
		int64_t bytes = 0;
		int usec = 0;
		int64_t id = -1;
		std::atomic<bool> done{ false };
	};

	static void task_entry(void *p_userdata);
	static void execute_task(TaskPayload *p_task);
	static bool is_frame_capped();
	static double target_frame_ms();
	void dispatch(TaskPayload *&r_slot, TaskKind p_kind, int p_items, int64_t p_bytes, int p_usec);
	bool reap(TaskPayload *&r_slot);
	void update_pressure_label(const String &p_label, double p_ema_ms);
	void record_slice_stat(const String &p_label);
	void compute_thresholds(double &r_mild_at, double &r_heavy_at, double &r_warm_at,
			double &r_gpu_mild_budget, double &r_gpu_heavy_budget) const;

	DSStreamPacingConfig pacing;

	// Guards only the published slice model below (label, frame-time EMAs,
	// slice counters) so getters can read from any thread. The tick thread is
	// the sole writer of tick state and takes this lock only for those exposed
	// fields, never across engine, cache, or worker-dispatch calls.
	mutable std::mutex slice_state_mutex;

	double slice_ema_ms = 0.0;
	bool slice_ema_init = false;
	double baseline_ema_ms = 0.0;
	bool baseline_init = false;
	// Tick-thread-only hysteresis latch derived from baseline_ema_ms vs target.
	bool slow_baseline_active = false;
	int smooth_streak = 2;
	String slice_label = "warm";
	bool pressure_label_changed = false;
	int warm_slices = 0;
	int mild_slices = 0;
	int heavy_slices = 0;
	bool drain_reported = true;

	int gpu_window_chunks = 1;
	int gpu_warm_streak = 0;
	int gpu_pump_frames_since = 0;
	int gpu_loading_burst_streak = 0;

	bool cpu_window_init = false;
	int cpu_window_items = 4;
	int64_t cpu_window_bytes = 4 * 1024 * 1024;
	int cpu_pump_cooldown_frames = 0;
	int cpu_poll_cooldown_frames = 0;
	int cpu_loading_burst_streak = 0;

	TaskPayload *stream_flush_task = nullptr;
	TaskPayload *cpu_pump_task = nullptr;
	TaskPayload *cpu_poll_task = nullptr;

	std::shared_ptr<std::atomic<bool>> shutting_down = std::make_shared<std::atomic<bool>>(false);
	bool frame_window_open = false;
};

} // namespace godot

#endif // DS_STREAM_DRIVER_H
