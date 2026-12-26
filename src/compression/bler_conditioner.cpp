// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Portable C++ port of Microsoft GACL 1.2.0 Lib/RDO_B block clustering
// (blockentropy.cpp, ClusterBlocks_Common.h, ClusterBlocks_BruteForce.h).
// The upstream implementation relies on MSVC PPL and AVX2 intrinsics; this
// version keeps the algorithm and defaults but uses scalar math and Godot's
// WorkerThreadPool for the independent window segments.

#include "bler_conditioner.h"

#include "core/dsgd_parallel.h"

#include <godot_cpp/classes/image.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#if defined(_M_X64) || defined(__SSE2__)
#define DSGD_BLER_HAVE_SSE2 1
#include <emmintrin.h>
#include <xmmintrin.h>
#else
#define DSGD_BLER_HAVE_SSE2 0
#endif

namespace godot {

namespace {

constexpr float kBLERStartDistance = 8.0f;
constexpr float kBLERDistanceStep = 1.4142f;
constexpr uint32_t kBLERWindowBytes = 256u * 1024u;
constexpr uint32_t kBLERWindowAlignBlocks = 64u;
constexpr int kBLERMaxMipCount = 16;
// Largest BCn mip the BLER pass conditions: 4096x4096 texels (1024x1024
// blocks). Conditioning materialises a decoded RGBA8 copy, a block-grouped
// copy, and per-block summaries, so larger mips are returned unchanged rather
// than allocating a GiB-scale working set from a script or import call.
constexpr uint32_t kBLERMaxMipBlocks = 1024u * 1024u;

struct Vec8f {
	float v[8];
};

// Sixteen RGBA8 pixels stored in 4x4 block order (same layout as GACL's
// decodedR8G8B8A8 block-grouped buffer: 64 bytes per 4x4 block).
struct Vec64u8 {
	uint8_t bytes[64];
};

Vec8f block_summary(const Vec64u8 &p_block) {
	int32_t sum[4] = { 0, 0, 0, 0 };
	int32_t sum_sq[4] = { 0, 0, 0, 0 };
	for (uint32_t i = 0; i < 16; ++i) {
		for (uint32_t c = 0; c < 4; ++c) {
			const int32_t value = p_block.bytes[i * 4 + c];
			sum[c] += value;
			sum_sq[c] += value * value;
		}
	}
	Vec8f result{};
	for (uint32_t c = 0; c < 4; ++c) {
		const float sum_f = static_cast<float>(sum[c]);
		const float sum_sq_f = static_cast<float>(sum_sq[c]);
		// GACL stores 4 * stddev and 4 * mean so summary distances remain a
		// lower bound on the full 16-pixel distance.
		const float variance = std::max(0.0f, 16.0f * sum_sq_f - sum_f * sum_f);
		result.v[c] = 0.25f * std::sqrt(variance);
		result.v[4 + c] = 0.25f * sum_f;
	}
	return result;
}

// Scaled distance between two Vec8f summaries. The scale for a channel is
// derived from the smaller of the two 4*stddev values and applied to both the
// standard-deviation and mean lanes of that channel, matching GACL.
float summary_distance_squared(const Vec8f &p_a, const Vec8f &p_b) {
#if DSGD_BLER_HAVE_SSE2
	// x86_64 baseline SSE2 path: matches GACL's AVX2 math (rsqrt approximation
	// on the four stddev lanes, then the same (0+1)+(2+3) horizontal sum).
	const __m128 a_lo = _mm_loadu_ps(p_a.v);
	const __m128 a_hi = _mm_loadu_ps(p_a.v + 4);
	const __m128 b_lo = _mm_loadu_ps(p_b.v);
	const __m128 b_hi = _mm_loadu_ps(p_b.v + 4);
	const __m128 sd_min = _mm_min_ps(a_lo, b_lo);
	const __m128 scale = _mm_rsqrt_ps(_mm_add_ps(sd_min, _mm_set1_ps(1.0f)));
	const __m128 d_lo = _mm_mul_ps(_mm_sub_ps(a_lo, b_lo), scale);
	const __m128 d_hi = _mm_mul_ps(_mm_sub_ps(a_hi, b_hi), scale);
	const __m128 sq = _mm_add_ps(_mm_mul_ps(d_lo, d_lo), _mm_mul_ps(d_hi, d_hi));
	const float s0 = _mm_cvtss_f32(sq);
	const float s1 = _mm_cvtss_f32(_mm_shuffle_ps(sq, sq, 0x55));
	const float s2 = _mm_cvtss_f32(_mm_shuffle_ps(sq, sq, 0xAA));
	const float s3 = _mm_cvtss_f32(_mm_shuffle_ps(sq, sq, 0xFF));
	return (s0 + s1) + (s2 + s3);
#else
	float terms[8];
	for (uint32_t i = 0; i < 8; ++i) {
		const uint32_t channel = i & 3u;
		const float sd_min = std::min(p_a.v[channel], p_b.v[channel]);
		const float diff = p_a.v[i] - p_b.v[i];
		terms[i] = (diff * diff) / (1.0f + sd_min);
	}
	// Same horizontal reduction order as the AVX2 reference implementation.
	const float s0 = terms[0] + terms[4];
	const float s1 = terms[1] + terms[5];
	const float s2 = terms[2] + terms[6];
	const float s3 = terms[3] + terms[7];
	return (s0 + s1) + (s2 + s3);
#endif
}

// Scaled squared distance between two 4x4 decoded blocks, summed per channel
// and scaled by 1 / (1 + min(4 * stddev, ...)) for that channel.
float block_distance_squared(const Vec64u8 &p_a, const Vec64u8 &p_b,
		const Vec8f &p_summary_a, const Vec8f &p_summary_b) {
#if DSGD_BLER_HAVE_SSE2
	// Sum the squared per-channel differences over all 16 pixels. Each 16-byte
	// load covers 4 pixels; unpacklo/unpackhi produce two pixels per 16-bit
	// vector, and interleaving the two pixels makes madd_epi16 accumulate
	// [R, G, B, A] sums in four 32-bit lanes.
	const __m128i zero = _mm_setzero_si128();
	__m128i total = _mm_setzero_si128();
	for (uint32_t offset = 0; offset < 64; offset += 16) {
		const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p_a.bytes + offset));
		const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p_b.bytes + offset));
		const __m128i d_lo = _mm_sub_epi16(_mm_unpacklo_epi8(a, zero), _mm_unpacklo_epi8(b, zero));
		const __m128i d_hi = _mm_sub_epi16(_mm_unpackhi_epi8(a, zero), _mm_unpackhi_epi8(b, zero));
		const __m128i i_lo = _mm_unpacklo_epi16(d_lo, _mm_srli_si128(d_lo, 8));
		const __m128i i_hi = _mm_unpacklo_epi16(d_hi, _mm_srli_si128(d_hi, 8));
		total = _mm_add_epi32(total, _mm_madd_epi16(i_lo, i_lo));
		total = _mm_add_epi32(total, _mm_madd_epi16(i_hi, i_hi));
	}
	const __m128 a_sd = _mm_loadu_ps(p_summary_a.v);
	const __m128 b_sd = _mm_loadu_ps(p_summary_b.v);
	const __m128 scale_sq = _mm_rcp_ps(_mm_add_ps(_mm_min_ps(a_sd, b_sd), _mm_set1_ps(1.0f)));
	const __m128 scaled = _mm_mul_ps(_mm_cvtepi32_ps(total), scale_sq);
	const float t0 = _mm_cvtss_f32(scaled);
	const float t1 = _mm_cvtss_f32(_mm_shuffle_ps(scaled, scaled, 0x55));
	const float t2 = _mm_cvtss_f32(_mm_shuffle_ps(scaled, scaled, 0xAA));
	const float t3 = _mm_cvtss_f32(_mm_shuffle_ps(scaled, scaled, 0xFF));
	return (t0 + t1) + (t2 + t3);
