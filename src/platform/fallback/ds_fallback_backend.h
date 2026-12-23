// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_FALLBACK_BACKEND_H
#define DS_FALLBACK_BACKEND_H

#include "../platform_backend.h"
#include "../../core/ds_stop_signal.h"
#include <godot_cpp/templates/vector.hpp>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace godot {

class FallbackBackend : public PlatformBackend {
public:
	// Per-batch tag + request-count accounting for the async path. Mirrors
	// the Win32 backend's progress contract so
	// DSContext::get_prewarm_progress(tag) converges: every submitted async
	// request reaches a finished status (COMPLETED/FAILED), including
	// requests cancelled after submit (marked FAILED, buffers dropped,
	// never written). Lock discipline: batch_mutex guards everything
	// below except the atomics; it is never held across process_request() I/O.
	struct AsyncBatchInfo {
		uint64_t batch_id = 0;
		size_t total_requests = 0;
		size_t remaining_requests = 0;
		std::unordered_map<uint64_t, size_t> per_tag_counts;
		// Profiler parity with Win32Backend::BatchMetadata. Plain data only:
		// these live under batch_mutex and are copied out before any Godot call.
		uint64_t compressed_bytes = 0;
		uint64_t uncompressed_bytes = 0;
		uint64_t start_time_us = 0;
		int request_count = 0;
		bool had_failure = false;
	};

	// Snapshot taken under batch_mutex at the instant a batch finishes and
	// handed to report_batch_metrics() after the lock is released (Q46).
	struct BatchMetrics {
		uint64_t compressed_bytes = 0;
		uint64_t uncompressed_bytes = 0;
		uint64_t start_time_us = 0;
		int request_count = 0;
		int error_state = 0;
	};

private:
	struct QueuedRequest {
		Ref<DSRequest> request;
		uint64_t batch_id = 0;
	};
	struct WorkerScratch;

	static constexpr size_t MAX_COMPLETED_BATCHES = 64;
	static constexpr size_t MAX_CANCELLED_TAGS = 1024;

	Vector<Ref<DSRequest>> pending_requests;
	uint32_t num_workers = 4;
	std::deque<QueuedRequest> request_queue;
	std::deque<AsyncBatchInfo> in_flight_batch_infos;
	std::deque<AsyncBatchInfo> completed_batch_infos;
	uint64_t next_async_batch_id = 1;
	uint64_t async_batches_submitted = 0;
	// Tags cancelled via cancel_requests_with_tag(). Lets workers drop a
	// request that was already popped from request_queue (mid-processing
	// race) before it writes destination buffers. Tags are context-global
	// monotonic (never reused), so membership never goes stale; bounded with
	// best-effort eviction (status checks still cover queued requests).
	std::unordered_set<uint64_t> cancelled_tags;
	std::vector<std::thread> worker_threads;
	std::atomic<bool> batch_in_flight{false};
	size_t active_workers = 0;
	// active_workers tracks workers currently executing popped requests
	// (queue empty but work ongoing). Keeps batch_in_flight/is_batch_complete
	// honest when cancel drains the queue mid-processing.
	mutable std::mutex batch_mutex;
	// Owns the stop flag and the CV the workers wait on. The flag is private to
	// StopSignal and its only writer takes batch_mutex, so a shutdown stop can
	// never be published outside the mutex that guards the wait predicate.
	StopSignal stop_signal{batch_mutex};

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only observations of the per-worker input-handle cache. Workers own
	// their scratch, so both are atomics; relaxed ordering is enough because no
	// decision in the engine depends on them. Never bound in _bind_methods().
	std::atomic<size_t> worker_file_cache_entries{0};
	std::atomic<uint64_t> worker_file_cache_inserts{0};
#endif

	void worker_thread_func();
	// Drops every FileAccess cached in one worker's scratch. Closing a handle is a
	// kernel call, so callers must not hold batch_mutex. Also keeps the debug-only
	// handle count honest.
	void clear_worker_file_cache(WorkerScratch &r_scratch);
	// Returns true when this request completed its batch; r_completed then holds
	// the profiler snapshot. Caller must report it AFTER releasing batch_mutex.
	bool finish_batch_request_locked(uint64_t p_batch_id, const Ref<DSRequest> &p_request, BatchMetrics &r_completed);
	// Pairs ds_profiler_set_batch_metrics() with DSProfiler::record_workload().
	// The metrics bridge uses a thread_local pending slot, so both calls must
	// run on the same thread (the one that observed the batch completion).
	void report_batch_metrics(const BatchMetrics &p_metrics);
	// True when the worker must drop the request without touching buffers:
	// null, already terminal (cancelled while queued), or tag cancelled
	// after the request was popped. When p_mark is true and the request is
	// still SUBMITTED under a cancelled tag, marks it terminal FAILED.
	bool should_drop_request(const Ref<DSRequest> &p_request, bool p_mark);
	bool is_tag_cancelled_locked(uint64_t p_tag) const;

public:
	FallbackBackend();
	~FallbackBackend() override;

	int get_compression_support_tier(int p_format) const override;
	String get_compression_queue_type(int p_format) const override;

	bool is_available() const override;
	String get_name() const override;

	bool initialize() override;
	void shutdown() override;

	bool enqueue_request(Ref<DSRequest> p_request, PlatformBackend::EnqueueOutcome *r_outcome = nullptr) override;
	void submit_batch() override;
	bool submit_async() override;
	bool is_batch_complete() const override;
	void collect_completed_results() override;
	void cancel_requests_with_tag(uint64_t p_tag) override;

	// Progress-ready observability for the async path (lock-protected).
	uint64_t get_async_batches_submitted() const;
	size_t get_in_flight_async_batch_count() const;

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only, non-binding: handles cached across all workers right now, and a
	// monotonic count of insertions so a zero reading cannot be mistaken for
	// "caching never ran". Debug/editor builds only.
	size_t _get_cached_file_handle_count_for_testing() const;
	uint64_t _get_cached_file_handle_inserts_for_testing() const;
#endif

private:
	bool process_request(Ref<DSRequest> p_request, WorkerScratch *p_scratch = nullptr);
};

} // namespace godot

#endif // DS_FALLBACK_BACKEND_H
