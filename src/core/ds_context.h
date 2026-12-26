// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_CONTEXT_H
#define DS_CONTEXT_H

#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/vector2i.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <cstdint>
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <list>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "ds_profiler.h"
#include "ds_request.h"
#include "../platform/platform_backend.h"

namespace godot {

class DSStreamDriver;

class DSContext : public Object {
	GDCLASS(DSContext, Object);

public:
	enum InitStatus {
		INIT_STATUS_UNINITIALIZED = 0,
		INIT_STATUS_DIRECTSTORAGE_D3D12 = 1,
		INIT_STATUS_SOFTWARE_FALLBACK = 2,
		INIT_STATUS_FAILED = 3,
	};

	// Per-codec decode route. The route names the decoder, not the buffer:
	// GPU = GPU decompression into a GPU texture; CPU = DirectStorage CPU worker
	// decompression into system memory. DEFAULT uses the tier-aware default
	// policy for that codec.
	enum CodecRoute : int {
		CODEC_ROUTE_DEFAULT = 0,
		CODEC_ROUTE_GPU = 1,
		CODEC_ROUTE_CPU = 2,
	};

	// Reasons DSResourceFormatLoader::_load_texture_payload() takes the CPU path
	// instead of DirectStorage GPU decompression. Declared here,
	// before the counters that index by it, because a data member's array bound is
	// parsed in declaration order.
	enum LoaderFallback {
		LOADER_FALLBACK_IMAGE_TEXTURE_OPT_IN,
		LOADER_FALLBACK_EMBEDDED_IN_PCK,
		LOADER_FALLBACK_GPU_DISABLED,
		LOADER_FALLBACK_PREFER_GPU_FALSE,
		LOADER_FALLBACK_LEGACY_V1,
		LOADER_FALLBACK_SUB_THREADS,
		LOADER_FALLBACK_WORKER_THREAD,
		LOADER_FALLBACK_SEPARATE_THREAD,
		LOADER_FALLBACK_NO_D3D12,
		LOADER_FALLBACK_NO_RENDERING_DEVICE,
		LOADER_FALLBACK_NO_MIPS,
		LOADER_FALLBACK_CHUNK_LAYOUT,
		LOADER_FALLBACK_QUEUE_BUDGET,
		LOADER_FALLBACK_GPU_FAILED,
		LOADER_FALLBACK_SINGLE_LAYER_ARRAY,
		LOADER_FALLBACK_ZSTD_GPU_UNAVAILABLE,
		LOADER_FALLBACK_CODEC_ROUTE_CPU,
		LOADER_FALLBACK_ZSTD_TIER2_CPU,
		LOADER_FALLBACK_COUNT
	};

private:
	static DSContext *singleton;
	static std::once_flag support_probe_once;
	static bool supported_probe_result;
	std::atomic<bool> initialized{ false };
	std::atomic<InitStatus> init_status{ INIT_STATUS_UNINITIALIZED };
	std::atomic<bool> shut_down{ false };
	// Result of the last backend shutdown drain. False means DMA may still be
	// active, so teardown must not free device resources. Atomic like its
	// neighbours: the teardown getter takes no lock.
	std::atomic<bool> last_shutdown_clean{ true };
	std::atomic<bool> prefer_gpu{ true };

	// Internal "unset" sentinel for runtime_codec_routes; never exposed in the
	// GDScript CodecRoute enum. 0 is a real explicit value (CODEC_ROUTE_DEFAULT).
	static constexpr int CODEC_ROUTE_UNSET = -1;
	// Per-codec route layers, indexed by codec slot (NONE=0, GDEFLATE=1,
	// ZSTD=2). Runtime values win over ProjectSettings configured values.
	// Both arrays are initialized explicitly in the constructor.
	std::array<std::atomic<int>, 3> runtime_codec_routes;
	std::array<std::atomic<int>, 3> configured_codec_routes;

	// Load-outcome counters, written by DSResourceFormatLoader::_load_texture_payload
	// on whichever thread performs the load (main, worker, render).
	std::atomic<uint64_t> loader_gpu_loads{ 0 };
	std::atomic<uint64_t> loader_cache_hits{ 0 };
	std::atomic<uint64_t> loader_double_loads{ 0 };
	std::array<std::atomic<uint64_t>, LOADER_FALLBACK_COUNT> loader_fallbacks{};
	std::atomic<bool> loader_thread_fallback_warned{ false };

	// Bounded diagnostic trace for recent loader GPU loads. Each entry carries the
	// prewarmed/pending state sampled at payload entry, which separates a prewarm
	// race from a cache-mode or path-key mismatch. Exposed through
	// get_loader_stats() and get_capability_report()["loader_recent_gpu_loads"].
	static constexpr std::size_t LOADER_GPU_TRACE_LIMIT = 512;
	struct LoaderGpuLoadTrace {
		uint64_t seq = 0;
		String path;
		String original_path;
		int32_t cache_mode = 0;
		bool prewarmed = false;
		bool pending = false;
		bool layered = false;
		bool main_thread = false;
		bool render_thread = false;
		uint64_t usec = 0;
	};
	mutable std::mutex loader_trace_mutex;
	std::deque<LoaderGpuLoadTrace> loader_gpu_trace;

	// Runtime override latch. Each setter latches one bit so initialize_ds_locked()
	// keeps the explicit value over ProjectSettings. reset_runtime_overrides()
	// clears the mask without changing current values; a re-init is then needed.
	// OVERRIDE_MAX_CPU_THREADS is the exception: the shared CPU budget has no
	// initialize_ds() read, so resetting that latch recomputes it immediately.
	enum RuntimeOverride : uint32_t {
		OVERRIDE_STAGING_BUFFER_SIZE_MB = 1u << 0,
		OVERRIDE_DISABLE_GPU_DECOMPRESSION = 1u << 1,
		OVERRIDE_DISABLE_GPU_DECOMPRESSION_METACOMMAND = 1u << 2,
		OVERRIDE_FORCE_DISABLE_BYPASS_IO = 1u << 3,
		OVERRIDE_FORCE_SOFTWARE_FALLBACK = 1u << 4,
		OVERRIDE_QUEUE_CAPACITY = 1u << 5,
		OVERRIDE_AUTO_TUNE_INTEGRATED_GPU = 1u << 6,
		OVERRIDE_AUTO_TUNE_LOW_VRAM_GPU = 1u << 7,
		OVERRIDE_MAX_CPU_THREADS = 1u << 8,
	};