#else
	uint32_t channel_sum_sq[4] = { 0, 0, 0, 0 };
	for (uint32_t i = 0; i < 16; ++i) {
		for (uint32_t c = 0; c < 4; ++c) {
			const int32_t diff = static_cast<int32_t>(p_a.bytes[i * 4 + c]) -
					static_cast<int32_t>(p_b.bytes[i * 4 + c]);
			channel_sum_sq[c] += static_cast<uint32_t>(diff * diff);
		}
	}
	float terms[4];
	for (uint32_t c = 0; c < 4; ++c) {
		const float sd_min = std::min(p_summary_a.v[c], p_summary_b.v[c]);
		terms[c] = static_cast<float>(channel_sum_sq[c]) / (1.0f + sd_min);
	}
	return (terms[0] + terms[1]) + (terms[2] + terms[3]);
#endif
}

struct ClusterState {
	uint32_t num_blocks = 0;
	Vec64u8 *blocks = nullptr;
	std::vector<Vec8f> summaries;
	uint32_t window = 0;
	std::vector<uint64_t> paired;
	uint8_t *encoded = nullptr;
	uint32_t block_bytes = 0;
	uint32_t merge_count = 0;
	float worst_distance = 0.0f;
	float total_distance = 0.0f;
};

bool is_paired(const ClusterState &p_state, uint32_t p_index) {
	return (p_state.paired[p_index >> 6] & (1ULL << (p_index & 63u))) != 0;
}

