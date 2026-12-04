// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_STOP_SIGNAL_H
#define DS_STOP_SIGNAL_H

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace godot {

// Single owner of a worker-shutdown stop decision and of the condition
// variable that publishes it. The flag is private and its only writer takes
// the same mutex the worker's wait predicate holds, so the old "sample the
// predicate, miss the notify, sleep forever" window cannot be expressed by a
// caller: either the worker is already registered when request_stop() notifies,
// or it has not yet entered wait() and its predicate sees the stored flag.
//
// The mutex is supplied by the owner (typically the backend's batch_mutex) so
// the queue and the stop flag stay under one lock. A StopSignal is not copyable
// or movable: every waiter refers to that one mutex and condition variable.
class StopSignal {
public:
	explicit StopSignal(std::mutex &p_mutex) : mutex_(p_mutex) {}
	StopSignal(const StopSignal &) = delete;
	StopSignal &operator=(const StopSignal &) = delete;

	// Re-arm the signal. Only valid before the workers/threads are started.
	void clear() {
		std::lock_guard<std::mutex> lock(mutex_);
		stop_ = false;
	}

	void request_stop() {
		std::lock_guard<std::mutex> lock(mutex_);
		stop_ = true;
	}

	// Atomically publish the stop and run a small owner mutation under the same
	// lock, for flags other waiters read together with the stop state.
	template <class Fn>
	void request_stop_and(Fn fn) {
		std::lock_guard<std::mutex> lock(mutex_);
		stop_ = true;
		fn();
	}

	// Caller must hold mutex_ (normally from inside a wait predicate).
	bool stop_requested() const {
		return stop_;
	}

	// Wait for work, waking on stop. The stop flag is folded into the predicate
	// under the caller's lock, which is the property that closes the lost-wakeup
	// window: cv::wait atomically releases the mutex and registers the waiter.
	template <class Pred>
	void wait(std::unique_lock<std::mutex> &lock, Pred pred) {
		cv_.wait(lock, [&]() { return stop_ || pred(); });
	}

	// Bounded waits for a batch result keep their original predicate: a stop
	// request must not masquerade as a completed batch. Callers treat a timeout
	// as their own failure path while shutdown drains the hardware.
	template <class Rep, class Period, class Pred>
	bool wait_for(std::unique_lock<std::mutex> &lock,
			const std::chrono::duration<Rep, Period> &timeout, Pred pred) {
		return cv_.wait_for(lock, timeout, pred);
	}

	void notify_one() {
		cv_.notify_one();
	}

	void notify_all() {
		cv_.notify_all();
	}

private:
	std::mutex &mutex_;
	std::condition_variable cv_;
	bool stop_ = false; // guarded by mutex_
};

} // namespace godot

#endif // DS_STOP_SIGNAL_H
