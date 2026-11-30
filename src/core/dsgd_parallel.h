// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DSGD_PARALLEL_H
#define DSGD_PARALLEL_H

#include <cstdint>

namespace godot {

// Generic bounded parallel-for over Godot's WorkerThreadPool. Used by codec
// encoders and export repacking; it is not tied to DirectStorage.
// Contract: run p_job(p_user, i) for every i in [0, p_workers) and return only
// after all invocations finished. When the pool cannot be used, the job runs
// on the calling thread, which is always a correct single-worker execution.
void dsgd_parallel_for(void *p_user, void (*p_job)(void *, uint32_t), uint32_t p_workers);

// Pool capacity is resolved once, on the main thread, at module init. A
// p_workers value that cannot leave a worker able to run the job is run inline.
void dsgd_init_pool_capacity();
int dsgd_get_pool_capacity();

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
uint32_t dsgd_get_last_parallel_workers_for_testing();
void dsgd_reset_parallel_workers_for_testing();
#endif

} // namespace godot

#endif // DSGD_PARALLEL_H