void set_paired(ClusterState &p_state, uint32_t p_index) {
	p_state.paired[p_index >> 6] |= (1ULL << (p_index & 63u));
}

void merge_block_range(ClusterState &p_state, uint32_t p_block_start, uint32_t p_block_end,
		float p_current_distance_limit, uint32_t &r_local_merge_count,
		float &r_local_worst_distance, float &r_local_total_distance) {
	for (uint32_t idx1 = p_block_start + 1; idx1 < p_block_end; ++idx1) {
		if (is_paired(p_state, idx1)) {
			continue;
		}

		Vec64u8 &block1 = p_state.blocks[idx1];
		Vec8f &summary1 = p_state.summaries[idx1];

		float best = p_current_distance_limit;
		uint32_t best_idx = std::numeric_limits<uint32_t>::max();

		const uint32_t base = (idx1 >= p_state.window + p_block_start)
				? (idx1 + 1 - p_state.window)
				: p_block_start;
		for (uint32_t idx2 = base; idx2 < idx1; ++idx2) {
			const Vec8f &summary2 = p_state.summaries[idx2];
			const float min_dist = summary_distance_squared(summary1, summary2);
			if (min_dist > best) {
				continue;
			}
			const float dist = block_distance_squared(block1, p_state.blocks[idx2], summary1, summary2);
			if (dist <= best) {
				best = dist;
				best_idx = idx2;
			}
		}
		if (best < p_current_distance_limit && best_idx != std::numeric_limits<uint32_t>::max()) {
			block1 = p_state.blocks[best_idx];
			summary1 = p_state.summaries[best_idx];
			std::memcpy(p_state.encoded + static_cast<size_t>(idx1) * p_state.block_bytes,
					p_state.encoded + static_cast<size_t>(best_idx) * p_state.block_bytes,
					p_state.block_bytes);
			set_paired(p_state, idx1);
			set_paired(p_state, best_idx);
			++r_local_merge_count;
			r_local_worst_distance = std::max(r_local_worst_distance, best);
			r_local_total_distance += best;
		}
	}
}

struct MergeJob {
	ClusterState *state = nullptr;
	float current_distance_limit = 0.0f;
	uint32_t num_segments = 0;
	std::atomic<uint32_t> next_segment{ 0 };
	std::vector<uint32_t> segment_merge_count;
	std::vector<float> segment_worst_distance;
	std::vector<float> segment_total_distance;
};

