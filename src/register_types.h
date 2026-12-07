// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DIRECTSTORAGE_REGISTER_TYPES_H
#define DIRECTSTORAGE_REGISTER_TYPES_H

#include <godot_cpp/core/class_db.hpp>

void initialize_directstorage_accelerator_module(godot::ModuleInitializationLevel p_level);
void uninitialize_directstorage_accelerator_module(godot::ModuleInitializationLevel p_level);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
// C++-only replay, never bound: runs the order-sensitive teardown slice
// without destroying the test process's singletons.
void ds_debug_replay_teardown_order(bool &r_cache_freed, bool &r_join_before_cache);
#endif

#endif // DIRECTSTORAGE_REGISTER_TYPES_H
