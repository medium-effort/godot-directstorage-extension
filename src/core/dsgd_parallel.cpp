// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "dsgd_parallel.h"

#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/worker_thread_pool.hpp>

#include <atomic>

namespace godot {

namespace {

struct JobBridge {
	void (*job)(void *, uint32_t);
	void *user;
};

// Written once on the main thread before any dispatch and only read after.
int g_pool_threads = 1;

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
std::atomic<uint32_t> g_last_workers{ 0 };
#endif

void run_element(void *p_user, uint32_t p_index) {
	JobBridge *bridge = static_cast<JobBridge *>(p_user);
	bridge->job(bridge->user, p_index);
}

} // namespace

void dsgd_init_pool_capacity() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const int64_t configured = ps
			? static_cast<int64_t>(ps->get_setting("threading/worker_pool/max_threads", -1))
			: -1;
	const OS *os = OS::get_singleton();
	const int64_t processors = os ? static_cast<int64_t>(os->get_processor_count()) : 1;
	g_pool_threads = static_cast<int>(configured > 0 ? configured : (processors > 0 ? processors : 1));
}

int dsgd_get_pool_capacity() {
	return g_pool_threads;
}

void dsgd_parallel_for(void *p_user, void (*p_job)(void *, uint32_t), uint32_t p_workers) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	g_last_workers.store(p_workers);
#endif
	if (p_job == nullptr) {
		return;
	}
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	// Two usable workers are the minimum that can still make progress while one
	// is blocked elsewhere. The pool does not expose its real worker count.
	// Also run inline when already inside a WorkerThreadPool task or group task:
	// Godot's wait_for_group_task_completion() blocks without pumping queued
	// tasks, so nested pool dispatches deadlock once all pool workers are
	// occupied. Group tasks leave task->self == INVALID_TASK_ID and only set
	// task->group->self, so check both caller IDs.
	const int64_t invalid_id = static_cast<int64_t>(WorkerThreadPool::INVALID_TASK_ID);
	if (p_workers <= 1 || pool == nullptr || g_pool_threads < 3 ||
			pool->get_caller_task_id() != invalid_id ||
			pool->get_caller_group_id() != invalid_id) {
		p_job(p_user, 0);
		return;
	}

	JobBridge bridge{ p_job, p_user };
	const int64_t group = pool->add_native_group_task(&run_element, &bridge,
			static_cast<int32_t>(p_workers), static_cast<int32_t>(p_workers), false, "DSGD parallel");
	if (group == static_cast<int64_t>(WorkerThreadPool::INVALID_TASK_ID)) {
		p_job(p_user, 0);
		return;
	}
	pool->wait_for_group_task_completion(group);
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
uint32_t dsgd_get_last_parallel_workers_for_testing() {
	return g_last_workers.load();
}

void dsgd_reset_parallel_workers_for_testing() {
	g_last_workers.store(0);
}
#endif

} // namespace godot
