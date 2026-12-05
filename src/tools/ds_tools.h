// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cstdint>

namespace godot {

// Stateless, GDScript-facing helpers for editor/project tooling.
// No backend state, GPU work, RID lifetimes or thread affinity belong here.
class DSTools : public RefCounted {
	GDCLASS(DSTools, RefCounted);

public:
	// Estimated VRAM footprint in bytes of the already-imported texture for
	// p_source_res, using the same formula Godot's texture inspector shows.
	// Reads only the imported .ctex header; no image data is decoded.
	// Returns 0 when the source has no readable .ctex artifact.
	static int64_t estimate_imported_texture_bytes(const String &p_source_res);

protected:
	static void _bind_methods();
};

} // namespace godot
