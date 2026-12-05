// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_ERROR_HANDLER_H
#define DS_ERROR_HANDLER_H

#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/string.hpp>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <dstorage.h>
#endif

namespace godot {

class PlatformBackend;

class DSErrorHandler : public Object {
	GDCLASS(DSErrorHandler, Object);

private:
	static DSErrorHandler *singleton;
	mutable std::mutex error_mutex;
	String last_error;
	bool error_flag = false;
	// Monotonic count of report_error() calls. clear_error() never rewinds it, so a batch can
	// carry the value it saw at submit and detect an error that landed while it was in flight.
	uint64_t error_sequence = 0;

#ifdef _WIN32
	std::vector<IDStorageQueue *> observed_queues;
	// Backends that own those queues. Diagnostics asks them to drain their own error
	// events; this handler never reads an IDStorageQueue record itself.
	std::vector<PlatformBackend *> registered_backends;
	// Serialises the diagnostics snapshot with the backend's own error-record read and
	// with unregister_queue(), and bounds how long either may hold on to backend state.
	// Owned here rather than borrowed from a backend: this singleton outlives every
	// Win32Backend, so a drain can never reach a destroyed mutex. Never held while
	// calling into the engine, and never held while a backend drains: the backend's
	// read takes this same lock and would deadlock.
	std::mutex queue_drain_mutex;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	std::mutex queue_reader_hook_mutex;
	std::function<void()> queue_reader_hook;
	void _debug_invoke_queue_reader_hook();
	// Counts this diagnostics drain's own IDStorageQueue::RetrieveErrorRecord() calls.
	// A healthy build makes none: the backend is the sole reader. Never bound in _bind_methods().
	std::atomic<int> diagnostics_error_record_reads{ 0 };
#endif
#endif

protected:
	static void _bind_methods();

public:
	static DSErrorHandler *get_singleton();
	static String describe_hresult(uint32_t p_hresult);
	static String describe_command_type(int32_t p_command_type);

	DSErrorHandler();
	~DSErrorHandler();

#ifdef _WIN32
	bool register_queue(IDStorageQueue *p_queue, PlatformBackend *p_owner);
	void unregister_queue();
	void process_queue_errors();
	// Taken around the diagnostics snapshot and, inside a backend, around
	// IDStorageQueue::RetrieveErrorRecord(), so the two never overlap. Returned by
	// value: the caller owns a correct RAII guard and the mutex lifetime is this
	// singleton's, not a backend's.
	std::unique_lock<std::mutex> acquire_queue_drain_lock();
	// Non-blocking form. On return r_lock owns the mutex only if nothing was inside it.
	bool try_acquire_queue_drain_lock(std::unique_lock<std::mutex> &r_lock);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only seam, never bound in _bind_methods(): the hook runs inside
	// process_queue_errors() while the drain lock is held, just before that lock is
	// released and the registered backends are asked to drain. A test can probe the
	// lock from another thread; the hook does not imply an SDK read by this handler.
	void _debug_set_queue_error_reader_hook_for_testing(const std::function<void()> &p_hook);
	// Test-only seam, never bound in _bind_methods(): SDK record reads made by the
	// diagnostics drain. Compare deltas; the backend's own counter is separate.
	int _debug_diagnostics_error_record_read_count() const;
#endif
#endif

	bool has_error() const;
	String get_last_error() const;
	uint64_t get_error_sequence() const;
	void clear_error();
	void report_error(const String &p_msg);
};

} // namespace godot

#endif // DS_ERROR_HANDLER_H
