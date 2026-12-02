// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/**************************************************************************/
/*  ds_cpu_budget.h                                                         */
/**************************************************************************/
#pragma once

#include <cstdint>

namespace godot {

// Pure mapping from the project setting, hardware concurrency and Godot's
// worker-pool capacity to one budget shared by every DirectStorage CPU path.
// p_setting <= 0 selects auto; p_pool_cap <= 0 means no pool limit.
int ds_resolve_max_cpu_threads(int64_t p_setting, int p_processors, int p_pool_cap);

// Raw setting used by Win32's DSTORAGE_CONFIGURATION: 0 = auto, 1..32 clamped.
// Returns the runtime override once ds_set_max_cpu_threads() has been called,
// otherwise the live ProjectSettings value. Raw 0 must stay 0 so DirectStorage
// keeps its own best-guess CPU pool size.
int64_t ds_get_max_cpu_threads_setting();

// Runtime override. 0 (and negative) restores auto; 1..32 is clamped, then
// bounded by the worker-pool capacity captured at init. Returns the effective
// active budget and latches the override for ds_get_max_cpu_threads_setting().
int64_t ds_set_max_cpu_threads(int64_t p_setting);

// Clears the runtime override and recomputes the effective budget from
// ProjectSettings. Used by DSContext.reset_runtime_overrides().
void ds_reset_max_cpu_threads_override();

// Called once on the main thread at module init, AFTER
// ds_gdeflate_init_pool_capacity(): p_pool_cap is that resolved capacity and
// bounds the budget. Stores the capacity and the initial resolved budget.
void ds_init_max_cpu_threads(int p_pool_cap);

// Live effective budget read by FallbackBackend, GDeflateDecompressor,
// GDeflateCompressor and DSPreloader. Before init it returns the legacy
// ceiling (8) so early construction is safe.
int ds_get_max_cpu_threads();

} // namespace godot
