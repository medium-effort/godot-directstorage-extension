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
#include <atomic>
#include <limits>

namespace godot {

namespace zstd_codec {

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
namespace {
std::atomic<uint64_t> s_validate_block_walk_count{ 0 };
} // namespace

uint64_t debug_get_validate_block_walk_count() {
	return s_validate_block_walk_count.load(std::memory_order_relaxed);
}

void debug_reset_validate_block_walk_count() {
	s_validate_block_walk_count.store(0, std::memory_order_relaxed);
}
#endif

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
namespace {
std::atomic<uint64_t> s_validate_frame_call_count{ 0 };
} // namespace

uint64_t debug_get_validate_frame_call_count() {
	return s_validate_frame_call_count.load(std::memory_order_relaxed);
}

void debug_reset_validate_frame_call_count() {
	s_validate_frame_call_count.store(0, std::memory_order_relaxed);
}
#endif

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

constexpr uint32_t kZstdWindowLogMin = 10;
constexpr uint32_t kZstdWindowLogMax = (sizeof(size_t) == 4) ? 30u : 31u;

struct ZstdFrameLimits {
	uint64_t frame_header_size = 0;
	uint64_t block_size_max = 0;
	bool has_checksum = false;
};

Error parse_frame_limits(const uint8_t *p_header, size_t p_header_size, uint64_t p_compressed_size,
		uint8_t p_descriptor, uint64_t p_frame_content_size, ZstdFrameLimits &r_limits, String *r_error) {
	const bool single_segment = (p_descriptor & 0x20) != 0;
	const bool has_checksum = (p_descriptor & 0x04) != 0;
	const uint32_t fcs_flag = static_cast<uint32_t>(p_descriptor >> 6);
	uint64_t frame_header_size = 5;
	if (!single_segment) {
		frame_header_size += 1; // Window_Descriptor
	}
	switch (fcs_flag) {
		case 0:
			if (single_segment) {
				frame_header_size += 1;
			}
			break;
		case 1:
			frame_header_size += 2;
			break;
		case 2:
			frame_header_size += 4;
			break;
		case 3:
			frame_header_size += 8;
			break;
	}
	if (frame_header_size > p_compressed_size || frame_header_size > static_cast<uint64_t>(p_header_size)) {
		return fail(r_error, "Zstd: frame header extends past the payload.");
	}

	uint64_t window_size = p_frame_content_size;
	if (!single_segment) {
		const uint8_t window_descriptor = p_header[5];
		const uint32_t exponent = static_cast<uint32_t>(window_descriptor >> 3);
		const uint32_t mantissa = static_cast<uint32_t>(window_descriptor & 7);
		const uint32_t window_log = exponent + kZstdWindowLogMin;
		if (window_log > kZstdWindowLogMax) {
			return fail(r_error, "Zstd: invalid frame: window size exceeds the maximum.");
		}
		const uint64_t window_base = 1ULL << window_log;
		window_size = window_base + (window_base >> 3) * mantissa;
	}

	r_limits.frame_header_size = frame_header_size;
	r_limits.block_size_max = std::min<uint64_t>(window_size, static_cast<uint64_t>(ZSTD_BLOCKSIZE_MAX));
	r_limits.has_checksum = has_checksum;
	return OK;
}

Error classify_block_header(uint32_t p_header_value, uint64_t p_block_size_max,
		bool &r_last_block, uint32_t &r_block_type, uint64_t &r_block_size,
		uint64_t &r_payload_size, String *r_error) {
	r_last_block = (p_header_value & 1u) != 0;
	const uint32_t block_type = (p_header_value >> 1) & 3u;
	if (block_type == 3u) {
		return fail(r_error, "Zstd: invalid frame: reserved block type.");
	}
	const uint32_t block_size = p_header_value >> 3;
	if (static_cast<uint64_t>(block_size) > p_block_size_max) {
		return fail(r_error, "Zstd: invalid frame: block size exceeds the maximum.");
	}
	r_block_type = block_type;
	r_block_size = block_size;
	r_payload_size = (block_type == 1u) ? 1u : static_cast<uint64_t>(block_size);
	return OK;
}

struct ZstdBlockWalk {
	uint64_t block_size_max = 0;
	uint64_t expected_size = 0;
	uint64_t max_headers = 0;
	uint64_t headers = 0;
	uint64_t min_regenerated = 0;
	uint64_t max_regenerated = 0;
};

uint64_t block_header_budget(uint64_t p_expected_size) {
	static constexpr uint64_t kMinBlockHeaderBudget = 1024;
	static constexpr uint64_t kBlockSizeMax = static_cast<uint64_t>(ZSTD_BLOCKSIZE_MAX);
	return std::max(kMinBlockHeaderBudget,
			(p_expected_size + kBlockSizeMax - 1) / kBlockSizeMax + 1);
}

Error accept_block_header(ZstdBlockWalk &r_walk, uint32_t p_header_value,
		bool &r_last_block, uint64_t &r_payload_size, String *r_error) {
	uint32_t block_type = 0;
	uint64_t block_size = 0;
	const Error header_error = classify_block_header(p_header_value, r_walk.block_size_max,
			r_last_block, block_type, block_size, r_payload_size, r_error);
	if (header_error != OK) {
		return header_error;
	}
	++r_walk.headers;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_validate_block_walk_count.fetch_add(1, std::memory_order_relaxed);
#endif
	// RFC 8878 3.1.1.2: Raw_Block and RLE_Block Block_Size is the regenerated
	// size. Compressed_Block Block_Size is the compressed payload length; its
	// regenerated size is bounded by 0..block_size_max and is verified by the
	// decoder.
	if (block_type == 0u || block_type == 1u) {
		if (block_size > r_walk.expected_size - r_walk.min_regenerated) {
			return fail(r_error, "Zstd: invalid frame: block regenerated sizes exceed the declared uncompressed size.");
		}
		r_walk.min_regenerated += block_size;
		r_walk.max_regenerated = std::min(r_walk.expected_size,
				r_walk.max_regenerated + block_size);
	} else {
		r_walk.max_regenerated = std::min(r_walk.expected_size,
				r_walk.max_regenerated + r_walk.block_size_max);
	}
	return OK;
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
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_validate_frame_call_count.fetch_add(1, std::memory_order_relaxed);
#endif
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

	ZstdFrameLimits limits;
	const Error limits_error = parse_frame_limits(p_data, p_size, p_size, descriptor,
			static_cast<uint64_t>(frame_content_size), limits, r_error);
	if (limits_error != OK) {
		return limits_error;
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

	// RFC 8878 3.1.1.2: every block's regenerated/payload size must fit the
	// frame's block maximum (min(Window_Size, 128 KiB)). The header budget and
	// regenerated bounds keep validation cost independent of block count.
	ZstdBlockWalk walk;
	walk.block_size_max = limits.block_size_max;
	walk.expected_size = p_expected_size;
	walk.max_headers = block_header_budget(p_expected_size);
	uint64_t position = limits.frame_header_size;
	bool saw_last_block = false;
	while (!saw_last_block) {
		if (walk.headers >= walk.max_headers) {
			return fail(r_error, "Zstd: invalid frame: too many blocks for the declared uncompressed size.");
		}
		if (position > p_size || p_size - position < 3) {
			return fail(r_error, "Zstd: invalid frame: truncated block header.");
		}
		const uint32_t block_header_value = static_cast<uint32_t>(p_data[position]) |
				(static_cast<uint32_t>(p_data[position + 1]) << 8) |
				(static_cast<uint32_t>(p_data[position + 2]) << 16);
		uint64_t block_payload_size = 0;
		const Error header_error = accept_block_header(walk, block_header_value,
				saw_last_block, block_payload_size, r_error);
		if (header_error != OK) {
			return header_error;
		}
		const uint64_t after_header = position + 3;
		if (block_payload_size > p_size - after_header) {
			return fail(r_error, "Zstd: invalid frame: block exceeds the source range.");
		}
		position = after_header + block_payload_size;
	}
	if (walk.max_regenerated < walk.expected_size) {
		return fail(r_error, "Zstd: invalid frame: block regenerated sizes cannot reach the declared uncompressed size.");
	}

	return OK;
}

Error validate_file_frame(const Ref<FileAccess> &p_file, uint64_t p_offset,
		uint64_t p_compressed_size, uint64_t p_expected_size, String *r_error) {
	if (p_file.is_null() || !p_file->is_open()) {
		return fail(r_error, "Zstd: could not open payload for frame validation.");
	}
	if (p_compressed_size < 5) {
		return fail(r_error, "Zstd: payload is too short for a frame header.");
	}
	if (p_compressed_size > DSTEX_MAX_TOTAL_BYTES) {
		return fail(r_error, "Zstd: compressed payload exceeds the 512 MiB limit.");
	}
	if (p_offset > std::numeric_limits<uint64_t>::max() - p_compressed_size) {
		return fail(r_error, "Zstd: payload range overflows.");
	}
	const uint64_t end_offset = p_offset + p_compressed_size;
	if (end_offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
		return fail(r_error, "Zstd: payload offset exceeds the file range.");
	}
	if (p_expected_size == 0 || p_expected_size > DSTEX_MAX_TOTAL_BYTES) {
		return fail(r_error, "Zstd: invalid declared uncompressed size.");
	}

	// Chunk-sized frames dominate chunked archives: one buffered read plus the
	// in-memory validator replaces one seek+read pair per Zstd block. The cap
	// bounds the temporary allocation on enqueue paths that may run on the
	// render thread; larger frames keep the bounded block-header walk below.
	static constexpr uint64_t kBufferedFrameLimit = 512ULL * 1024ULL;
	if (p_compressed_size <= kBufferedFrameLimit) {
		p_file->seek(static_cast<int64_t>(p_offset));
		if (p_file->get_position() != p_offset) {
			if (r_error) {
				*r_error = String("Zstd: cannot seek to payload offset.") + " " + String::num_uint64(p_offset) + ".";
			}
			return ERR_FILE_CORRUPT;
		}
		const PackedByteArray buffered = p_file->get_buffer(static_cast<int64_t>(p_compressed_size));
		if (buffered.size() != static_cast<int64_t>(p_compressed_size)) {
			return fail(r_error, "Zstd: payload is shorter than its declared compressed size.");
		}
		return validate_frame(buffered.ptr(), static_cast<size_t>(buffered.size()), p_expected_size, r_error);
	}

	const uint64_t header_read_size = std::min<uint64_t>(p_compressed_size, 18);
	p_file->seek(static_cast<int64_t>(p_offset));
	if (p_file->get_position() != p_offset) {
		if (r_error) {
			*r_error = String("Zstd: cannot seek to payload offset.") + " " + String::num_uint64(p_offset) + ".";
		}
		return ERR_FILE_CORRUPT;
	}
	const PackedByteArray header = p_file->get_buffer(static_cast<int64_t>(header_read_size));
	if (header.size() < 5) {
		return fail(r_error, "Zstd: payload is too short for a frame header.");
	}
	const uint8_t *data = header.ptr();

	const uint32_t magic = static_cast<uint32_t>(data[0]) |
			(static_cast<uint32_t>(data[1]) << 8) |
			(static_cast<uint32_t>(data[2]) << 16) |
			(static_cast<uint32_t>(data[3]) << 24);
	if (magic != ZSTD_MAGICNUMBER) {
		return fail(r_error, "Zstd: bad frame magic (expected one RFC 8878 frame).");
	}
	const uint8_t descriptor = data[4];
	if ((descriptor & 0x18) != 0) {
		return fail(r_error, "Zstd: reserved frame-header bits are set.");
	}
	if ((descriptor & 0x03) != 0) {
		return fail(r_error, "Zstd: dictionary frames are not supported.");
	}
	const unsigned long long frame_content_size = ZSTD_getFrameContentSize(data, static_cast<size_t>(header.size()));
	if (frame_content_size == ZSTD_CONTENTSIZE_ERROR || frame_content_size == ZSTD_CONTENTSIZE_UNKNOWN) {
		return fail(r_error, "Zstd: frame does not carry an explicit content size.");
	}
	if (frame_content_size != p_expected_size) {
		return fail(r_error, "Zstd: frame content size does not match the declared uncompressed size.");
	}

	ZstdFrameLimits limits;
	const Error limits_error = parse_frame_limits(data, static_cast<size_t>(header.size()), p_compressed_size,
			descriptor, static_cast<uint64_t>(frame_content_size), limits, r_error);
	if (limits_error != OK) {
		return limits_error;
	}
	const bool has_checksum = limits.has_checksum;

	// Walk only the block headers (RFC 8878 3.1.1.2): compressed and raw block
	// payloads are skipped by offset arithmetic, RLE blocks carry one byte.
	ZstdBlockWalk walk;
	walk.block_size_max = limits.block_size_max;
	walk.expected_size = p_expected_size;
	walk.max_headers = block_header_budget(p_expected_size);
	uint64_t position = p_offset + limits.frame_header_size;
	bool saw_last_block = false;
	while (!saw_last_block) {
		if (walk.headers >= walk.max_headers) {
			return fail(r_error, "Zstd: invalid frame: too many blocks for the declared uncompressed size.");
		}
		if (position > end_offset || end_offset - position < 3) {
			return fail(r_error, "Zstd: invalid frame: truncated block header.");
		}
		p_file->seek(static_cast<int64_t>(position));
		if (p_file->get_position() != position) {
			return fail(r_error, "Zstd: invalid frame: cannot seek to block header.");
		}
		const PackedByteArray block_header = p_file->get_buffer(3);
		if (block_header.size() != 3) {
			return fail(r_error, "Zstd: invalid frame: truncated block header.");
		}
		const uint32_t block_header_value = static_cast<uint32_t>(block_header[0]) |
				(static_cast<uint32_t>(block_header[1]) << 8) |
				(static_cast<uint32_t>(block_header[2]) << 16);
		uint64_t block_payload_size = 0;
		const Error header_error = accept_block_header(walk, block_header_value,
				saw_last_block, block_payload_size, r_error);
		if (header_error != OK) {
			return header_error;
		}
		const uint64_t after_header = position + 3;
		if (block_payload_size > end_offset - after_header) {
			return fail(r_error, "Zstd: invalid frame: block exceeds the source range.");
		}
		position = after_header + block_payload_size;
	}
	if (has_checksum) {
		if (end_offset - position < 4) {
			return fail(r_error, "Zstd: invalid frame: truncated content checksum.");
		}
		position += 4;
	}
	if (position != end_offset) {
		return fail(r_error, "Zstd: trailing bytes or concatenated frames are not allowed.");
	}
	if (walk.max_regenerated < walk.expected_size) {
		return fail(r_error, "Zstd: invalid frame: block regenerated sizes cannot reach the declared uncompressed size.");
	}
	return OK;
}

Error decompress_validated(DecodeContext *p_context, const uint8_t *p_src, size_t p_src_size,
		uint8_t *p_dst, size_t p_dst_capacity, uint64_t p_expected_size, String *r_error) {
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

Error decompress(DecodeContext *p_context, const uint8_t *p_src, size_t p_src_size,
		uint8_t *p_dst, size_t p_dst_capacity, uint64_t p_expected_size, String *r_error) {
	Error validation = validate_frame(p_src, p_src_size, p_expected_size, r_error);
	if (validation != OK) {
		return validation;
	}
	return decompress_validated(p_context, p_src, p_src_size, p_dst, p_dst_capacity, p_expected_size, r_error);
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