	// Atomic: initialize_ds_locked() runs on whichever thread first needs the
	// context (main, resource-loader worker, or the enqueue path), while the
	// setters are callable from any thread. Plain scalars here were a data race;
	// every access below goes through an explicit .load()/.store().
	std::atomic<uint32_t> staging_buffer_size_mb{ 32 };
	std::atomic<bool> disable_gpu_decompression{ false };
	// Independent of the switch above: keeps GPU decompression enabled while
	// forcing the reference implementation instead of the driver's optimized
	// metacommand, so the two can be compared on the same machine.
	std::atomic<bool> disable_gpu_decompression_metacommand{ false };
	std::atomic<bool> force_disable_bypass_io{ false };
	// Forces FallbackBackend (SoftwareFallback) even when DirectStorage and a
	// D3D12 RenderingDevice are available. Read from ProjectSettings on every
	// initialize_ds(), so it takes effect on the next initialization.
	std::atomic<bool> force_software_fallback{ false };
	// Reduction-only UMA auto-tune (see initialize_ds_locked): when true and
	// the active adapter is an integrated/UMA GPU, the effective staging/queue
	// members are clamped down to the UMA caps. The requested members stay
	// untouched; set false to use configured values verbatim.
	std::atomic<bool> auto_tune_for_integrated_gpu{ true };
	// Reduction-only low-VRAM auto-tune (see initialize_ds_locked): when true
	// and the active adapter is discrete, effective staging is capped by
	// dedicated VRAM (32 MiB below 2 GiB, 64 MiB below 8 GiB). The requested
	// value is untouched. Independent of auto_tune_for_integrated_gpu, which
	// keeps its integrated/UMA scope.
	std::atomic<bool> auto_tune_for_low_vram_gpu{ true };
	// Must match the ProjectSetting default registered in register_types.cpp
	// ("dsgd_extension/queue_capacity" = 512); the setting wins at init,
	// this is only the no-setting fallback.
	std::atomic<uint16_t> queue_capacity{ 512 };
	// Source-of-truth values for the two auto-tuned fields. An explicit runtime
	// setter or a ProjectSettings load writes both of these and the effective
	// member above. Auto-tune reads these and lowers only the effective member,
	// so a later re-init can re-derive the full value on different hardware.
	std::atomic<uint32_t> requested_staging_buffer_size_mb{ 32 };
	std::atomic<uint16_t> requested_queue_capacity{ 512 };
	// Bits from RuntimeOverride, set by the explicit setters. Guarded by the
	// atomic itself; no init_mutex needed for setters or the init reader.
	std::atomic<uint32_t> runtime_override_mask{ 0 };
	// Mirrors the applied DirectStorage configuration so is_gpu_decompression_enabled()
	// stays false until a fresh initialize() after a locked-off boot.
	std::atomic<bool> backend_gpu_decompression_locked_off{ false };

