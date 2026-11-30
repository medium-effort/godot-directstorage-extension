// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// These names are kept for existing GDeflate callers. The implementation now
// lives in the codec-agnostic src/core/dsgd_parallel.{h,cpp}.

#include "gdeflate_parallel.h"

#include "core/dsgd_parallel.h"

namespace godot {

void ds_gdeflate_parallel_for(void *p_user, void (*p_job)(void *, uint32_t), uint32_t p_workers) {
	dsgd_parallel_for(p_user, p_job, p_workers);
}

void ds_gdeflate_init_pool_capacity() {
	dsgd_init_pool_capacity();
}

int ds_gdeflate_get_pool_capacity() {
	return dsgd_get_pool_capacity();
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
uint32_t ds_get_last_parallel_for_workers_for_testing() {
	return dsgd_get_last_parallel_workers_for_testing();
}

void ds_reset_parallel_for_workers_for_testing() {
	dsgd_reset_parallel_workers_for_testing();
}
#endif

} // namespace godot
