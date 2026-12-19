// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Portions of the block clustering algorithm are derived from Microsoft's
// Game Asset Conditioning Library (GACL) 1.2.0, Copyright (c) Microsoft
// Corporation, licensed under the MIT License. See THIRD_PARTY_NOTICES.txt.

#ifndef BLER_CONDITIONER_H
#define BLER_CONDITIONER_H

#include <godot_cpp/variant/packed_byte_array.hpp>

#include <cstdint>

namespace godot {

// Import-time lossy Block-Level Entropy Reduction (BLER) for tightly packed
// BCn mip chains. Output is ordinary BCn data, so runtime loading needs no
// reverse transform. The pass only mutates encoded blocks and never changes
// texture dimensions, format, mip count, or payload size.
class BLERConditioner {
public:
	// Supported formats are BC1 (DXT1), BC3 (DXT5), BC4 (RGTC_R),
	// BC5 (RGTC_RG), and BC7 (BPTC_RGBA). Everything else is skipped.
	static bool is_supported_image_format(int p_image_format);
	static uint32_t bc_element_size_bytes(int p_image_format);

	// Applies BLER to every supported mip in a natural (tightly packed) BCn
	// mip chain. p_reduction_percent is clamped to [0, 100]; 0 returns
	// p_raw_data unchanged. Unsupported or uncompressed formats, invalid
	// parameters, and inputs whose byte size does not match the declared mip
	// layout are returned unchanged so callers can fall back safely.
	static PackedByteArray condition(const PackedByteArray &p_raw_data, int p_width, int p_height,
			int p_image_format, int p_mip_count, int p_reduction_percent);

	// Pure block-level pass on one mip. p_encoded_data is modified in place
	// (p_bc_element_size_bytes * p_num_blocks bytes) and p_decoded_block_grouped
	// holds 64 RGBA8 bytes per block in 4x4 block order (updated as blocks
	// merge). No engine objects are touched, so native tests can call this
	// directly. The distance limits default to GACL 1.2.0's BLER defaults.
	static void condition_blocks(uint8_t *p_encoded_data, uint32_t p_num_blocks,
			uint32_t p_bc_element_size_bytes, uint8_t *p_decoded_block_grouped,
			float p_unique_block_reduce, float p_max_dist_sq = 256.0f, float p_avg_dist_sq = 32.0f);
};

} // namespace godot

#endif // BLER_CONDITIONER_H