	PlatformBackend *active_backend = nullptr;
	// Editor codec benchmark job state (see start_codec_benchmark()). One job
	// at a time. Every state transition (settle probe, sub-batch submission,
	// completion check, upload/free) is poll-driven and non-blocking: no call
	// takes a backend completion wait, a synchronous flush, or a sleep while
	// holding codec_benchmark_mutex. Lock order: codec_benchmark_mutex ->
	// backend_lifecycle_mutex / context_mutex / stream_mutex.
	struct CodecBenchmarkFixture {
		String path;
		int64_t mip_offset = 0;
		int64_t mip_size = 0;
		int64_t mip_uncompressed = 0;
		int64_t file_size = 0;
		bool available = false;
		// True only after every Zstd frame in this fixture passed
		// validate_file_frame() at setup; lets benchmark requests stamp
		// set_zstd_stream_prevalidated() instead of re-validating per enqueue.
		bool zstd_validated = false;
		String note;
		// Per-chunk payload table from the DSTex header. Zstd fixtures are
		// always written as several independent ~256 KiB frames, so RAM and
		// GPU legs must submit one request per chunk (the loader's chunked
		// GPU path does the same with texture row regions). Empty for
		// single-stream fixtures, which use the mip entry directly.
		std::vector<int64_t> chunk_offsets;
		std::vector<int64_t> chunk_sizes;
		std::vector<int64_t> chunk_uncompressed;
	};
	struct CodecBenchmarkLegState {
		String codec;
		String route;
		int format = 0;
		int iterations_done = 0;
		Array times_ms;
		String status = "pending";
		String error;
	};
	struct CodecBenchmarkIterationState {
		enum class Stage {
			NONE,
			BEGIN,
			SUBMIT,
			WAIT,
			FINALIZE,
		};
		Stage stage = Stage::NONE;
		String route;
		int format = 0;
		bool warmup = false;
		int frames = 0;
		int next_frame = 0;
		size_t next_chunk = 0;
		bool chunked = false;
		size_t chunk_count = 1;
		int64_t rows_per_chunk = 512;
		bool textures_created = false;
		bool upload_enabled = false;
		Vector<RID> textures;
		std::vector<PackedByteArray> completed_buffers;
		Vector<Ref<DSRequest>> sub_requests;
		std::vector<std::pair<int, size_t>> sub_indices;
		bool sub_inflight = false;
		bool sub_staged = false;
		bool any_failed = false;
		bool draining = false;
		String error;
		int64_t sub_submit_msec = 0;
		int64_t sub_deadline_msec = 0;
		int64_t abandon_deadline_msec = 0;
		uint64_t sub_submit_usec = 0;
		double io_ms = 0.0;
		double upload_ms = 0.0;
		bool fallback_started = false;
		bool fallback_submitted = false;
	};
	struct CodecBenchmarkJob {
		enum class Phase {
			IDLE,
			SETTLE,
			ITERATION,
			CANCEL_DRAIN,
			FINISHED,
		};
		bool active = false;
		bool finished = false;
		bool cancelled = false;
		int64_t id = 0;
		int payload_frames = 16;
		int iterations = 3;
		bool include_fallback = false;
		bool clean_fixtures = false;
		bool include_vram_upload = false;
		bool fixtures_reused = false;
		double fixture_settle_ms = 0.0;
		String temp_dir;
		Dictionary fingerprint;
		Array warnings;
		Array legs;
		CodecBenchmarkFixture fixtures[3];
		int leg_index = 0;
		bool warmup_done = false;
		Phase phase = Phase::IDLE;
		bool settle_probe_inflight = false;
		bool settle_probe_staged = false;
		int64_t settle_start_msec = 0;
		int64_t settle_next_probe_msec = 0;
		int64_t settle_probe_submit_msec = 0;
		uint64_t settle_probe_submit_usec = 0;
		double settle_prev_ms = 0.0;
		bool settle_has_prev = false;
		Vector<Ref<DSRequest>> settle_requests;
		CodecBenchmarkIterationState iteration;
		PlatformBackend *fallback_probe = nullptr;
		bool cancel_requested = false;
		bool cleanup_skipped = false;
		int64_t cancel_deadline_msec = 0;
	};
	CodecBenchmarkJob codec_benchmark_job;
	int64_t next_codec_benchmark_job_id = 1;
	mutable std::mutex codec_benchmark_mutex;
	// Isolated FallbackBackend probes that could not be drained on timeout,
	// cancel or shutdown. Parked for process lifetime rather than deleted while
	// a worker may still reference them.
	std::vector<PlatformBackend *> abandoned_benchmark_probes;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	int _debug_codec_benchmark_editor_host_override_for_testing = -1;
	int64_t _debug_codec_benchmark_upload_created_for_testing = 0;
	int64_t _debug_codec_benchmark_upload_freed_for_testing = 0;
#endif
	bool _codec_benchmark_setup_fixtures(const PackedByteArray &p_payload, String &r_error, bool &r_any_created);
	bool _codec_benchmark_context_idle_locked() const;
	void _codec_benchmark_begin_settle_locked();
	void _codec_benchmark_settle_step_locked();
	void _codec_benchmark_begin_iteration_locked(const String &p_route, int p_format, bool p_warmup, int p_frames);
	bool _codec_benchmark_create_iteration_textures_locked();
	void _codec_benchmark_submit_step_locked();
	void _codec_benchmark_wait_step_locked();
	void _codec_benchmark_finalize_step_locked();
	void _codec_benchmark_release_iteration_resources_locked(bool p_abandon);
	void _codec_benchmark_record_iteration_locked();
	void _codec_benchmark_clear_iteration_locked();
	bool _codec_benchmark_iteration_has_inflight_locked() const;
	bool _codec_benchmark_cancel_step_locked();
	void _codec_benchmark_abort_for_shutdown_locked();
	void _codec_benchmark_cleanup_temp_locked();
	Dictionary _codec_benchmark_snapshot_locked(const String &p_status) const;
	void _codec_benchmark_finish_locked(bool p_cancelled);
	// Owned stream coordinator. Raw pointer keeps this header free of the
	// complete DSStreamDriver type; join_stream_tasks_locked() is the sole
	// deleter and runs with stream_tick_mutex and init_mutex held.
	DSStreamDriver *stream_driver = nullptr;
	// Set when a stream task survived DSStreamDriver::shutdown()'s bounded join.
	// Process-lifetime latch: a leaked worker can still reach DSContext and the
	// preloader singletons after any re-init, so teardown must never free the
	// backend or the DSContext object once this is true. Cleared only by the
	// debug-only test seam below after the worker is observed to have exited.
	bool stream_worker_leaked = false;
	// Last pacing config requested through set_stream_pacing_config(); applied on
	// the tick thread at tick start when stream_pacing_config_pending is true.
	// The pending flags and plain request values below are guarded by init_mutex.
	Dictionary stream_pacing_config;
	bool stream_pacing_config_pending = false;
	bool stream_slice_debug = false;
	bool stream_slice_debug_pending = false;
	// One-shot request from reset_stream_slice_stats(); coalesces until next tick.
	bool stream_reset_stats_pending = false;
	// Per-stage microseconds recorded by initialize_ds_locked() for startup
	// attribution. POD so the getter can copy it under the mutex without
	// touching engine objects while holding a lock; win32_startup_timings is
	// the nested Win32Backend breakdown copied only when that backend ran.
	struct StartupTimings {
		uint64_t total_usec = 0;
		uint64_t settings_usec = 0;
		uint64_t adapter_autotune_usec = 0;
		uint64_t vram_guard_usec = 0;
		uint64_t win32_attempt_usec = 0;
		uint64_t win32_cleanup_usec = 0;
		uint64_t publish_usec = 0;
		uint64_t fallback_usec = 0;
		bool succeeded = false;
		bool recorded = false;
	};
	mutable std::mutex startup_timings_mutex;
	StartupTimings startup_timings;
	Dictionary win32_startup_timings;
	// Backends whose shutdown() could not drain: their completion thread was detached
	// and still holds `this`, so the object must never be freed. Parked here for the
	// life of the process on purpose - a deliberate leak, reported through
	// was_last_shutdown_clean() and one warning. Never cleared, never freed; DSContext
	// is the only owner, and it is the only place that publishes a backend.
	std::vector<PlatformBackend *> abandoned_backends;
	// Serializes tick_stream() with driver deletion and with other ticks.
	// Lock order: stream_tick_mutex -> init_mutex (never reversed).
	mutable std::mutex stream_tick_mutex;
	mutable std::mutex init_mutex;
	mutable std::shared_mutex backend_lifecycle_mutex;
	String initialization_path;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only seam: invoked inside initialize_ds_locked() at the point where
	// the backend used to be published (after the object exists, before its
	// initialize() runs). It exists so a test can hold that instant open and
	// read the public getters from another thread; the real window is a
	// scheduler race that cannot be produced on demand. Never bound in
	// _bind_methods().
	std::function<void()> initialization_window_hook;
	// Test-only seam consumed by flush_batch(): see
	// _debug_skip_next_flush_submission_for_testing().
	std::atomic<bool> skip_next_flush_submission{ false };
	// Test-only observation of the value computed at report finalization, which
	// is otherwise erased with the report. -1 means no GPU report finalized yet.
	std::atomic<int64_t> last_finalized_gpu_attribution{ -1 };
#endif
	bool gpu_requests_pending = false;
	uint64_t completion_fence = 0;
	mutable std::mutex context_mutex;
	static constexpr size_t MAX_EXECUTION_REPORTS = 32768;
	Dictionary request_execution_reports;
	std::unordered_map<int64_t, Ref<DSRequest>> tracked_requests;
	std::unordered_set<int64_t> pending_request_ids;
	std::list<int64_t> report_order;
	std::unordered_map<int64_t, std::list<int64_t>::iterator> report_order_map;
	int pending_request_count = 0;
	// Sync-path staged count only. pending_request_count also counts stream
	// requests whose stream flush never resets it, so idle checks must not use
	// that aggregate to decide whether a sync batch is staged.
	int pending_sync_request_count = 0;
	std::deque<int> pending_batch_request_counts;

