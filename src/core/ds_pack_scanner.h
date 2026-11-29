// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_PACK_SCANNER_H
#define DS_PACK_SCANNER_H

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

namespace godot {

// Native byte-pattern scanner for exported Godot PCK verification.
// Provides a SIMD-accelerated (memchr) fast path for dspkg_pack_scan_core.gd
// while allowing GDScript to fall back cleanly when the native library is absent.
class DSPackScanner : public RefCounted {
	GDCLASS(DSPackScanner, RefCounted);

protected:
	static void _bind_methods();

public:
	// Returns true if p_needle occurs anywhere in p_haystack.
	static bool buffer_contains_bytes(const PackedByteArray &p_haystack, const PackedByteArray &p_needle);

	// Scans p_path in 4 MiB chunks using a single reusable buffer (no per-chunk
	// PackedByteArray allocations). Returns {"ok": bool, "found": bool, "size": int}.
	static Dictionary file_contains_bytes(const String &p_path, const PackedByteArray &p_needle);

	// Scans only [p_offset, p_offset + p_length) of p_path, so an embedded pack
	// inside an executable can be checked without matching bytes in the template
	// prefix or the trailer. The range is validated with overflow-safe arithmetic;
	// an invalid range returns {"ok": false, "found": false, "size": 0}. A valid
	// range returns "size" = p_length.
	static Dictionary file_range_contains_bytes(const String &p_path, const PackedByteArray &p_needle, int64_t p_offset, int64_t p_length);
};

} // namespace godot

#endif // DS_PACK_SCANNER_H