void merge_blocks(ClusterState &p_state, float p_current_distance_limit) {
	if (p_state.num_blocks < 2 || p_state.window == 0) {
		return;
	}
	const uint32_t num_segments = (p_state.num_blocks + p_state.window - 1) / p_state.window;
	MergeJob job;
	job.state = &p_state;
	job.current_distance_limit = p_current_distance_limit;
	job.num_segments = num_segments;
	job.segment_merge_count.assign(num_segments, 0);
	job.segment_worst_distance.assign(num_segments, p_state.worst_distance);
	job.segment_total_distance.assign(num_segments, 0.0f);

	auto job_fn = [](void *p_user, uint32_t) {
		MergeJob *job_ptr = static_cast<MergeJob *>(p_user);
		ClusterState *state = job_ptr->state;
		while (true) {
			const uint32_t segment = job_ptr->next_segment.fetch_add(1, std::memory_order_relaxed);
			if (segment >= job_ptr->num_segments) {
				break;
			}
			const uint32_t start_block = segment * state->window;
			const uint32_t end_block = std::min(start_block + state->window, state->num_blocks);
			uint32_t local_merge_count = 0;
			float local_worst_distance = state->worst_distance;
			float local_total_distance = 0.0f;
			merge_block_range(*state, start_block, end_block, job_ptr->current_distance_limit,
					local_merge_count, local_worst_distance, local_total_distance);
			job_ptr->segment_merge_count[segment] = local_merge_count;
			job_ptr->segment_worst_distance[segment] = local_worst_distance;
			job_ptr->segment_total_distance[segment] = local_total_distance;
		}
	};

	const int pool_capacity = dsgd_get_pool_capacity();
	const uint32_t workers = std::min<uint32_t>(
			static_cast<uint32_t>(std::max(1, pool_capacity)), num_segments);
	dsgd_parallel_for(&job, job_fn, workers);

	for (uint32_t segment = 0; segment < num_segments; ++segment) {
		p_state.merge_count += job.segment_merge_count[segment];
		p_state.worst_distance = std::max(p_state.worst_distance, job.segment_worst_distance[segment]);
		p_state.total_distance += job.segment_total_distance[segment];
	}
}

bool decode_bc_mip_grouped(const uint8_t *p_mip_bytes, uint32_t p_blocks_x, uint32_t p_blocks_y,
		int p_image_format, uint32_t p_element_bytes, std::vector<uint8_t> &r_grouped) {
	const uint32_t block_count = p_blocks_x * p_blocks_y;
	const uint32_t padded_width = p_blocks_x * 4u;
	const uint32_t padded_height = p_blocks_y * 4u;
	if (block_count == 0 || block_count > kBLERMaxMipBlocks || padded_width == 0 ||
			padded_height == 0 || p_element_bytes == 0) {
		return false;
	}
	const int64_t mip_bytes_count = static_cast<int64_t>(block_count) * p_element_bytes;
	if (mip_bytes_count <= 0 || mip_bytes_count > 512LL * 1024LL * 1024LL) {
		return false;
	}

	PackedByteArray mip_data;
	mip_data.resize(mip_bytes_count);
	std::memcpy(mip_data.ptrw(), p_mip_bytes, static_cast<size_t>(mip_bytes_count));

	Ref<Image> image = Image::create_from_data(static_cast<int32_t>(padded_width),
			static_cast<int32_t>(padded_height), false, static_cast<Image::Format>(p_image_format),
			mip_data);
	if (!image.is_valid() || image->is_empty()) {
		return false;
	}
	if (image->is_compressed() && image->decompress() != OK) {
		return false;
	}
	if (image->is_compressed()) {
		return false;
	}
	if (image->get_format() != Image::FORMAT_RGBA8) {
		image->convert(Image::FORMAT_RGBA8);
	}
	if (image->get_format() != Image::FORMAT_RGBA8) {
		return false;
	}

	const PackedByteArray rgba = image->get_data();
	const int64_t expected_rgba_size = static_cast<int64_t>(padded_width) *
			static_cast<int64_t>(padded_height) * 4LL;
	if (rgba.size() != expected_rgba_size) {
		return false;
	}

	r_grouped.resize(static_cast<size_t>(block_count) * 64u);
	const uint8_t *src = rgba.ptr();
	for (uint32_t by = 0; by < p_blocks_y; ++by) {
		for (uint32_t bx = 0; bx < p_blocks_x; ++bx) {
			const size_t block_index = static_cast<size_t>(by) * p_blocks_x + bx;
			uint8_t *dst_block = r_grouped.data() + block_index * 64u;
			for (uint32_t row = 0; row < 4; ++row) {
				const size_t src_y = static_cast<size_t>(by * 4u + row);
				const size_t src_x = static_cast<size_t>(bx * 4u);
				const uint8_t *src_row = src + (src_y * padded_width + src_x) * 4u;
				std::memcpy(dst_block + row * 16u, src_row, 16u);
			}
		}
	}
	return true;
}