	// Async-submit counter cache for the Win32 backend, which exposes no
	// batch counter of its own. Incremented exactly once per successful
	// submit_async() drain on Win32; the fallback path delegates to
	// FallbackBackend::get_async_batches_submitted() directly and never
	// reads this. Guarded by context_mutex. No queue merge; the sync and
	// async queues stay separate.

	uint64_t async_batches_submitted_cache = 0;

	// Async prewarm stream queue. Kept separate from the sync loader path
	// above: sync _load requests must never be stolen by the batch
	// manager's stream flush, and stream requests must never flow through
	// sync flush_batch().
	// Lock discipline: stream_mutex guards stream_queue, stream_tags and
	// next_stream_tag only. It is never held while acquiring context_mutex.
	// The single exception is count_stream_request_terminal(), which runs both
	// inside finalize_completed_reports_locked() (context_mutex held) and
	// standalone; it takes stream_mutex only, so the order is always
	// context_mutex -> stream_mutex, never reversed.
	struct StreamTagInfo {
		uint64_t tag = 0;
		int total = 0; // requests enqueued under this tag
		int completed = 0; // terminal (COMPLETED/FAILED, incl. cancelled)
		int cancelled = 0;
		bool cancel_requested = false;
		// True once the context can no longer settle this tag: the backend that
		// held its remaining requests is gone, so no completion can ever arrive.
		// is_prewarm_complete() retires an aborted tag while the progress counts
		// stay as measured.
		bool aborted = false;
		bool fixed_total = false;
	};
	mutable std::mutex stream_mutex;
	// Outermost lock for flush_stream_async() (acquired with try_to_lock before
	// backend_lifecycle_mutex / context_mutex / stream_mutex) so two threads
	// cannot interleave staging into backend batch slots concurrently.
	mutable std::mutex stream_flush_mutex;
	std::deque<Ref<DSRequest>> stream_queue; // pending, not yet submitted
	// Requests this path staged into the backend but could not submit because
	// another batch had already claimed the slot (submit_async() returned
	// false). The next flush_stream_async() retries the submit even with an
	// empty stream queue, so the final chunk of a prewarm cannot sit staged
	// forever waiting for an enqueue that will never come.
	std::atomic<int> stream_pending_submit_requests{ 0 };
	// True when the staged-for-retry requests above include a GPU destination.
	// DSRuntime uses this (paired with the queue scan in has_stream_gpu_pending)
	// to avoid dispatching a pointless worker task. It is only an optimisation:
	// the authoritative affinity check is re-derived by the executing thread at
	// the top of flush_stream_async(), so a same-frame GPU stage cannot turn a
	// worker flush into an off-render-thread GPU enqueue.
	std::atomic<bool> stream_pending_submit_has_gpu{ false };
	// C++-only: mirrors DSPreloader's background-pacing mode so the stream
	// flush can choose the tight (gameplay) or scaled (loading) request budget.
	std::atomic<bool> stream_background_pacing{ false };
	std::unordered_map<uint64_t, StreamTagInfo> stream_tags;
	uint64_t next_stream_tag = 1;

	void evict_old_reports_if_needed_locked();
	void remove_report_locked(int64_t p_request_id);
	void finalize_completed_reports_locked();
	void count_stream_request_terminal(const Ref<DSRequest> &p_request);
	bool enqueue_request_internal(Ref<DSRequest> p_request);
	// Stream-flush fast path: same validation + tracking as
	// enqueue_request_internal(), but WITHOUT the per-request
	// collect_completed_results() / finalize_completed_reports_locked()
	// maintenance. flush_stream_async() hoists both once per flush
	// (collect before submit to free batch slots, finalize after),
	// turning up to 256 O(tracked) scans per main-thread frame into one.
	bool enqueue_stream_request_internal(Ref<DSRequest> p_request, PlatformBackend::EnqueueOutcome *r_outcome = nullptr);
	// Shared validation + tracking for both enqueue paths above.
	// p_skip_maintenance=true selects the stream behavior (no per-request
	// collect/finalize); report bookkeeping is identical either way.
	bool enqueue_request_impl(Ref<DSRequest> p_request, bool p_skip_maintenance, PlatformBackend::EnqueueOutcome *r_outcome = nullptr);
	// Caller must hold backend_lifecycle_mutex (shared or exclusive). Never
	// acquires the lifecycle lock, so enqueue_request_impl can query the tier
	// while already holding its shared reader lock.
	int get_zstd_support_tier_locked() const;
	int get_compression_support_tier_locked(int p_format) const;
	bool is_gpu_decompression_enabled_for_locked(int p_format) const;
	String get_compression_queue_type(int p_format) const;

