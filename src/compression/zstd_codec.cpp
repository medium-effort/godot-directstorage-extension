// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "zstd_codec.h"

#include "../formats/dstex_format.h"
#include "zstd.h" // thirdparty/zstd, on the SCons CPPPATH

#include <algorithm>

namespace godot {

namespace zstd_codec {

struct DecodeContext {
	ZSTD_DCtx *dctx = nullptr;
};

namespace {

Error fail(String *p_error, const char *p_message) {
	if (p_error) {
		*p_error = String(p_message);
	}
	return ERR_FILE_CORRUPT;
}

Error fail_zstd(String *p_error, const char *p_prefix, size_t p_zstd_result) {
	if (p_error) {
		*p_error = String(p_prefix) + ZSTD_getErrorName(p_zstd_result);
	}
	return ERR_FILE_CORRUPT;
}

} // namespace

DecodeContext *create_decode_context() {
	DecodeContext *context = new DecodeContext();
	context->dctx = ZSTD_createDCtx();
	return context;
}

void free_decode_context(DecodeContext *p_context) {
	if (p_context == nullptr) {
		return;
	}
	if (p_context->dctx != nullptr) {
		ZSTD_freeDCtx(p_context->dctx);
	}
	delete p_context;
}

Error validate_frame(const uint8_t *p_data, size_t p_size, uint64_t p_expected_size, String *r_error) {
	if (p_data == nullptr || p_size < 5) {
		return fail(r_error, "Zstd: payload is too short for a frame header.");
	}

	const uint32_t magic = static_cast<uint32_t>(p_data[0]) |
			(static_cast<uint32_t>(p_data[1]) << 8) |
			(static_cast<uint32_t>(p_data[2]) << 16) |
			(static_cast<uint32_t>(p_data[3]) << 24);
	if (magic != ZSTD_MAGICNUMBER) {
		return fail(r_error, "Zstd: bad frame magic (expected one RFC 8878 frame).");
	}

	// Frame_Header_Descriptor (RFC 8878 3.1.1.1.1): bits 7..6 carry the
	// Frame_Content_Size flag, bit 5 the single-segment flag, bits 4..3 are
	// reserved and must be zero, bit 2 is the content-checksum flag, and bits
	// 1..0 are the Dictionary_ID_flag. Dictionary-bearing frames are outside
	// this codec's contract; content checksums are accepted and validated by
	// the decoder.
	const uint8_t descriptor = p_data[4];
	if ((descriptor & 0x18) != 0) {
		return fail(r_error, "Zstd: reserved frame-header bits are set.");
	}
	if ((descriptor & 0x03) != 0) {
		return fail(r_error, "Zstd: dictionary frames are not supported.");
	}

	if (p_expected_size == 0 || p_expected_size > DSTEX_MAX_TOTAL_BYTES) {
		return fail(r_error, "Zstd: invalid declared uncompressed size.");
	}
	const unsigned long long frame_content_size = ZSTD_getFrameContentSize(p_data, p_size);
	if (frame_content_size == ZSTD_CONTENTSIZE_ERROR || frame_content_size == ZSTD_CONTENTSIZE_UNKNOWN) {
		return fail(r_error, "Zstd: frame does not carry an explicit content size.");
	}
	if (frame_content_size != p_expected_size) {
		return fail(r_error, "Zstd: frame content size does not match the declared uncompressed size.");
	}

	// A second frame or trailing bytes make the first frame shorter than the
	// payload. Reject both; skippable frames were already excluded by magic.
	const size_t frame_size = ZSTD_findFrameCompressedSize(p_data, p_size);
	if (ZSTD_isError(frame_size)) {
		return fail_zstd(r_error, "Zstd: invalid frame: ", frame_size);
	}
	if (frame_size != p_size) {
		return fail(r_error, "Zstd: trailing bytes or concatenated frames are not allowed.");
	}

	return OK;
}

Error decompress(DecodeContext *p_context, const uint8_t *p_src, size_t p_src_size,
		uint8_t *p_dst, size_t p_dst_capacity, uint64_t p_expected_size, String *r_error) {
	Error validation = validate_frame(p_src, p_src_size, p_expected_size, r_error);
	if (validation != OK) {
		return validation;
	}
	if (p_context == nullptr || p_context->dctx == nullptr || p_dst == nullptr) {
		return fail(r_error, "Zstd: no decode context or destination buffer.");
	}
	if (p_dst_capacity < static_cast<size_t>(p_expected_size)) {
		return fail(r_error, "Zstd: destination buffer is smaller than the declared size.");
	}

	// Bound the write by the declared size, not by the caller's capacity.
	const size_t decoded = ZSTD_decompressDCtx(p_context->dctx, p_dst,
			static_cast<size_t>(p_expected_size), p_src, p_src_size);
	if (ZSTD_isError(decoded)) {
		return fail_zstd(r_error, "Zstd: decompression failed: ", decoded);
	}
	if (static_cast<uint64_t>(decoded) != p_expected_size) {
		return fail(r_error, "Zstd: decoded byte count does not match the declared size.");
	}
	return OK;
}

#if defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
Error compress(const uint8_t *p_src, size_t p_src_size, int p_level,
		PackedByteArray &r_out, String *r_error) {
	if (p_src == nullptr || p_src_size == 0 || p_src_size > DSTEX_MAX_TOTAL_BYTES) {
		return fail(r_error, "Zstd: invalid source payload.");
	}

	ZSTD_CCtx *cctx = ZSTD_createCCtx();
	if (cctx == nullptr) {
		if (r_error) {
			*r_error = String("Zstd: could not allocate a compression context.");
		}
		return ERR_UNAVAILABLE;
	}

	const int level = std::clamp(p_level, ZSTD_minCLevel(), ZSTD_maxCLevel());
	ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level);
	ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 1);
	ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0);
	ZSTD_CCtx_setParameter(cctx, ZSTD_c_dictIDFlag, 0);

	const size_t bound = ZSTD_compressBound(p_src_size);
	r_out.resize(static_cast<int>(bound));
	const size_t written = ZSTD_compress2(cctx, r_out.ptrw(), bound, p_src, p_src_size);
	ZSTD_freeCCtx(cctx);
	if (ZSTD_isError(written)) {
		r_out.clear();
		return fail_zstd(r_error, "Zstd: compression failed: ", written);
	}
	r_out.resize(static_cast<int>(written));
	return OK;
}
#endif

} // namespace zstd_codec

} // namespace godot