bool compute_mip_chain_natural_size(int p_width, int p_height, int p_image_format, int p_mip_count,
		uint64_t &r_size) {
	const uint32_t element_bytes = BLERConditioner::bc_element_size_bytes(p_image_format);
	if (element_bytes == 0 || p_width <= 0 || p_height <= 0 || p_mip_count <= 0 ||
			p_mip_count > kBLERMaxMipCount) {
		return false;
	}
	uint64_t total = 0;
	uint32_t mip_width = static_cast<uint32_t>(p_width);
	uint32_t mip_height = static_cast<uint32_t>(p_height);
	for (int mip = 0; mip < p_mip_count; ++mip) {
		if (mip_width > 16384u || mip_height > 16384u) {
			return false;
		}
		const uint64_t blocks_x = (static_cast<uint64_t>(mip_width) + 3ULL) / 4ULL;
		const uint64_t blocks_y = (static_cast<uint64_t>(mip_height) + 3ULL) / 4ULL;
		if (blocks_x == 0 || blocks_y == 0 || blocks_x > 4096ULL || blocks_y > 4096ULL) {
			return false;
		}
		const uint64_t mip_size = blocks_x * blocks_y * static_cast<uint64_t>(element_bytes);
		if (total > std::numeric_limits<uint64_t>::max() - mip_size) {
			return false;
		}
		total += mip_size;
		mip_width = std::max(1u, mip_width / 2u);
		mip_height = std::max(1u, mip_height / 2u);
	}
	r_size = total;
	return true;
}

} // namespace

bool BLERConditioner::is_supported_image_format(int p_image_format) {
	return bc_element_size_bytes(p_image_format) != 0;
}

uint32_t BLERConditioner::bc_element_size_bytes(int p_image_format) {
	switch (p_image_format) {
		case Image::FORMAT_DXT1:
		case Image::FORMAT_RGTC_R:
			return 8u;
		case Image::FORMAT_DXT5:
		case Image::FORMAT_RGTC_RG:
		case Image::FORMAT_BPTC_RGBA:
			return 16u;
		default:
			return 0u;
	}
}