	bool initialize_ds_locked();
	void shutdown_ds_locked();
	// Caller must hold init_mutex. Joins and deletes the stream driver; returns
	// false when a payload was deliberately leaked at the join deadline.
	bool join_stream_tasks_locked();
	// p_priority < 0 selects the all-lane watermark form; >= 0 selects one lane.
	bool _wait_for_completion_sliced(int p_priority, int p_timeout_msec);

protected:
	static void _bind_methods();

public:
	static constexpr uint32_t DEFAULT_STAGING_BUFFER_SIZE_MB = 32;
	static constexpr uint32_t MIN_STAGING_BUFFER_SIZE_MB = 1;
	static constexpr uint32_t MAX_STAGING_BUFFER_SIZE_MB = 2048;
	// Staging buffer and queue capacity defaults: these stay fixed, user-overridable
	// baseline settings. Auto-tune is two independent, reduction-only policies:
	// auto_tune_for_integrated_gpu clamps an integrated/UMA adapter's effective
	// staging and queue to UMA_MAX_*; auto_tune_for_low_vram_gpu caps a discrete
	// adapter's staging by dedicated VRAM. Both leave lower user settings untouched.
	static constexpr uint16_t DEFAULT_QUEUE_CAPACITY = 512;
	static constexpr uint16_t MIN_QUEUE_CAPACITY = 128;
	static constexpr uint16_t MAX_QUEUE_CAPACITY = 8192;
	// UMA auto-tune caps (reduction-only, applied at init when
	// auto_tune_for_integrated_gpu is true on an integrated GPU).
	static constexpr uint32_t UMA_MAX_STAGING_BUFFER_SIZE_MB = 64;
	static constexpr uint16_t UMA_MAX_QUEUE_CAPACITY = 256;

	static uint32_t clamp_staging_buffer_size_mb(uint32_t p_size_mb) {
		return std::clamp<uint32_t>(p_size_mb, MIN_STAGING_BUFFER_SIZE_MB, MAX_STAGING_BUFFER_SIZE_MB);
	}
	static uint16_t clamp_queue_capacity(uint32_t p_capacity) {
		return static_cast<uint16_t>(std::clamp<uint32_t>(p_capacity, MIN_QUEUE_CAPACITY, MAX_QUEUE_CAPACITY));
	}
	// Signed boundary variants: read a project setting or a bound script argument
	// as int64_t, treat <= 0 as the documented default, then clamp in signed
	// arithmetic before narrowing. A negative value must never wrap into an
	// unsigned max and select the upper bound.
	static uint32_t clamp_staging_buffer_size_mb_signed(int64_t p_size_mb) {
		if (p_size_mb <= 0) {
			return DEFAULT_STAGING_BUFFER_SIZE_MB;
		}
		return static_cast<uint32_t>(std::clamp<int64_t>(
				p_size_mb,
				static_cast<int64_t>(MIN_STAGING_BUFFER_SIZE_MB),
				static_cast<int64_t>(MAX_STAGING_BUFFER_SIZE_MB)));
	}
	static uint16_t clamp_queue_capacity_signed(int64_t p_capacity) {
		if (p_capacity <= 0) {
			return DEFAULT_QUEUE_CAPACITY;
		}
		return static_cast<uint16_t>(std::clamp<int64_t>(
				p_capacity,
				static_cast<int64_t>(MIN_QUEUE_CAPACITY),
				static_cast<int64_t>(MAX_QUEUE_CAPACITY)));
	}

	// Reduction-only staging cap (MiB) for DISCRETE adapters by dedicated VRAM;
	// 0 means "no cap". The caller applies it only when the adapter is available
	// and not integrated. 64 MiB still fits the largest common request (a
	// 4096x4096 RGBA8 mip), so the cap never turns a previously working 4K asset
	// into a load failure on a tier that can render one.
	static uint32_t low_vram_staging_cap_mb(int64_t p_dedicated_vram_mb) {
		if (p_dedicated_vram_mb <= 0) {
			return 0;
		}
		if (p_dedicated_vram_mb < 2048) {
			return 32;
		}
		// DXGI-safe 8 GiB boundary: real 8 GiB cards report ~7900-8060 MiB
		// (just like a 4 GiB card reports 4004), so 7168 keeps them uncapped.
		if (p_dedicated_vram_mb < 7168) {
			return 64;
		}
		return 0;
	}

	static DSContext *get_singleton();

	DSContext();
	~DSContext();

