// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Thin wrapper over the vendored Zstd library (thirdparty/zstd, v1.5.7).
// It enforces the frame contract from dspkg_v5_dstex_v3_format_spec.md:
// exactly one RFC 8878 frame, explicit Frame_Content_Size equal to the
// declared uncompressed size, no dictionary, no trailing bytes.
//
// Zstd types stay in the .cpp so callers do not need the third-party headers.

#ifndef ZSTD_CODEC_H
#define ZSTD_CODEC_H

#include <godot_cpp/core/error_macros.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cstddef>
#include <cstdint>

namespace godot {

namespace zstd_codec {

// Opaque, caller-owned decoding context. Allocate once per worker and reuse it
// for every request so no per-request ZSTD_DCtx allocation happens.
struct DecodeContext;

DecodeContext *create_decode_context();
void free_decode_context(DecodeContext *p_context);

// Checks the single-frame contract without decoding. Returns ERR_FILE_CORRUPT
// on any violation; the caller maps that to a corrupt payload / failed request.
Error validate_frame(const uint8_t *p_data, size_t p_size, uint64_t p_expected_size, String *r_error = nullptr);

// Decodes one validated frame into p_dst. p_dst must have at least
// p_expected_size writable bytes. The declared size bounds the write.
Error decompress(DecodeContext *p_context, const uint8_t *p_src, size_t p_src_size,
		uint8_t *p_dst, size_t p_dst_capacity, uint64_t p_expected_size, String *r_error = nullptr);

#if defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
// Produces one frame with an explicit content size, no dictionary and no
// trailing bytes. Levels are clamped to the library's supported range.
Error compress(const uint8_t *p_src, size_t p_src_size, int p_level,
		PackedByteArray &r_out, String *r_error = nullptr);
#endif

} // namespace zstd_codec

} // namespace godot

#endif // ZSTD_CODEC_H
