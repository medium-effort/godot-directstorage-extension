// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_cpu_budget.h"
#include "ds_settings.h"

#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>

#include <algorithm>
#include <atomic>

namespace godot {

namespace {

// GDeflate supports 31 tile workers plus the calling thread.
constexpr int kMaxBudget = 32;
// Auto stays below the full core count on very large machines: extra fallback
// workers mostly contend with the render thread and the engine worker pool.
constexpr int kAutoCeiling = 16;
constexpr int kLegacyCeiling = 8;

// The pool cap is written once on the main thread at module init. The budget,
// raw request and override latch are runtime-tunable and read by worker
// threads, so all four are atomic; their ordering is requested -> latch ->
// resolved budget, and readers only need an acquire load.
std::atomic<int> g_max_cpu_threads{ kLegacyCeiling };
std::atomic<int> g_pool_cap{ 0 };
std::atomic<int64_t> g_requested{ 0 }; // 0 = auto
std::atomic<bool> g_has_override{ false };

} // namespace

int ds_resolve_max_cpu_threads(int64_t p_setting, int p_processors, int p_pool_cap) {
	int budget = 0;
	if (p_setting > 0) {
		budget = static_cast<int>(std::clamp<int64_t>(p_setting, 1, kMaxBudget));
	} else {
		budget = std::clamp(p_processors, 1, kAutoCeiling);
	}
	if (p_pool_cap > 0) {
		budget = std::min(budget, p_pool_cap);
	}
	return std::clamp(budget, 1, kMaxBudget);
}

namespace {

int64_t project_setting() {
	if (ProjectSettings *ps = ProjectSettings::get_singleton()) {
		const String key = dsgd_settings::key("max_cpu_threads");
		if (ps->has_setting(key)) {
			return static_cast<int64_t>(ps->get_setting(key, Variant(0)));
		}
	}
	return 0;
}

int processor_count() {
	OS *os = OS::get_singleton();
	return os != nullptr ? std::max(1, os->get_processor_count()) : 1;
}

} // namespace

int64_t ds_get_max_cpu_threads_setting() {
	return g_has_override.load(std::memory_order_acquire)
			? g_requested.load(std::memory_order_acquire)
			: project_setting();
}

void ds_init_max_cpu_threads(int p_pool_cap) {
	g_pool_cap.store(std::max(0, p_pool_cap), std::memory_order_release);
	// Do not clear an existing runtime override: module init runs once, well
	// before any game code could have called the setter, but keeping the latch
	// intact makes the ordering contract explicit.
	g_max_cpu_threads.store(ds_resolve_max_cpu_threads(project_setting(), processor_count(), p_pool_cap),
			std::memory_order_release);
}

int64_t ds_set_max_cpu_threads(int64_t p_setting) {
	const int64_t raw = std::clamp<int64_t>(p_setting, 0, kMaxBudget);
	const int resolved = ds_resolve_max_cpu_threads(raw, processor_count(),
			g_pool_cap.load(std::memory_order_acquire));
	g_requested.store(raw, std::memory_order_release);
	g_has_override.store(true, std::memory_order_release);
	g_max_cpu_threads.store(resolved, std::memory_order_release);
	return resolved;
}

void ds_reset_max_cpu_threads_override() {
	g_has_override.store(false, std::memory_order_release);
	g_requested.store(0, std::memory_order_release);
	g_max_cpu_threads.store(ds_resolve_max_cpu_threads(project_setting(), processor_count(),
					g_pool_cap.load(std::memory_order_acquire)),
			std::memory_order_release);
}

int ds_get_max_cpu_threads() {
	return g_max_cpu_threads.load(std::memory_order_acquire);
}

} // namespace godot