	bool is_supported() const;
	bool is_d3d12_backend() const;
	bool is_initialized() const;
	InitStatus get_init_status() const;
	String get_active_backend_name() const;
	bool is_gpu_decompression_available() const;
	bool is_gpu_decompression_enabled() const;
	void set_prefer_gpu(bool p_prefer_gpu);
	bool get_prefer_gpu() const;
	// Explicit per-codec decode route (GPU vs CPU). Runtime explicit values
	// win over ProjectSettings, which win over CODEC_ROUTE_DEFAULT. Route
	// changes affect subsequent submissions.
	Error set_codec_route(int p_compression_format, int p_route);
	int get_codec_route(int p_compression_format) const;
	// Clears one codec slot back to unset so ProjectSettings applies again.
	Error clear_codec_route(int p_compression_format);
	// Clears all runtime explicit routes; ProjectSettings values still apply.
	void clear_codec_routes();
	// Resolved route after context-wide gates: never DEFAULT for a valid
	// format, always GPU or CPU.
	int get_effective_codec_route(int p_compression_format) const;
	// C++-only: context-wide check whether a GPU route may be taken for the
	// codec (initialized D3D12 backend plus per-codec GPU gate).
	bool is_gpu_route_available_for(int p_compression_format) const;
	// C++ helper for prewarm/loader: resolves tier-aware default and explicit
	// overrides. Returns CPU whenever the session prefer_gpu flag is false.
	// Otherwise returns GPU when explicitly routed to GPU and allowed,
	// CPU when routed/blocked/defaulted to CPU, and DEFAULT when default
	// behavior should proceed with caller-specific gates (auto-tune/loader).
	int resolve_codec_route_for_payload(int p_compression_format, bool p_context_allows_gpu) const;
	int get_gpu_decompression_support_tier() const;
	// Legacy Zstd queue-family support tier. 0 = absent/unsupported,
	// 1 = CPU fallback, 2 = GPU fallback, 3 = GPU optimized. FallbackBackend
	// has no Zstd queue family and therefore reports 0; use
	// get_compression_support_tier(DSRequest::COMPRESSION_ZSTD) for the
	// codec execution tier across any backend.
	int get_zstd_support_tier() const;
	// Canonical per-codec execution tier (capability only): 0 = unsupported or
	// context not initialized, 1 = CPU fallback, 2 = GPU fallback,
	// 3 = GPU optimized. Accepts DSRequest::CompressionFormat values; NONE and
	// unknown formats return 0.
	int get_compression_support_tier(int p_format) const;
	// True when the codec's GPU path is both supported and enabled by policy
	// and settings. Legacy is_gpu_decompression_enabled() stays GDeflate-only.
	bool is_gpu_decompression_enabled_for(int p_format) const;
	// C++-only: true when ZSTD requests may be submitted to the active backend.
	// SoftwareFallback decodes Zstd through its own CPU request path, so it is
	// allowed. Win32DirectStorage requires an initialized D3D12 backend with
	// GPU decompression enabled, Zstd tier >= 2, and
	// dsgd_extension/use_gpu_zstd_decompression enabled.
	bool is_zstd_request_path_allowed() const;
	String get_gpu_decompression_queue_type() const;
	bool is_gpu_decompression_optimized() const;
	// DXGI identity of the exact D3D12 adapter Godot runs on (matched by
	// adapter LUID, so multi-GPU reports the right device). Keys:
	// available, adapter_name, adapter_vendor, vendor_id, device_id,
	// dedicated_vram_mb, shared_system_mb, software_adapter,
	// is_uma, is_cache_coherent_uma, integrated_gpu_guess.
	Dictionary get_gpu_adapter_info() const;
	// Read-only diagnostic snapshot of the process VRAM budget for the adapter
	// Godot runs on, via DXGI IDXGIAdapter3::QueryVideoMemoryInfo. Keys:
	// available (bool), current_usage, budget, non_local_usage,
	// non_local_budget (all int64 bytes). available is false off Windows,
	// without an active D3D12 device, or when the query fails (all values 0).
	// Stateless per call and not intended for per-frame polling.
	Dictionary get_vram_budget_info() const;
	// Hardware/heuristic verdict: true when D3D12 reports UMA (unified memory
	// architecture) or the adapter reports <1 GiB dedicated VRAM.
	bool is_integrated_gpu() const;
	// C++-only: dedicated VRAM in MiB from the cached D3D12 adapter probe
	// (0 when unavailable/non-Windows). Used by the GPU callback byte budget.
	int64_t get_dedicated_vram_mb() const;
	// Direct D3D12 hardware query: true when D3D12_FEATURE_ARCHITECTURE1
	// reports UMA == TRUE (shared system memory architecture).
	bool is_uma() const;
	Dictionary get_capability_report() const;
	// Editor benchmark probe: measures codec decompression routes (GPU
	// texture vs DirectStorage RAM/CPU vs an isolated SoftwareFallback) on
	// generated .dstex fixtures without touching routing, caches, or
	// ProjectSettings. One job at a time; poll_codec_benchmark() advances
	// one leg iteration per call and is meant to be driven from an editor
	// _process loop. Returns a job id > 0, or 0 when unavailable or busy
	// (another job running, or stream/prewarm work in flight).
	int64_t start_codec_benchmark(const Dictionary &p_options = Dictionary());
	Dictionary poll_codec_benchmark(int64_t p_job_id);
	void cancel_codec_benchmark(int64_t p_job_id);
	// Per-stage microseconds recorded by the most recent initialize_ds_locked()
	// call (all values int64; total/settings/adapter_autotune/vram_guard/
	// win32_attempt/win32_cleanup/publish/fallback plus succeeded bool). When
	// the Win32 backend was attempted, [code]win32[/code] holds its nested
	// Win32Backend breakdown: total, renderer_gate, preflight, drive_probe,
	// runtime_load, config, factory, staging_setup, queue_setup, thread_start,
	// ready_log and succeeded. Empty before the first initialization.
	Dictionary get_startup_timings() const;
	// Resource-loader load-outcome counters. The loader records
	// every texture load so the capability report can distinguish "the GPU path is
	// configured" from "the GPU path is configured but this load took the CPU
	// fallback". Process-lifetime atomics with no reset API: read deltas around a
	// scene load rather than absolute values, since other loads move them too.
	// Records one completed GPU-path texture load. p_prewarmed and p_pending are
	// the prewarm state sampled when the payload loader started, so diagnostics
	// can tell whether the fallback raced the prewarm or missed by cache/path key.
	void note_loader_gpu_load(const String &p_path, const String &p_original_path = String(), int32_t p_cache_mode = 0, bool p_prewarmed = false, bool p_pending = false, bool p_layered = false);
	void note_loader_cache_hit();
	// A texture path that was prewarmed in this session fell through the cache /
	// pending-awaited fast path and was read again by the loader.
	void note_loader_double_load();
	// One `push_warning` per process (outside the editor) when the reason is a
	// thread-affinity fallback (worker thread or Separate render thread): that is
	// the only fallback a user can act on, and every other reason stays at print_verbose.
	void note_loader_cpu_fallback(LoaderFallback p_reason, const String &p_path = String());
	// Snapshot of the same counters without the GPU/adapter queries
	// get_capability_report() performs. Keys: loader_gpu_loads, loader_cache_hits
	// (alias loader_hits), loader_double_loads, loader_cpu_fallbacks
	// (reason -> count), and loader_recent_gpu_loads (bounded Array of recent
	// GPU-path load records, newest last). Not bound to script: the capability
	// report carries the same values for GDScript consumers.
	Dictionary get_loader_stats() const;
	// Installed-runtime identity and feature probes without the GPU queries in
	// get_capability_report(). Returns {} off Windows.
	Dictionary get_runtime_info() const;
	Dictionary get_request_execution_report(Ref<DSRequest> p_request) const;
	DSRequest::DSDestinationType get_actual_destination_type(Ref<DSRequest> p_request) const;
	String get_actual_backend(Ref<DSRequest> p_request) const;
	bool was_gpu_decompression_used(Ref<DSRequest> p_request) const;