void BLERConditioner::condition_blocks(uint8_t *p_encoded_data, uint32_t p_num_blocks,
		uint32_t p_bc_element_size_bytes, uint8_t *p_decoded_block_grouped,
		float p_unique_block_reduce, float p_max_dist_sq, float p_avg_dist_sq) {
	if (p_encoded_data == nullptr || p_decoded_block_grouped == nullptr) {
		return;
	}
	if (p_num_blocks < 2 || (p_bc_element_size_bytes != 8u && p_bc_element_size_bytes != 16u)) {
		return;
	}
	if (!(p_unique_block_reduce > 0.0f) || !std::isfinite(p_unique_block_reduce) ||
			!std::isfinite(p_max_dist_sq) || p_max_dist_sq <= 0.0f ||
			!std::isfinite(p_avg_dist_sq) || p_avg_dist_sq <= 0.0f) {
		return;
	}

	uint32_t window = kBLERWindowBytes / p_bc_element_size_bytes;
	window &= ~(kBLERWindowAlignBlocks - 1u);
	if (window == 0) {
		return;
	}
	if (p_num_blocks > kBLERMaxMipBlocks) {
		return;
	}

	ClusterState state;
	state.num_blocks = p_num_blocks;
	state.blocks = reinterpret_cast<Vec64u8 *>(p_decoded_block_grouped);
	state.window = window;
	state.encoded = p_encoded_data;
	state.block_bytes = p_bc_element_size_bytes;
	state.summaries.resize(p_num_blocks);
	for (uint32_t i = 0; i < p_num_blocks; ++i) {
		state.summaries[i] = block_summary(state.blocks[i]);
	}
	state.paired.assign((static_cast<size_t>(p_num_blocks) + 63u) / 64u, 0u);

	const uint32_t target_duplicate_blocks =
			static_cast<uint32_t>(p_unique_block_reduce * static_cast<float>(p_num_blocks));
	float current_distance_limit = std::min(kBLERStartDistance, p_max_dist_sq);
	for (;;) {
		merge_blocks(state, current_distance_limit);
		if (state.merge_count > target_duplicate_blocks ||
				current_distance_limit >= p_max_dist_sq ||
				state.total_distance >= static_cast<float>(p_num_blocks) * p_avg_dist_sq) {
			break;
		}
		current_distance_limit *= kBLERDistanceStep;
	}
}

PackedByteArray BLERConditioner::condition(const PackedByteArray &p_raw_data, int p_width,
		int p_height, int p_image_format, int p_mip_count, int p_reduction_percent) {
	if (p_reduction_percent <= 0 || p_raw_data.is_empty()) {
		return p_raw_data;
	}
	const uint32_t element_bytes = bc_element_size_bytes(p_image_format);
	if (element_bytes == 0) {
		return p_raw_data;
	}
	uint64_t natural_size = 0;
	if (!compute_mip_chain_natural_size(p_width, p_height, p_image_format, p_mip_count, natural_size)) {
		return p_raw_data;
	}
	if (static_cast<int64_t>(natural_size) != p_raw_data.size()) {
		return p_raw_data;
	}
	const uint64_t base_blocks_x = (static_cast<uint64_t>(p_width) + 3ULL) / 4ULL;
	const uint64_t base_blocks_y = (static_cast<uint64_t>(p_height) + 3ULL) / 4ULL;
	if (base_blocks_x * base_blocks_y > kBLERMaxMipBlocks) {
		return p_raw_data;
	}

	const float reduction = static_cast<float>(std::clamp(p_reduction_percent, 0, 100)) / 100.0f;
	if (reduction <= 0.0f) {
		return p_raw_data;
	}

	PackedByteArray output = p_raw_data;
	uint8_t *out_ptr = output.ptrw();
	const uint8_t *src_ptr = p_raw_data.ptr();
	uint64_t offset = 0;
	uint32_t mip_width = static_cast<uint32_t>(p_width);
	uint32_t mip_height = static_cast<uint32_t>(p_height);
	for (int mip = 0; mip < p_mip_count; ++mip) {
		const uint32_t blocks_x = (mip_width + 3u) / 4u;
		const uint32_t blocks_y = (mip_height + 3u) / 4u;
		const uint32_t block_count = blocks_x * blocks_y;
		const uint64_t mip_size = static_cast<uint64_t>(block_count) * element_bytes;
		std::vector<uint8_t> grouped;
		if (decode_bc_mip_grouped(src_ptr + offset, blocks_x, blocks_y, p_image_format,
					element_bytes, grouped)) {
			condition_blocks(out_ptr + offset, block_count, element_bytes, grouped.data(), reduction);
		}
		offset += mip_size;
		mip_width = std::max(1u, mip_width / 2u);
		mip_height = std::max(1u, mip_height / 2u);
	}
	return output;
}

} // namespace godot