	bool is_current_drive_supported() const;
	bool is_path_supported(const String &p_path) const;
	Dictionary get_drive_info(const String &p_path = "res://") const;

	bool initialize_ds();
	Error initialize_ds_for_path(const String &p_path);
	void shutdown_ds();
	// Join the stream coordinator's native tasks without touching the backend.
	// Module teardown calls this before freeing any singleton those tasks use.
	bool join_stream_tasks();

	// False when the last shutdown_ds() could not drain in-flight GPU work.
	// Teardown code uses this to decide whether device RIDs are safe to free.
	bool was_last_shutdown_clean() const { return last_shutdown_clean.load(); }

	bool enqueue_request(Ref<DSRequest> p_request, bool p_from_stream = false);
	int get_pending_request_count() const;
	void flush_batch();
	Error flush_batch_async();
	Error flush_stream_async();
	bool has_stream_pending() const;
	bool has_stream_gpu_pending() const;
	int get_stream_pending_count() const;
	uint64_t prewarm_async(const PackedStringArray &p_paths);
	bool is_prewarm_complete(uint64_t p_tag) const;
	Vector2i get_prewarm_progress(uint64_t p_tag) const;
	void set_prewarm_total(uint64_t p_tag, int p_total);
	void count_stream_terminal_failure(uint64_t p_tag);
	void cancel_prewarm(uint64_t p_tag);
	bool is_tag_cancelled(uint64_t p_tag) const;
	bool is_resource_in_flight(const RID &p_rid) const;
	bool is_batch_complete() const;
	void set_stream_background_pacing(bool p_enabled);
	bool is_stream_background_pacing() const;
	// C++ stream coordinator. The driver is created on first use; ticks are
	// serialized, and shutdown_ds()/join_stream_tasks() wait for an in-flight
	// tick before deleting the driver.
	bool tick_stream(double p_delta, bool p_streaming_active);
	DSStreamDriver *get_stream_driver() const { return stream_driver; }
	Dictionary get_stream_slice_stats() const;
	// Scalar edge getters: the GDScript shell calls these only when tick_stream()
	// reports a pressure-label transition, so idle frames allocate no Dictionary.
	// All stream forwarding getters serialize with init_mutex and the driver's
	// published slice state; setters stage requests consumed at tick start.
	String get_stream_pressure_label() const;
	double get_stream_slice_ema_ms() const;
	void set_stream_pacing_config(const Dictionary &p_config);
	Dictionary get_stream_pacing_config() const;
	void set_stream_slice_debug(bool p_enabled);
	bool is_stream_slice_debug() const;
	void reset_stream_slice_stats();
	// Stage 1 native scene-prewarm prep, owned by DSPreloader.
	int64_t queue_scene_prep(int64_t p_scene_tag, const PackedStringArray &p_paths,
			int p_chunk_size, bool p_prefer_gpu, int64_t p_max_chunk_bytes, bool p_paced_cpu,
			const String &p_scene_path = String());
	Array take_completed_scene_preps();
	void cancel_scene_prep(int64_t p_scene_tag);
	bool has_pending_results() const;
	// True when a completed batch is waiting to be harvested, independent of
	// whether a sibling batch is still in flight. Lets callers reclaim a finished
	// slot without waiting for the whole backend to drain.
	bool has_harvestable_results() const;
	void collect_completed_results();
	uint64_t get_completion_fence() const;
	bool wait_for_completion(int p_timeout_msec);
	bool wait_for_priority_completion(int p_priority, int p_timeout_msec);
	void cancel_requests_with_tag(uint64_t p_tag);
	RID create_destination_texture(const Ref<RDTextureFormat> &p_format, const Ref<RDTextureView> &p_view = Ref<RDTextureView>());
	// GDScript-visible batching counters. No queue merge; the sync and async
	// queues stay separate.
	uint64_t get_async_batches_submitted() const;
	uint64_t get_in_flight_async_batch_count() const;

	// Settings getters/setters
	void set_staging_buffer_size_mb(int64_t p_size_mb);
	uint32_t get_staging_buffer_size_mb() const;

	void set_disable_gpu_decompression(bool p_disable);
	bool get_disable_gpu_decompression() const;

	void set_disable_gpu_decompression_metacommand(bool p_disable);
	bool get_disable_gpu_decompression_metacommand() const;

	void set_force_disable_bypass_io(bool p_disable);
	bool get_force_disable_bypass_io() const;

	void set_force_software_fallback(bool p_force);
	bool get_force_software_fallback() const;

	void set_auto_tune_for_integrated_gpu(bool p_enable);
	bool get_auto_tune_for_integrated_gpu() const;

	void set_auto_tune_for_low_vram_gpu(bool p_enable);
	bool get_auto_tune_for_low_vram_gpu() const;

	void set_queue_capacity(int64_t p_capacity);
	uint16_t get_queue_capacity() const;

	// Live process-wide CPU budget. 0 restores auto; 1..32 is clamped by the
	// worker-pool capacity. Immediate for prewarm/GDeflate/fallback dispatch,
	// next initialize_ds() for the Win32 SDK and FallbackBackend thread count.
	void set_max_cpu_threads(int p_threads);
	int get_max_cpu_threads() const;

	// Clears the explicit-setter latch so the next initialize_ds() reads
	// ProjectSettings again. Does not change current values immediately,
	// except that max_cpu_threads is recomputed at once (see the header note).
	void reset_runtime_overrides();

	// C++-only: called by Win32Backend when a fresh DirectStorage instance is
	// configured, so a cached capability result from the old instance is not
	// reused. Never bound in _bind_methods().
	static void clear_gpu_decompression_support_cache();

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only seam: installs (or clears, with an empty function) the hook that
	// initialize_ds_locked() fires at the publication point. Never bound in
	// _bind_methods().
	void _debug_set_initialization_window_hook_for_testing(const std::function<void()> &p_hook);
	// Test-only seam: true when the four configuration fields are declared as
	// std::atomic. A compile-time type probe, not a runtime observation: this
	// pins the structural half of the invariant that no runtime oracle in this
	// toolchain (no ThreadSanitizer: MSVC plus prebuilt DirectStorage and
	// godot-cpp binaries) can observe. Never bound in _bind_methods().
	bool _debug_config_fields_are_atomic_for_testing() const;
	// Test-only seam: pins the Win32 backend's per-queue completion counters so a
	// fence wait can be stalled on demand (a genuinely never-retiring DMA would
	// need a wedged device). Forwards to
	// Win32Backend::_debug_set_queue_fence_counters_for_testing() under the
	// lifecycle reader lock; a no-op when the backend is not Win32 or the context
	// is down. Every queue must be reset to (0, 0) before shutdown_ds(): a pinned
	// counter above what the real fence will reach makes drain_all_queues() spend
	// its whole budget. Never bound in _bind_methods().
	void _debug_set_backend_fence_counters_for_testing(int p_queue_index, uint64_t p_completion_value, uint64_t p_completed_value);
	// Test-only seam: make the NEXT flush_batch() skip its submit call, leaving the
	// staged batch in the backend slot while the pending counters are cleared
	// exactly as in production. Reproduces the state submit_batch() leaves behind
	// on any of its three pre-submit early returns (not accepting requests,
	// predecessor not retired, no free slot) - the RID stays reachable from the
	// slot, which is what a failed GPU upload must not hand to an inline free.
	// One-shot: consumed by the first flush. Never bound in _bind_methods().
	void _debug_skip_next_flush_submission_for_testing();
	// Test-only observation of the final GPU-decompression attribution for the
	// most recent finalized report. Never bound in _bind_methods().
	int64_t _debug_last_finalized_gpu_attribution_for_testing() const;
	// Test-only observation counts: one-shot re-enable warning and support-cache
	// resets. Never bound in _bind_methods().
	int64_t _get_live_gpu_reenable_warning_count_for_testing() const;
	int64_t _get_gpu_decompression_support_cache_reset_count_for_testing() const;
	// Test-only seam: clears the one-shot live-re-enable warning latch so a later
	// case in the same process can observe the warning again. Never bound in
	// _bind_methods().
	void _debug_reset_gpu_reenable_warning_for_testing();
	// Test-only seam: forces the active Win32 backend's recorded "configured GPU
	// off" flag when the one-shot SDK config is already live and cannot be
	// re-applied. A no-op off Windows. Never bound in _bind_methods().
	void _debug_set_gpu_decompression_config_locked_off_for_testing(bool p_value);
	// Test-only seam: overrides get_zstd_support_tier() with p_tier while >= 0
	// (0 absent, 1 CPU fallback, 2 GPU fallback, 3 GPU optimized). Pass -1 to
	// restore the live backend query. Never bound in _bind_methods().
	void _debug_set_zstd_support_tier_override_for_testing(int p_tier);
	// Test-only observation: count public get_zstd_support_tier() calls so a
	// regression that re-enters the public locking getter from the enqueue
	// path (while already holding the lifecycle reader lock) is caught without
	// constructing a real deadlock. Never bound in _bind_methods().
	void _debug_reset_zstd_tier_public_lock_calls_for_testing();
	int64_t _debug_zstd_tier_public_lock_calls_for_testing() const;
	// Test-only seam: forces the shared Zstd request path gate closed without
	// needing a misconfigured Win32 backend, so prewarm/loader skip behavior is
	// testable on a headless FallbackBackend host. Never bound in _bind_methods().
	void _debug_set_zstd_request_path_disallowed_for_testing(bool p_disallowed);
	// Test-only observation: count ZSTD requests that reached the backend
	// enqueue call. Never bound in _bind_methods().
	void _debug_reset_zstd_enqueue_request_count_for_testing();
	int64_t _debug_zstd_enqueue_request_count_for_testing() const;
	// Test-only observation: count accepted DESTINATION_MEMORY requests across
	// all codecs. Never bound in _bind_methods().
	void _debug_reset_memory_enqueue_request_count_for_testing();
	int64_t _debug_memory_enqueue_request_count_for_testing() const;
	// Test-only seam: overrides the editor-hint gate for codec benchmark
	// target_dir validation (-1 = real Engine::is_editor_hint(), 0 = non-editor,
	// 1 = editor). Never bound in _bind_methods().
	void _debug_set_codec_benchmark_editor_host_override_for_testing(int p_value);
	// Test-only observation: CPU-upload benchmark probe textures created and
	// freed. Never bound in _bind_methods().
	void _debug_reset_codec_benchmark_upload_rid_counts_for_testing();
	int64_t _debug_codec_benchmark_upload_rids_created_for_testing() const;
	int64_t _debug_codec_benchmark_upload_rids_freed_for_testing() const;
	// Test-only seam: number of backends deliberately left unreleased because a drain
	// timeout detached their completion thread. Never bound in _bind_methods().
	int _debug_abandoned_backend_count_for_testing() const;
	// Test-only: clear the process-lifetime stream worker leak latch after a
	// test has observed active tasks return to zero. Never bound.
	void _debug_reset_stream_worker_leak_for_testing();
	// Test-only: override the adapter classification consumed by the auto-tune
	// block in initialize_ds_locked(), so the integrated/low-VRAM clamp branches
	// can be exercised without a physical adapter. Never bound.
	void _debug_set_autotune_adapter_for_testing(bool p_available, bool p_integrated, int64_t p_dedicated_vram_mb);
	void _debug_clear_autotune_adapter_for_testing();
	// Test-only seam: sets stream_pending_submit_requests directly to reproduce
	// an ERR_BUSY retry with an empty stream_queue. Never bound in _bind_methods().
	void _debug_set_stream_pending_submit_requests_for_testing(int p_count) {
		stream_pending_submit_requests.store(p_count, std::memory_order_release);
	}
	// Companion seam for has_stream_gpu_pending(): forces the staged-for-retry
	// GPU flag without needing a real submit_async() slot conflict.
	void _debug_set_stream_pending_submit_has_gpu_for_testing(bool p_value) {
		stream_pending_submit_has_gpu.store(p_value, std::memory_order_release);
	}
#endif
};

} // namespace godot

VARIANT_ENUM_CAST(DSContext::InitStatus);
VARIANT_ENUM_CAST(DSContext::CodecRoute);

#endif // DS_CONTEXT_H
