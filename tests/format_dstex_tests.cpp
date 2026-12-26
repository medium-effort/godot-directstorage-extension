#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "formats/dstex_format.h"
#include "compression/bler_conditioner.h"
#include "compression/zstd_codec.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/variant/color.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// Spike suite: pure DSTex helpers only — no engine singletons, no files.
// Real API from src/formats/dstex_format.h (verified):
//   struct DSTexHeader, DSTex::get_mip_layout, DSTex::is_format_supported.
// Dictionary read_header(const String &) needs a file + engine FileAccess,
// so it is deliberately NOT called here (covered by headless GDScript tests).

GDEX_TEST(dstex, mip_layout_row_pitch_256_aligned) {
    auto layout = godot::DSTex::get_mip_layout(1024, 1024, godot::Image::FORMAT_DXT5);
    GDEX_EXPECT_EQ(layout.row_pitch % 256, 0);
}
GDEX_TEST(dstex, unsupported_format_rejected) {
    GDEX_EXPECT_FALSE(godot::DSTex::is_format_supported(godot::Image::FORMAT_MAX));
}

GDEX_TEST(dstex, supported_block_formats_accepted) {
    GDEX_EXPECT_TRUE(godot::DSTex::is_format_supported(godot::Image::FORMAT_DXT1));
    GDEX_EXPECT_TRUE(godot::DSTex::is_format_supported(godot::Image::FORMAT_DXT5));
    GDEX_EXPECT_TRUE(godot::DSTex::is_format_supported(godot::Image::FORMAT_RGBA8));
    GDEX_EXPECT_TRUE(godot::DSTex::is_format_supported(godot::Image::FORMAT_BPTC_RGBA));
}

GDEX_TEST(dstex, header_packed_layout_matches_spec) {
    // #pragma pack(1): 4 + 2 + 2 + 4 + 4 + 4 + 4 + 8 + 8 + 8 = 48 bytes.
    GDEX_EXPECT_EQ(sizeof(godot::DSTexHeader), 48u);
    // "DTEX" little-endian tag.
    godot::DSTexHeader header{};
    header.magic = 0x58455444u;
    header.version = 1;
    GDEX_EXPECT_EQ(header.magic, 0x58455444u);
    GDEX_EXPECT_EQ(header.version, 1);
}

GDEX_TEST(dstex, mip_layout_uncompressed_rgba8_math) {
    auto layout = godot::DSTex::get_mip_layout(256, 4, godot::Image::FORMAT_RGBA8);
    GDEX_EXPECT_EQ(layout.source_row_bytes, 1024ULL);
    GDEX_EXPECT_EQ(layout.row_count, 4ULL);
    GDEX_EXPECT_EQ(layout.row_pitch, 1024ULL);
    GDEX_EXPECT_EQ(layout.row_pitch % 256ULL, 0ULL);
    GDEX_EXPECT_EQ(layout.source_size, 4096ULL);
    GDEX_EXPECT_EQ(layout.footprint_size, 4096ULL);
}

GDEX_TEST(dstex, mip_layout_zero_extent_is_empty) {
    auto layout = godot::DSTex::get_mip_layout(0, 0, godot::Image::FORMAT_DXT5);
    GDEX_EXPECT_EQ(layout.row_pitch, 0ULL);
    GDEX_EXPECT_EQ(layout.footprint_size, 0ULL);
    GDEX_EXPECT_EQ(layout.source_size, 0ULL);
}

// Hostile header caps are pure integer checks — no texture file is
// allocated. A 64x64 RGBA8 mip chain is ~16 KiB; the "2 GiB claim" below is
// just a uint64 passed to the validator, costing zero storage.
GDEX_TEST(dstex, sane_sizes_accept_small_texture) {
    GDEX_EXPECT_TRUE(godot::dstex_sizes_are_sane(64, 64, 16384, 1000));
}

GDEX_TEST(dstex, sane_sizes_reject_2gib_claim) {
    const uint64_t two_gib = 1ULL << 31;
    GDEX_EXPECT_FALSE(godot::dstex_sizes_are_sane(64, 64, two_gib, 1000));
    GDEX_EXPECT_FALSE(godot::dstex_sizes_are_sane(64, 64, 16384, two_gib));
}

GDEX_TEST(dstex, sane_sizes_reject_oversize_dim) {
    GDEX_EXPECT_FALSE(godot::dstex_sizes_are_sane(65535, 65535, 16384, 1000));
    GDEX_EXPECT_FALSE(godot::dstex_sizes_are_sane(0, 64, 16384, 1000));
}

// Phase 1 loader share policy: counterpart-only sRGB share via
// DSTex::get_srgb_rd_format(). Linear color formats map to their sRGB
// counterpart; already-sRGB returns itself (caller skips self-share as
// no-op); non-color data formats (floats, BC4/BC5/BC6, R16 family) return
// themselves and are skipped by the caller.
GDEX_TEST(dstex, srgb_counterpart_linear_maps_to_srgb) {
    using RD = godot::RenderingDevice;
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_R8G8B8A8_UNORM), (int)RD::DATA_FORMAT_R8G8B8A8_SRGB);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_BC1_RGB_UNORM_BLOCK), (int)RD::DATA_FORMAT_BC1_RGB_SRGB_BLOCK);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_BC3_UNORM_BLOCK), (int)RD::DATA_FORMAT_BC3_SRGB_BLOCK);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_BC7_UNORM_BLOCK), (int)RD::DATA_FORMAT_BC7_SRGB_BLOCK);
}

GDEX_TEST(dstex, srgb_counterpart_already_srgb_returns_self) {
    using RD = godot::RenderingDevice;
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_R8G8B8A8_SRGB), (int)RD::DATA_FORMAT_R8G8B8A8_SRGB);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_BC7_SRGB_BLOCK), (int)RD::DATA_FORMAT_BC7_SRGB_BLOCK);
    GDEX_EXPECT_TRUE(godot::DSTex::is_rd_format_srgb(RD::DATA_FORMAT_R8G8B8A8_SRGB));
    GDEX_EXPECT_TRUE(godot::DSTex::is_rd_format_srgb(RD::DATA_FORMAT_BC7_SRGB_BLOCK));
    GDEX_EXPECT_FALSE(godot::DSTex::is_rd_format_srgb(RD::DATA_FORMAT_R8G8B8A8_UNORM));
    GDEX_EXPECT_FALSE(godot::DSTex::is_rd_format_srgb(RD::DATA_FORMAT_BC7_UNORM_BLOCK));
}

GDEX_TEST(dstex, srgb_counterpart_noncolor_returns_self_for_skip) {
    using RD = godot::RenderingDevice;
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_R32_SFLOAT), (int)RD::DATA_FORMAT_R32_SFLOAT);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_BC4_UNORM_BLOCK), (int)RD::DATA_FORMAT_BC4_UNORM_BLOCK);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_BC6H_SFLOAT_BLOCK), (int)RD::DATA_FORMAT_BC6H_SFLOAT_BLOCK);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_R8_UNORM), (int)RD::DATA_FORMAT_R8_UNORM);
    GDEX_EXPECT_EQ(godot::DSTex::get_srgb_rd_format(RD::DATA_FORMAT_R8G8_UNORM), (int)RD::DATA_FORMAT_R8G8_UNORM);
    GDEX_EXPECT_FALSE(godot::DSTex::is_rd_format_srgb(RD::DATA_FORMAT_R32_SFLOAT));
    GDEX_EXPECT_FALSE(godot::DSTex::is_rd_format_srgb(RD::DATA_FORMAT_R8_UNORM));
    GDEX_EXPECT_FALSE(godot::DSTex::is_rd_format_srgb(RD::DATA_FORMAT_R8G8_UNORM));
}

GDEX_TEST(dstex, srgb_counterpart_exhaustive_image_formats_matrix) {
    using RD = godot::RenderingDevice;
    using Image = godot::Image;
    for (int fmt = 0; fmt < Image::FORMAT_MAX; ++fmt) {
        if (!godot::DSTex::is_format_supported(fmt)) {
            continue;
        }
        int rd_linear = godot::DSTex::godot_format_to_rd_format(fmt, false);
        int rd_srgb = godot::DSTex::godot_format_to_rd_format(fmt, true);

        // Neither linear nor sRGB mapping must ever produce invalid D3D12 sRGB formats (Q44)
        GDEX_EXPECT_NE(rd_linear, (int)RD::DATA_FORMAT_R8_SRGB);
        GDEX_EXPECT_NE(rd_linear, (int)RD::DATA_FORMAT_R8G8_SRGB);
        GDEX_EXPECT_NE(rd_linear, (int)RD::DATA_FORMAT_R8G8B8_SRGB);
        GDEX_EXPECT_NE(rd_linear, (int)RD::DATA_FORMAT_B8G8R8_SRGB);

        GDEX_EXPECT_NE(rd_srgb, (int)RD::DATA_FORMAT_R8_SRGB);
        GDEX_EXPECT_NE(rd_srgb, (int)RD::DATA_FORMAT_R8G8_SRGB);
        GDEX_EXPECT_NE(rd_srgb, (int)RD::DATA_FORMAT_R8G8B8_SRGB);
        GDEX_EXPECT_NE(rd_srgb, (int)RD::DATA_FORMAT_B8G8R8_SRGB);

        if (rd_linear != (int)RD::DATA_FORMAT_MAX) {
            int counterpart = godot::DSTex::get_srgb_rd_format(rd_linear);
            GDEX_EXPECT_NE(counterpart, (int)RD::DATA_FORMAT_R8_SRGB);
            GDEX_EXPECT_NE(counterpart, (int)RD::DATA_FORMAT_R8G8_SRGB);
            GDEX_EXPECT_NE(counterpart, (int)RD::DATA_FORMAT_R8G8B8_SRGB);
            GDEX_EXPECT_NE(counterpart, (int)RD::DATA_FORMAT_B8G8R8_SRGB);

            // If counterpart differs from rd_linear, it must be an allowed D3D12 sRGB format
            if (counterpart != rd_linear && counterpart != (int)RD::DATA_FORMAT_MAX) {
                bool is_allowed_d3d12_srgb = (
                    counterpart == (int)RD::DATA_FORMAT_R8G8B8A8_SRGB ||
                    counterpart == (int)RD::DATA_FORMAT_B8G8R8A8_SRGB ||
                    counterpart == (int)RD::DATA_FORMAT_A8B8G8R8_SRGB_PACK32 ||
                    counterpart == (int)RD::DATA_FORMAT_BC1_RGB_SRGB_BLOCK ||
                    counterpart == (int)RD::DATA_FORMAT_BC1_RGBA_SRGB_BLOCK ||
                    counterpart == (int)RD::DATA_FORMAT_BC2_SRGB_BLOCK ||
                    counterpart == (int)RD::DATA_FORMAT_BC3_SRGB_BLOCK ||
                    counterpart == (int)RD::DATA_FORMAT_BC7_SRGB_BLOCK ||
                    counterpart == (int)RD::DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK ||
                    counterpart == (int)RD::DATA_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK ||
                    counterpart == (int)RD::DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK
                );
                GDEX_EXPECT_TRUE(is_allowed_d3d12_srgb);
            }
        }
    }
}

GDEX_TEST(dstex, normalize_image) {
    godot::Ref<godot::Image> image = godot::Image::create(4, 4, false, godot::Image::FORMAT_RGBA8);
    GDEX_EXPECT_TRUE(image.is_valid());

    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            image->set_pixel(x, y, godot::Color(0.9f, 0.2f, 0.3f, 0.5f));
        }
    }

    godot::DSTex::normalize_image(image);

    const godot::Color c = image->get_pixel(2, 2);
    const float nx = c.r * 2.0f - 1.0f;
    const float ny = c.g * 2.0f - 1.0f;
    const float nz = c.b * 2.0f - 1.0f;
    const float length = std::sqrt(nx * nx + ny * ny + nz * nz);
    // 8-bit channel quantization bounds the achievable precision.
    GDEX_EXPECT_NEAR(length, 1.0f, 5e-3f);
    // Alpha is not a vector component and must survive normalization.
    GDEX_EXPECT_NEAR(c.a, 0.5f, 2e-3f);
}

// Phase 3 item 3: DSTex::remap_channels mirrors
// ResourceImporterTexture::_remap_channels (REMAP_R..REMAP_1 = 0..10).
GDEX_TEST(dstex, remap_channels_swap_red_blue) {
    godot::Ref<godot::Image> image = godot::Image::create(2, 2, false, godot::Image::FORMAT_RGBA8);
    GDEX_EXPECT_TRUE(image.is_valid());
    image->set_pixel(0, 0, godot::Color(0.1f, 0.2f, 0.3f, 0.4f));
    image->set_pixel(1, 1, godot::Color(0.5f, 0.6f, 0.7f, 0.8f));

    // Blue, Green, Red, Alpha: swap R and B, keep G and A.
    godot::DSTex::remap_channels(image, 2, 1, 0, 3);

    const godot::Color a = image->get_pixel(0, 0);
    GDEX_EXPECT_NEAR(a.r, 0.3f, 2e-3f);
    GDEX_EXPECT_NEAR(a.g, 0.2f, 2e-3f);
    GDEX_EXPECT_NEAR(a.b, 0.1f, 2e-3f);
    GDEX_EXPECT_NEAR(a.a, 0.4f, 2e-3f);
    const godot::Color b = image->get_pixel(1, 1);
    GDEX_EXPECT_NEAR(b.r, 0.7f, 2e-3f);
    GDEX_EXPECT_NEAR(b.b, 0.5f, 2e-3f);
}

GDEX_TEST(dstex, remap_channels_invert_zero_one) {
    godot::Ref<godot::Image> image = godot::Image::create(1, 1, false, godot::Image::FORMAT_RGBA8);
    GDEX_EXPECT_TRUE(image.is_valid());
    image->set_pixel(0, 0, godot::Color(0.25f, 0.5f, 0.75f, 1.0f));

    // Inverted Red, Zero, One, Alpha. Epsilon is wide because the value
    // quantizes twice (store 0.25, then store the inversion).
    godot::DSTex::remap_channels(image, 4, 9, 10, 3);

    const godot::Color c = image->get_pixel(0, 0);
    GDEX_EXPECT_NEAR(c.r, 0.75f, 5e-3f);
    GDEX_EXPECT_NEAR(c.g, 0.0f, 5e-3f);
    GDEX_EXPECT_NEAR(c.b, 1.0f, 5e-3f);
    GDEX_EXPECT_NEAR(c.a, 1.0f, 5e-3f);
}

GDEX_TEST(dstex, remap_channels_identity_is_noop) {
    godot::Ref<godot::Image> image = godot::Image::create(2, 2, false, godot::Image::FORMAT_RGBA8);
    GDEX_EXPECT_TRUE(image.is_valid());
    image->set_pixel(0, 0, godot::Color(0.1f, 0.2f, 0.3f, 0.4f));

    godot::DSTex::remap_channels(image, 0, 1, 2, 3);

    GDEX_EXPECT_EQ((int64_t)image->get_format(), (int64_t)godot::Image::FORMAT_RGBA8);
    const godot::Color c = image->get_pixel(0, 0);
    GDEX_EXPECT_NEAR(c.r, 0.1f, 2e-3f);
    GDEX_EXPECT_NEAR(c.g, 0.2f, 2e-3f);
    GDEX_EXPECT_NEAR(c.b, 0.3f, 2e-3f);
    GDEX_EXPECT_NEAR(c.a, 0.4f, 2e-3f);
}

GDEX_TEST(dstex, remap_channels_r8_identity_keeps_format) {
    // The early-out must not expand single-channel formats on identity:
    // R8 assets stay R8 (the importer relies on this for mode-1 payloads).
    godot::Ref<godot::Image> image = godot::Image::create(4, 4, false, godot::Image::FORMAT_R8);
    GDEX_EXPECT_TRUE(image.is_valid());

    godot::DSTex::remap_channels(image, 0, 1, 2, 3);

    GDEX_EXPECT_EQ((int64_t)image->get_format(), (int64_t)godot::Image::FORMAT_R8);
}

GDEX_TEST(dstex, remap_channels_r8_to_rg_on_demand) {
    // Requesting green output from an R8 image expands channels like the engine
    // (R8 -> RG8, not RGBA8); the pixel loop then reads the expanded image.
    godot::Ref<godot::Image> image = godot::Image::create(2, 2, false, godot::Image::FORMAT_R8);
    GDEX_EXPECT_TRUE(image.is_valid());
    image->set_pixel(0, 0, godot::Color(0.5f, 0.0f, 0.0f, 1.0f));

    // Red, Red, Zero, One: green reads red.
    godot::DSTex::remap_channels(image, 0, 0, 9, 10);

    GDEX_EXPECT_EQ((int64_t)image->get_format(), (int64_t)godot::Image::FORMAT_RG8);
    const godot::Color c = image->get_pixel(0, 0);
    GDEX_EXPECT_NEAR(c.r, 0.5f, 2e-3f);
    GDEX_EXPECT_NEAR(c.g, 0.5f, 2e-3f);
    GDEX_EXPECT_NEAR(c.b, 0.0f, 2e-3f);
    GDEX_EXPECT_NEAR(c.a, 1.0f, 2e-3f);
}

GDEX_TEST(dstex, bler_condition_blocks_merges_similar_blocks) {
    const uint32_t block_count = 4;
    std::vector<uint8_t> decoded(block_count * 64, 0);
    std::vector<uint8_t> encoded(block_count * 16, 0);
    const uint8_t fills[block_count] = { 100, 100, 200, 200 };
    for (uint32_t b = 0; b < block_count; ++b) {
        for (uint32_t i = 0; i < 64; ++i) {
            decoded[b * 64 + i] = fills[b];
        }
        for (uint32_t i = 0; i < 16; ++i) {
            encoded[b * 16 + i] = static_cast<uint8_t>(b * 16 + i + 1);
        }
    }
    const std::vector<uint8_t> before = encoded;
    godot::BLERConditioner::condition_blocks(encoded.data(), block_count, 16,
            decoded.data(), 0.25f);
    GDEX_EXPECT_TRUE(encoded != before);
    for (uint32_t i = 0; i < 16; ++i) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(encoded[16 + i]),
                static_cast<int64_t>(encoded[i]));
        GDEX_EXPECT_EQ(static_cast<int64_t>(encoded[48 + i]),
                static_cast<int64_t>(encoded[32 + i]));
    }
}

GDEX_TEST(dstex, bler_condition_wrapper_skips_unsupported_and_conditions_bc4) {
    // 8x8 BC4 (RGTC_R) has four 8-byte blocks. Two pairs differ by one in the
    // red endpoint, which is close enough for the default BLER distance limits.
    godot::PackedByteArray payload;
    payload.resize(32);
    uint8_t *data = payload.ptrw();
    const uint8_t endpoints[4][2] = { { 100, 100 }, { 101, 101 }, { 200, 200 }, { 201, 201 } };
    for (uint32_t b = 0; b < 4; ++b) {
        std::memset(data + b * 8, 0, 8);
        data[b * 8] = endpoints[b][0];
        data[b * 8 + 1] = endpoints[b][1];
    }

    // Disabled, unsupported, uncompressed, and malformed inputs stay identical.
    GDEX_EXPECT_TRUE(godot::DSTex::bler_condition(payload, 8, 8,
                               godot::Image::FORMAT_RGTC_R, 1, 0) == payload);
    GDEX_EXPECT_TRUE(godot::DSTex::bler_condition(payload, 8, 8,
                               godot::Image::FORMAT_DXT3, 1, 25) == payload);
    GDEX_EXPECT_TRUE(godot::DSTex::bler_condition(payload, 8, 8,
                               godot::Image::FORMAT_RGBA8, 1, 25) == payload);
    GDEX_EXPECT_TRUE(godot::DSTex::bler_condition(payload, 8, 8,
                               godot::Image::FORMAT_RGTC_R, 1, 25).size() == 32);
    GDEX_EXPECT_TRUE(godot::DSTex::bler_condition(payload, 16, 16,
                               godot::Image::FORMAT_RGTC_R, 1, 25) == payload);

    godot::PackedByteArray conditioned = godot::DSTex::bler_condition(payload, 8, 8,
            godot::Image::FORMAT_RGTC_R, 1, 25);
    GDEX_ASSERT_EQ(conditioned.size(), payload.size());
    GDEX_EXPECT_TRUE(conditioned != payload);
    // The near-identical partner block is replaced by the earlier block's code.
    for (uint32_t i = 0; i < 8; ++i) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(conditioned[8 + i]),
                static_cast<int64_t>(conditioned[i]));
        GDEX_EXPECT_EQ(static_cast<int64_t>(conditioned[24 + i]),
                static_cast<int64_t>(conditioned[16 + i]));
    }

    // A second, single-block mip is too small to merge and stays byte-identical.
    godot::PackedByteArray multi_mip;
    multi_mip.resize(40);
    uint8_t *multi = multi_mip.ptrw();
    std::memcpy(multi, payload.ptr(), 32);
    std::memset(multi + 32, 0, 8);
    multi[32] = 150;
    multi[33] = 150;
    godot::PackedByteArray conditioned_multi = godot::DSTex::bler_condition(multi_mip, 8, 8,
            godot::Image::FORMAT_RGTC_R, 2, 25);
    GDEX_ASSERT_EQ(conditioned_multi.size(), multi_mip.size());
    const uint8_t *multi_out = conditioned_multi.ptr();
    for (uint32_t i = 0; i < 8; ++i) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(multi_out[32 + i]),
                static_cast<int64_t>(multi_mip[32 + i]));
    }
    GDEX_EXPECT_TRUE(conditioned_multi != multi_mip);
}

namespace {

// Builds an RGTC_R payload whose first p_pair_blocks blocks are equal-endpoint
// pairs. Both blocks in each pair decode to constant 100, but the odd block's
// index bits differ, so conditioning rewrites it to the even block's encoding.
godot::PackedByteArray make_bc4_bler_test_payload(int p_width, int p_height,
        int64_t p_pair_blocks) {
    const int64_t blocks_x = (p_width + 3) / 4;
    const int64_t blocks_y = (p_height + 3) / 4;
    const int64_t blocks = blocks_x * blocks_y;
    godot::PackedByteArray payload;
    payload.resize(blocks * 8);
    uint8_t *data = payload.ptrw();
    uint64_t odd_bits = 0;
    for (int p = 0; p < 16; ++p) {
        odd_bits |= (1ULL << (3 * p));
    }
    uint32_t state = 0x9E3779B9u;
    for (int64_t b = 0; b < blocks; ++b) {
        uint8_t *blk = data + b * 8;
        if (b < p_pair_blocks) {
            blk[0] = 100;
            blk[1] = 100;
            const uint64_t bits = ((b & 1) != 0) ? odd_bits : 0ULL;
            for (int i = 0; i < 6; ++i) {
                blk[2 + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFFu);
            }
        } else {
            for (int i = 0; i < 8; ++i) {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                blk[i] = static_cast<uint8_t>(state & 0xFFu);
            }
        }
    }
    return payload;
}

} // namespace

GDEX_TEST(dstex, bler_condition_skips_chain_above_block_cap) {
    // Healthy control: a small chain still conditions and merges its pairs.
    const godot::PackedByteArray control = make_bc4_bler_test_payload(64, 64, 256);
    const godot::PackedByteArray control_out = godot::DSTex::bler_condition(control, 64, 64,
            godot::Image::FORMAT_RGTC_R, 1, 1);
    GDEX_EXPECT_EQ(control_out.size(), control.size());
    GDEX_EXPECT_TRUE(control_out != control);
    for (int64_t i = 0; i < 8; ++i) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(control_out[8 + i]),
                static_cast<int64_t>(control_out[i]));
    }

    // Over-cap input: 1028 x 1024 BC4 blocks (1,052,672 blocks) exceeds the
    // 1,048,576-block working-set cap. The equal-endpoint pair prefix merges at
    // the 1% target in one pass, so a pre-fix run observes changed bytes and
    // fails the unchanged check.
    const int kWidth = 4112;
    const int kHeight = 4096;
    const int64_t kBlocks = 1028 * 1024;
    const godot::PackedByteArray payload =
            make_bc4_bler_test_payload(kWidth, kHeight, 24576);
    GDEX_ASSERT_EQ(payload.size(), kBlocks * 8);
    const godot::PackedByteArray original = payload;
    const godot::PackedByteArray conditioned = godot::DSTex::bler_condition(payload, kWidth,
            kHeight, godot::Image::FORMAT_RGTC_R, 1, 1);
    GDEX_EXPECT_EQ(conditioned.size(), payload.size());
    GDEX_EXPECT_TRUE(conditioned == payload);
    GDEX_EXPECT_TRUE(payload == original);
}

// The writer must never leave a truncated .dstex behind: a short file still
// carries a readable header and mip table, so a reader cannot tell it from a
// complete one. The injection drops bytes while the writer still reports
// success, which is why the final size verification is what gets exercised.
GDEX_TEST_T(dstex, write_failure_aborts, TAG_INTEGRATION) {
    const char *truncated_path = "user://gdextest_dstex_write_fail.dstex";
    const char *complete_path = "user://gdextest_dstex_write_ok.dstex";

    godot::PackedByteArray payload;
    payload.resize(64 * 64 * 4);
    uint32_t state = 0x9E3779B9u;
    for (int64_t i = 0; i < payload.size(); ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        payload[i] = static_cast<uint8_t>(state & 0xFF);
    }

    godot::Ref<godot::DSTex> failing;
    failing.instantiate();
    GDEX_ASSERT_TRUE(failing.is_valid());
    failing->_set_write_truncate_for_testing(8);
    GDEX_EXPECT_EQ(failing->write_to_file(godot::String(truncated_path), payload, 64, 64,
                           godot::Image::FORMAT_RGBA8, 1, 1),
            godot::ERR_FILE_CANT_WRITE);
    GDEX_EXPECT_FALSE(godot::FileAccess::file_exists(godot::String(truncated_path)));

    godot::Ref<godot::DSTex> clean;
    clean.instantiate();
    GDEX_ASSERT_TRUE(clean.is_valid());
    GDEX_EXPECT_EQ(clean->write_to_file(godot::String(complete_path), payload, 64, 64,
                           godot::Image::FORMAT_RGBA8, 1, 1),
            godot::OK);
    GDEX_ASSERT_TRUE(godot::FileAccess::file_exists(godot::String(complete_path)));

    godot::Dictionary header = clean->read_header(godot::String(complete_path));
    GDEX_EXPECT_TRUE(header.size() > 0);

    godot::Ref<godot::FileAccess> written = godot::FileAccess::open(godot::String(complete_path), godot::FileAccess::READ);
    GDEX_ASSERT_TRUE(written.is_valid());
    GDEX_EXPECT_TRUE(written->get_length() > static_cast<int64_t>(sizeof(godot::DSTexHeader)));
    written->close();

    godot::DirAccess::remove_absolute(godot::String(truncated_path));
    godot::DirAccess::remove_absolute(godot::String(complete_path));
}

// Compression is not always a benefit: when GDeflate expands the payload the
// file must hold the raw 256-byte-pitch footprints instead of a larger stream
// that still needs a decompression at load. NONE has no v2 representation
// (v2 carries no codec field), so the writer must upgrade the file to v3.
GDEX_TEST_T(dstex, uncompressible_payload_falls_back_to_none, TAG_INTEGRATION) {
    const char *path = "user://gdextest_dstex_none.dstex";

    godot::PackedByteArray payload;
    payload.resize(64 * 64 * 4);
    uint32_t state = 0x9E3779B9u;
    for (int64_t i = 0; i < payload.size(); ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        payload[i] = static_cast<uint8_t>(state & 0xFF);
    }

    godot::Ref<godot::DSTex> writer;
    writer.instantiate();
    GDEX_ASSERT_TRUE(writer.is_valid());
    GDEX_EXPECT_EQ(writer->write_to_file(godot::String(path), payload, 64, 64,
                           godot::Image::FORMAT_RGBA8, 1, 1),
            godot::OK);

    godot::Dictionary header = writer->read_header(godot::String(path));
    GDEX_ASSERT_TRUE(header.size() > 0);
    GDEX_EXPECT_EQ((int)header["version"], 3);
    GDEX_EXPECT_EQ((int)header["compression_format"], static_cast<int>(godot::DSCompressionFormat::NONE));
    GDEX_EXPECT_EQ((int64_t)header["original_size"], static_cast<int64_t>(payload.size()));
    GDEX_EXPECT_EQ((int64_t)header["compressed_size"], static_cast<int64_t>(payload.size()));

    godot::Dictionary decoded = writer->read_from_file(godot::String(path));
    GDEX_ASSERT_TRUE(decoded.size() > 0);
    godot::Array mip_data = decoded["mip_data"];
    GDEX_ASSERT_EQ(mip_data.size(), 1);
    godot::PackedByteArray mip0 = mip_data[0];
    GDEX_EXPECT_TRUE(mip0 == payload);

    godot::DirAccess::remove_absolute(godot::String(path));
}

// Positive control for the test above: data the codec CAN shrink must still be
// stored as GDeflate, and must stay on the v2 layout (no needless v3 upgrade).
GDEX_TEST_T(dstex, compressible_payload_keeps_gdeflate, TAG_INTEGRATION) {
    const char *path = "user://gdextest_dstex_gdeflate.dstex";

    godot::PackedByteArray payload;
    payload.resize(64 * 64 * 4); // resize() zero-fills: maximally compressible

    godot::Ref<godot::DSTex> writer;
    writer.instantiate();
    GDEX_ASSERT_TRUE(writer.is_valid());
    GDEX_EXPECT_EQ(writer->write_to_file(godot::String(path), payload, 64, 64,
                           godot::Image::FORMAT_RGBA8, 1, 1),
            godot::OK);

    godot::Dictionary header = writer->read_header(godot::String(path));
    GDEX_ASSERT_TRUE(header.size() > 0);
    GDEX_EXPECT_EQ((int)header["version"], 2);
    GDEX_EXPECT_EQ((int)header["compression_format"], static_cast<int>(godot::DSCompressionFormat::GDEFLATE));
    GDEX_EXPECT_LT((int64_t)header["compressed_size"], (int64_t)header["original_size"]);

    godot::DirAccess::remove_absolute(godot::String(path));
}

// Every NONE mip entry must declare compressed_size == uncompressed_size: the
// header reader, the v3 chunk parser and the loader all reject a mismatch.
GDEX_TEST_T(dstex, none_mip_entries_are_size_symmetric, TAG_INTEGRATION) {
    const char *path = "user://gdextest_dstex_none_mips.dstex";

    // Two mips of pseudorandom data: 256x256 then 128x128. Both pitches equal
    // their row bytes (1024 / 512), so no zero padding can rescue the ratio and
    // the total codec decision has to land on NONE.
    const int64_t base_bytes = 256 * 256 * 4;
    const int64_t next_bytes = 128 * 128 * 4;
    godot::PackedByteArray payload;
    payload.resize(base_bytes + next_bytes);
    uint32_t state = 0x1234567u;
    for (int64_t i = 0; i < payload.size(); ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        payload[i] = static_cast<uint8_t>(state & 0xFF);
    }

    godot::Ref<godot::DSTex> writer;
    writer.instantiate();
    GDEX_ASSERT_TRUE(writer.is_valid());
    GDEX_EXPECT_EQ(writer->write_to_file(godot::String(path), payload, 256, 256,
                           godot::Image::FORMAT_RGBA8, 2, 1),
            godot::OK);

    godot::Dictionary header = writer->read_header(godot::String(path));
    GDEX_ASSERT_TRUE(header.size() > 0);
    GDEX_EXPECT_EQ((int)header["compression_format"], static_cast<int>(godot::DSCompressionFormat::NONE));

    godot::PackedInt32Array mip_sizes = header["mip_sizes"];
    godot::PackedInt32Array mip_uncompressed = header["mip_uncompressed_sizes"];
    GDEX_ASSERT_EQ(mip_sizes.size(), 2);
    GDEX_ASSERT_EQ(mip_uncompressed.size(), 2);
    for (int i = 0; i < mip_sizes.size(); ++i) {
        GDEX_EXPECT_EQ(mip_sizes[i], mip_uncompressed[i]);
    }

    godot::Dictionary decoded = writer->read_from_file(godot::String(path));
    GDEX_ASSERT_TRUE(decoded.size() > 0);
    godot::Array mip_data = decoded["mip_data"];
    GDEX_ASSERT_EQ(mip_data.size(), 2);
    // 256x256 RGBA8 rows are already 256-byte multiples, so mip 0's footprint
    // equals its row-packed source bytes.
    godot::PackedByteArray expected0;
    expected0.resize(base_bytes);
    memcpy(expected0.ptrw(), payload.ptr(), static_cast<size_t>(base_bytes));
    godot::PackedByteArray mip0 = mip_data[0];
    GDEX_EXPECT_TRUE(mip0 == expected0);

    godot::DirAccess::remove_absolute(godot::String(path));
}

GDEX_TEST_T(dstex, repack_uncompressed_to_buffer_roundtrip, TAG_INTEGRATION) {
    const char *src_path = "user://gdextest_dstex_repack_src.dstex";
    const char *out_path = "user://gdextest_dstex_repack_out.dstex";
    godot::DirAccess::remove_absolute(godot::String(src_path));
    godot::DirAccess::remove_absolute(godot::String(out_path));

    // Compressible 64x64 RGBA8 (2 mips) with 1 KiB chunking -> chunked GDeflate v3.
    godot::PackedByteArray payload;
    int w = 64;
    int h = 64;
    for (int m = 0; m < 2; ++m) {
        godot::Ref<godot::Image> img = godot::Image::create(w, h, false, godot::Image::FORMAT_RGBA8);
        img->fill(godot::Color(0.2f * static_cast<float>(m + 1), 0.5f, 0.8f, 1.0f));
        payload.append_array(img->get_data());
        w = std::max(1, w / 2);
        h = std::max(1, h / 2);
    }

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
                           godot::String(src_path), payload, 64, 64, godot::Image::FORMAT_RGBA8, 2, 1, false, false, 0, 0, 0, 1)),
            static_cast<int64_t>(godot::OK));

    godot::Dictionary src_hdr = dstex->read_header(godot::String(src_path));
    GDEX_ASSERT_EQ((int)src_hdr["compression_format"], static_cast<int>(godot::DSCompressionFormat::GDEFLATE));
    GDEX_ASSERT_TRUE(static_cast<bool>(src_hdr["chunked"]));

    godot::PackedByteArray repacked = dstex->repack_uncompressed_to_buffer(godot::String(src_path));
    GDEX_ASSERT_TRUE(repacked.size() > 0);

    godot::Ref<godot::FileAccess> f = godot::FileAccess::open(godot::String(out_path), godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(f.is_valid() && f->is_open());
    f->store_buffer(repacked);
    f->close();

    godot::Dictionary out_hdr = dstex->read_header(godot::String(out_path));
    GDEX_ASSERT_TRUE(!out_hdr.is_empty());
    GDEX_EXPECT_EQ((int)out_hdr["version"], 3);
    GDEX_EXPECT_EQ((int)out_hdr["compression_format"], static_cast<int>(godot::DSCompressionFormat::NONE));
    GDEX_EXPECT_TRUE(!static_cast<bool>(out_hdr["chunked"]));

    godot::Dictionary decoded = dstex->read_from_file(godot::String(out_path));
    godot::Array mip_data = decoded["mip_data"];
    GDEX_ASSERT_EQ(mip_data.size(), 2);
    godot::PackedByteArray mip0 = mip_data[0];
    GDEX_ASSERT_EQ(mip0.size(), 64 * 64 * 4);
    GDEX_EXPECT_EQ(memcmp(mip0.ptr(), payload.ptr(), 64 * 64 * 4), 0);

    godot::DirAccess::remove_absolute(godot::String(src_path));
    godot::DirAccess::remove_absolute(godot::String(out_path));
}

GDEX_TEST_T(dstex, repack_layered_one_slice_two_d_array, TAG_INTEGRATION) {
    // A one-slice explicit 2D_ARRAY source must stay a layered 2D_ARRAY after
    // repack: capability bit set, depth_or_layers preserved, mip table sized
    // to mip_count * depth. Plain 2D control stays plain 2D.
    const char *layered_src_path = "user://gdextest_dstex_repack_layered_src.dstex";
    const char *layered_out_path = "user://gdextest_dstex_repack_layered_out.dstex";
    const char *plain_src_path = "user://gdextest_dstex_repack_plain_src.dstex";
    const char *plain_out_path = "user://gdextest_dstex_repack_plain_out.dstex";
    godot::DirAccess::remove_absolute(godot::String(layered_src_path));
    godot::DirAccess::remove_absolute(godot::String(layered_out_path));
    godot::DirAccess::remove_absolute(godot::String(plain_src_path));
    godot::DirAccess::remove_absolute(godot::String(plain_out_path));

    const int w = 64;
    const int h = 64;
    godot::PackedByteArray layer_payload;
    layer_payload.resize(w * h * 4);
    for (int i = 0; i < w * h * 4; ++i) {
        layer_payload[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    }

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    GDEX_ASSERT_TRUE(dstex.is_valid());

    // 1. One-slice layered fixture: write a single layer as a GDeflate 2D_ARRAY.
    godot::TypedArray<godot::PackedByteArray> layers;
    layers.append(layer_payload);
    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_layered_to_file(
                           godot::String(layered_src_path), layers, w, h, godot::Image::FORMAT_RGBA8, 1, 1)),
            static_cast<int64_t>(godot::OK));

    // 2. Source header: version 3, one slice, 2D_ARRAY, subresource_count == mip_count.
    godot::Dictionary src_hdr = dstex->read_header(godot::String(layered_src_path));
    GDEX_ASSERT_TRUE(!src_hdr.is_empty());
    GDEX_EXPECT_EQ((int)src_hdr["version"], 3);
    GDEX_EXPECT_EQ(static_cast<int64_t>(src_hdr["depth_or_layers"]), 1);
    GDEX_EXPECT_EQ((int)src_hdr["texture_type"], (int)godot::DSTEX_TEXTURE_TYPE_2D_ARRAY);
    GDEX_EXPECT_EQ(static_cast<int64_t>(src_hdr["subresource_count"]), static_cast<int64_t>(src_hdr["mip_count"]));
    GDEX_EXPECT_TRUE(((static_cast<uint64_t>(static_cast<int64_t>(src_hdr["capabilities"])) & godot::DSTEX_CAP_LAYERED) != 0));

    // 3. Repacked bytes non-empty and re-readable.
    godot::PackedByteArray repacked = dstex->repack_with_compression_to_buffer(
            godot::String(layered_src_path), static_cast<int>(godot::DSCompressionFormat::NONE), 3);
    GDEX_ASSERT_TRUE(repacked.size() > 0);
    godot::Ref<godot::FileAccess> out = godot::FileAccess::open(godot::String(layered_out_path), godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(out.is_valid() && out->is_open());
    out->store_buffer(repacked);
    out->close();

    godot::Dictionary out_hdr = dstex->read_header(godot::String(layered_out_path));
    GDEX_ASSERT_TRUE(!out_hdr.is_empty());
    // 4. The flip: still a layered 2D_ARRAY with a full subresource table.
    GDEX_EXPECT_EQ((int)out_hdr["version"], 3);
    GDEX_EXPECT_EQ((int)out_hdr["compression_format"], static_cast<int>(godot::DSCompressionFormat::NONE));
    GDEX_EXPECT_TRUE(!static_cast<bool>(out_hdr["chunked"]));
    GDEX_EXPECT_TRUE(((static_cast<uint64_t>(static_cast<int64_t>(out_hdr["capabilities"])) & godot::DSTEX_CAP_LAYERED) != 0));
    GDEX_EXPECT_EQ(static_cast<int64_t>(out_hdr["depth_or_layers"]), 1);
    GDEX_EXPECT_EQ((int)out_hdr["texture_type"], (int)godot::DSTEX_TEXTURE_TYPE_2D_ARRAY);
    const int64_t out_subresources = static_cast<int64_t>(out_hdr["subresource_count"]);
    GDEX_EXPECT_EQ(out_subresources, static_cast<int64_t>(out_hdr["mip_count"]) * static_cast<int64_t>(out_hdr["depth_or_layers"]));
    godot::PackedInt32Array out_mip_sizes = out_hdr["mip_sizes"];
    godot::PackedInt32Array out_mip_uncomp = out_hdr["mip_uncompressed_sizes"];
    GDEX_EXPECT_EQ(out_mip_sizes.size(), out_subresources);
    GDEX_EXPECT_EQ(out_mip_uncomp.size(), out_subresources);

    // 5. Control: plain 2D source stays plain 2D, mip payload preserved.
    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
                           godot::String(plain_src_path), layer_payload, w, h, godot::Image::FORMAT_RGBA8, 1, 1, false, false, 0, 0, 0, 0)),
            static_cast<int64_t>(godot::OK));
    godot::PackedByteArray plain_repacked = dstex->repack_with_compression_to_buffer(
            godot::String(plain_src_path), static_cast<int>(godot::DSCompressionFormat::NONE), 3);
    GDEX_ASSERT_TRUE(plain_repacked.size() > 0);
    godot::Ref<godot::FileAccess> plain_out = godot::FileAccess::open(godot::String(plain_out_path), godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(plain_out.is_valid() && plain_out->is_open());
    plain_out->store_buffer(plain_repacked);
    plain_out->close();

    godot::Dictionary plain_hdr = dstex->read_header(godot::String(plain_out_path));
    GDEX_ASSERT_TRUE(!plain_hdr.is_empty());
    GDEX_EXPECT_EQ((int)plain_hdr["texture_type"], (int)godot::DSTEX_TEXTURE_TYPE_2D);
    GDEX_EXPECT_TRUE(((static_cast<uint64_t>(static_cast<int64_t>(plain_hdr["capabilities"])) & godot::DSTEX_CAP_LAYERED) == 0));
    // Plain 2D keeps subresource_count == mip_count (read_header normalizes depth to 1).
    GDEX_EXPECT_EQ(static_cast<int64_t>(plain_hdr["subresource_count"]), static_cast<int64_t>(plain_hdr["mip_count"]));
    // On disk the plain 2D v3 extension carries depth_or_layers == 0 (read_header normalizes it to 1).
    godot::Ref<godot::FileAccess> plain_raw = godot::FileAccess::open(godot::String(plain_out_path), godot::FileAccess::READ);
    GDEX_ASSERT_TRUE(plain_raw.is_valid() && plain_raw->is_open());
    plain_raw->seek(static_cast<int64_t>(sizeof(godot::DSTexHeader)) + static_cast<int64_t>(offsetof(godot::DSTexHeaderV3Ext, depth_or_layers)));
    const uint32_t plain_raw_depth = plain_raw->get_32();
    plain_raw->close();
    GDEX_EXPECT_EQ(plain_raw_depth, 0u);
    godot::Dictionary plain_decoded = dstex->read_from_file(godot::String(plain_out_path));
    GDEX_ASSERT_TRUE(plain_decoded.size() > 0);
    godot::Array plain_mip_data = plain_decoded["mip_data"];
    GDEX_ASSERT_EQ(plain_mip_data.size(), 1);
    godot::PackedByteArray plain_mip0 = plain_mip_data[0];
    GDEX_ASSERT_EQ(plain_mip0.size(), w * h * 4);
    GDEX_EXPECT_EQ(memcmp(plain_mip0.ptr(), layer_payload.ptr(), w * h * 4), 0);

    godot::DirAccess::remove_absolute(godot::String(layered_src_path));
    godot::DirAccess::remove_absolute(godot::String(layered_out_path));
    godot::DirAccess::remove_absolute(godot::String(plain_src_path));
    godot::DirAccess::remove_absolute(godot::String(plain_out_path));
}

GDEX_TEST_T(dstex, repack_uncompressed_chunked_none_roundtrip, TAG_INTEGRATION) {
    // The writer stores an incompressible payload as NONE and still splits it on
    // the row grid, so a valid .dstex can be chunked NONE. Repacking it must
    // coalesce the raw row slices into one contiguous footprint per mip instead
    // of rejecting the codec or feeding raw bytes to the GDeflate decoder.
    const char *src_path = "user://gdextest_dstex_repack_none_src.dstex";
    const char *out_path = "user://gdextest_dstex_repack_none_out.dstex";
    godot::DirAccess::remove_absolute(godot::String(src_path));
    godot::DirAccess::remove_absolute(godot::String(out_path));

    godot::PackedByteArray payload;
    payload.resize(64 * 64 * 4);
    uint32_t state = 0x12345678u;
    for (int i = 0; i < payload.size(); ++i) {
        state = state * 1664525u + 1013904223u;
        payload.ptrw()[i] = static_cast<uint8_t>(state >> 24);
    }

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
                           godot::String(src_path), payload, 64, 64, godot::Image::FORMAT_RGBA8, 1, 1, false, false, 0, 0, 0, 1)),
            static_cast<int64_t>(godot::OK));

    godot::Dictionary src_hdr = dstex->read_header(godot::String(src_path));
    GDEX_ASSERT_TRUE(!src_hdr.is_empty());
    GDEX_ASSERT_EQ((int)src_hdr["version"], 3);
    GDEX_ASSERT_EQ((int)src_hdr["compression_format"], static_cast<int>(godot::DSCompressionFormat::NONE));
    GDEX_ASSERT_TRUE(static_cast<bool>(src_hdr["chunked"]));

    godot::PackedByteArray repacked = dstex->repack_uncompressed_to_buffer(godot::String(src_path));
    GDEX_ASSERT_TRUE(repacked.size() > 0);

    godot::Ref<godot::FileAccess> f = godot::FileAccess::open(godot::String(out_path), godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(f.is_valid() && f->is_open());
    f->store_buffer(repacked);
    f->close();

    godot::Dictionary out_hdr = dstex->read_header(godot::String(out_path));
    GDEX_ASSERT_TRUE(!out_hdr.is_empty());
    GDEX_EXPECT_EQ((int)out_hdr["version"], 3);
    GDEX_EXPECT_EQ((int)out_hdr["compression_format"], static_cast<int>(godot::DSCompressionFormat::NONE));
    GDEX_EXPECT_TRUE(!static_cast<bool>(out_hdr["chunked"]));

    godot::Dictionary decoded = dstex->read_from_file(godot::String(out_path));
    godot::Array mip_data = decoded["mip_data"];
    GDEX_ASSERT_EQ(mip_data.size(), 1);
    godot::PackedByteArray mip0 = mip_data[0];
    GDEX_ASSERT_EQ(mip0.size(), 64 * 64 * 4);
    GDEX_EXPECT_EQ(memcmp(mip0.ptr(), payload.ptr(), 64 * 64 * 4), 0);

    godot::DirAccess::remove_absolute(godot::String(src_path));
    godot::DirAccess::remove_absolute(godot::String(out_path));
}

GDEX_TEST_T(dstex, write_compression_level_zero_writes_none_roundtrip, TAG_INTEGRATION) {
    // Passing p_compression_level <= 0 must bypass GDeflate even on highly
    // compressible data, emit a v3 NONE .dstex with compressed_size == original_size,
    // and round-trip identically for both single-chunk and multi-chunk layouts.
    const char *single_path = "user://gdextest_dstex_level0_single.dstex";
    const char *chunked_path = "user://gdextest_dstex_level0_chunked.dstex";
    godot::DirAccess::remove_absolute(godot::String(single_path));
    godot::DirAccess::remove_absolute(godot::String(chunked_path));

    godot::PackedByteArray payload;
    payload.resize(64 * 64 * 4);
    memset(payload.ptrw(), 0x5A, static_cast<size_t>(payload.size()));

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    GDEX_ASSERT_TRUE(dstex.is_valid());

    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
                           godot::String(single_path), payload, 64, 64, godot::Image::FORMAT_RGBA8, 1, 0)),
            static_cast<int64_t>(godot::OK));
    godot::Dictionary single_hdr = dstex->read_header(godot::String(single_path));
    GDEX_ASSERT_TRUE(!single_hdr.is_empty());
    GDEX_EXPECT_EQ(static_cast<int64_t>(single_hdr["version"]), static_cast<int64_t>(3));
    GDEX_EXPECT_EQ(static_cast<int64_t>(single_hdr["compression_format"]),
            static_cast<int64_t>(godot::DSCompressionFormat::NONE));
    GDEX_EXPECT_EQ(static_cast<int64_t>(single_hdr["compressed_size"]),
            static_cast<int64_t>(single_hdr["original_size"]));
    GDEX_EXPECT_FALSE(static_cast<bool>(single_hdr["chunked"]));

    godot::Dictionary single_decoded = dstex->read_from_file(godot::String(single_path));
    godot::Array single_mips = single_decoded["mip_data"];
    GDEX_ASSERT_EQ(static_cast<int64_t>(single_mips.size()), static_cast<int64_t>(1));
    godot::PackedByteArray single_mip0 = single_mips[0];
    GDEX_ASSERT_EQ(static_cast<int64_t>(single_mip0.size()), static_cast<int64_t>(payload.size()));
    GDEX_EXPECT_EQ(static_cast<int64_t>(memcmp(single_mip0.ptr(), payload.ptr(), static_cast<size_t>(payload.size()))),
            static_cast<int64_t>(0));

    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
                           godot::String(chunked_path), payload, 64, 64, godot::Image::FORMAT_RGBA8, 1, 0,
                           false, false, 0, 0, 0, 1)),
            static_cast<int64_t>(godot::OK));
    godot::Dictionary chunked_hdr = dstex->read_header(godot::String(chunked_path));
    GDEX_ASSERT_TRUE(!chunked_hdr.is_empty());
    GDEX_EXPECT_EQ(static_cast<int64_t>(chunked_hdr["version"]), static_cast<int64_t>(3));
    GDEX_EXPECT_EQ(static_cast<int64_t>(chunked_hdr["compression_format"]),
            static_cast<int64_t>(godot::DSCompressionFormat::NONE));
    GDEX_EXPECT_EQ(static_cast<int64_t>(chunked_hdr["compressed_size"]),
            static_cast<int64_t>(chunked_hdr["original_size"]));
    GDEX_EXPECT_TRUE(static_cast<bool>(chunked_hdr["chunked"]));

    godot::PackedByteArray repacked = dstex->repack_uncompressed_to_buffer(godot::String(chunked_path));
    GDEX_ASSERT_TRUE(repacked.size() > 0);
    const char *repacked_path = "user://gdextest_dstex_level0_chunked_repacked.dstex";
    godot::DirAccess::remove_absolute(godot::String(repacked_path));
    godot::Ref<godot::FileAccess> f = godot::FileAccess::open(godot::String(repacked_path), godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(f.is_valid() && f->is_open());
    f->store_buffer(repacked);
    f->close();

    godot::Dictionary chunked_decoded = dstex->read_from_file(godot::String(repacked_path));
    godot::Array chunked_mips = chunked_decoded["mip_data"];
    GDEX_ASSERT_EQ(static_cast<int64_t>(chunked_mips.size()), static_cast<int64_t>(1));
    godot::PackedByteArray chunked_mip0 = chunked_mips[0];
    GDEX_ASSERT_EQ(static_cast<int64_t>(chunked_mip0.size()), static_cast<int64_t>(payload.size()));
    GDEX_EXPECT_EQ(static_cast<int64_t>(memcmp(chunked_mip0.ptr(), payload.ptr(), static_cast<size_t>(payload.size()))),
            static_cast<int64_t>(0));

    godot::DirAccess::remove_absolute(godot::String(single_path));
    godot::DirAccess::remove_absolute(godot::String(chunked_path));
    godot::DirAccess::remove_absolute(godot::String(repacked_path));
}

GDEX_TEST_T(dstex, zstd_repack_emits_256k_chunks, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
    (void)ctx;
    GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
    const char *src_path = "user://gdextest_dstex_zstd_chunk_src.dstex";
    const char *out_path = "user://gdextest_dstex_zstd_chunk_out.dstex";
    godot::DirAccess::remove_absolute(godot::String(src_path));
    godot::DirAccess::remove_absolute(godot::String(out_path));

    const int w = 512;
    const int h = 512;
    godot::PackedByteArray payload;
    payload.resize(w * h * 4);
    for (int i = 0; i < payload.size(); ++i) {
        payload.ptrw()[i] = static_cast<uint8_t>((i / 4096) & 0xFF);
    }

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    GDEX_ASSERT_TRUE(dstex.is_valid());
    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
                           godot::String(src_path), payload, w, h, godot::Image::FORMAT_RGBA8, 1, 1,
                           false, false, 0, 0, 0, 0)),
            static_cast<int64_t>(godot::OK));

    godot::PackedByteArray repacked = dstex->repack_with_compression_to_buffer(
            godot::String(src_path), static_cast<int>(godot::DSCompressionFormat::ZSTD), 3, -1);
    GDEX_ASSERT_TRUE(repacked.size() > 0);

    godot::Ref<godot::FileAccess> out = godot::FileAccess::open(godot::String(out_path), godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(out.is_valid() && out->is_open());
    out->store_buffer(repacked);
    out->close();

    godot::Dictionary hdr = dstex->read_header(godot::String(out_path));
    GDEX_ASSERT_TRUE(!hdr.is_empty());
    GDEX_EXPECT_EQ(static_cast<int64_t>(hdr["compression_format"]),
            static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
    GDEX_EXPECT_TRUE(static_cast<bool>(hdr["chunked"]));

    godot::PackedInt32Array chunk_counts = hdr["mip_chunk_counts"];
    GDEX_ASSERT_EQ(chunk_counts.size(), static_cast<int64_t>(1));
    GDEX_ASSERT_TRUE(chunk_counts[0] > 1);

    godot::PackedInt64Array chunk_offsets = hdr["chunk_offsets"];
    godot::PackedInt32Array chunk_compressed = hdr["chunk_compressed_sizes"];
    godot::PackedInt32Array chunk_uncompressed = hdr["chunk_uncompressed_sizes"];
    GDEX_ASSERT_EQ(chunk_offsets.size(), static_cast<int64_t>(chunk_counts[0]));
    GDEX_ASSERT_EQ(chunk_compressed.size(), static_cast<int64_t>(chunk_counts[0]));
    GDEX_ASSERT_EQ(chunk_uncompressed.size(), static_cast<int64_t>(chunk_counts[0]));

    godot::Ref<godot::FileAccess> in = godot::FileAccess::open(godot::String(out_path), godot::FileAccess::READ);
    GDEX_ASSERT_TRUE(in.is_valid() && in->is_open());
    for (int i = 0; i < chunk_counts[0]; ++i) {
        in->seek(chunk_offsets[i]);
        godot::PackedByteArray frame = in->get_buffer(chunk_compressed[i]);
        GDEX_ASSERT_EQ(frame.size(), static_cast<int64_t>(chunk_compressed[i]));
        GDEX_EXPECT_TRUE(static_cast<uint64_t>(chunk_uncompressed[i]) <= 256ULL * 1024ULL);
        GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                               reinterpret_cast<const uint8_t *>(frame.ptr()),
                               static_cast<size_t>(frame.size()),
                               static_cast<uint64_t>(chunk_uncompressed[i]))),
                static_cast<int64_t>(godot::OK));
    }
    in->close();

    godot::DirAccess::remove_absolute(godot::String(src_path));
    godot::DirAccess::remove_absolute(godot::String(out_path));
#endif
}

GDEX_TEST_T(dstex, write_to_file_zstd_emits_256k_chunks, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
    (void)ctx;
    GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
    const char *path = "user://gdextest_dstex_write_zstd.dstex";
    godot::DirAccess::remove_absolute(godot::String(path));

    const int w = 512;
    const int h = 512;
    godot::PackedByteArray payload;
    payload.resize(w * h * 4);
    for (int i = 0; i < payload.size(); ++i) {
        payload.ptrw()[i] = static_cast<uint8_t>((i / 4096) & 0xFF);
    }

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    GDEX_ASSERT_TRUE(dstex.is_valid());
    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
                           godot::String(path), payload, w, h, godot::Image::FORMAT_RGBA8, 1, 3,
                           false, false, 0, 0, 0, 8192,
                           static_cast<int>(godot::DSCompressionFormat::ZSTD))),
            static_cast<int64_t>(godot::OK));

    godot::Dictionary hdr = dstex->read_header(godot::String(path));
    GDEX_ASSERT_TRUE(!hdr.is_empty());
    GDEX_EXPECT_EQ(static_cast<int64_t>(hdr["version"]), static_cast<int64_t>(3));
    GDEX_EXPECT_EQ(static_cast<int64_t>(hdr["compression_format"]),
            static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
    GDEX_EXPECT_TRUE(static_cast<bool>(hdr["chunked"]));

    godot::PackedInt32Array chunk_counts = hdr["mip_chunk_counts"];
    godot::PackedInt64Array chunk_offsets = hdr["chunk_offsets"];
    godot::PackedInt32Array chunk_compressed = hdr["chunk_compressed_sizes"];
    godot::PackedInt32Array chunk_uncompressed = hdr["chunk_uncompressed_sizes"];
    GDEX_ASSERT_EQ(chunk_counts.size(), static_cast<int64_t>(1));
    GDEX_ASSERT_TRUE(chunk_counts[0] > 1);
    GDEX_ASSERT_EQ(chunk_offsets.size(), chunk_counts[0]);
    GDEX_ASSERT_EQ(chunk_compressed.size(), chunk_counts[0]);
    GDEX_ASSERT_EQ(chunk_uncompressed.size(), chunk_counts[0]);

    godot::zstd_codec::DecodeContext *decode_ctx = godot::zstd_codec::create_decode_context();
    GDEX_ASSERT_TRUE(decode_ctx != nullptr);
    godot::Ref<godot::FileAccess> in = godot::FileAccess::open(godot::String(path), godot::FileAccess::READ);
    GDEX_ASSERT_TRUE(in.is_valid() && in->is_open());
    godot::PackedByteArray decoded;
    decoded.resize(payload.size());
    int64_t decoded_offset = 0;
    for (int i = 0; i < chunk_counts[0]; ++i) {
        in->seek(chunk_offsets[i]);
        godot::PackedByteArray frame = in->get_buffer(chunk_compressed[i]);
        GDEX_ASSERT_EQ(frame.size(), static_cast<int64_t>(chunk_compressed[i]));
        GDEX_EXPECT_TRUE(static_cast<uint64_t>(chunk_uncompressed[i]) <= 256ULL * 1024ULL);
        GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                               reinterpret_cast<const uint8_t *>(frame.ptr()),
                               static_cast<size_t>(frame.size()),
                               static_cast<uint64_t>(chunk_uncompressed[i]))),
                static_cast<int64_t>(godot::OK));
        GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::decompress(
                               decode_ctx, reinterpret_cast<const uint8_t *>(frame.ptr()),
                               static_cast<size_t>(frame.size()),
                               reinterpret_cast<uint8_t *>(decoded.ptrw()) + decoded_offset,
                               static_cast<size_t>(decoded.size() - decoded_offset),
                               static_cast<uint64_t>(chunk_uncompressed[i]))),
                static_cast<int64_t>(godot::OK));
        decoded_offset += chunk_uncompressed[i];
    }
    in->close();
    godot::zstd_codec::free_decode_context(decode_ctx);
    GDEX_EXPECT_EQ(decoded_offset, payload.size());
    GDEX_EXPECT_TRUE(decoded == payload);

    // Chunked Zstd sources must also repack cleanly (for example on export).
    godot::PackedByteArray repacked = dstex->repack_uncompressed_to_buffer(godot::String(path));
    GDEX_ASSERT_TRUE(repacked.size() > 0);
    const char *out_path = "user://gdextest_dstex_write_zstd_repacked.dstex";
    godot::DirAccess::remove_absolute(godot::String(out_path));
    godot::Ref<godot::FileAccess> out = godot::FileAccess::open(godot::String(out_path), godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(out.is_valid() && out->is_open());
    out->store_buffer(repacked);
    out->close();
    godot::Dictionary out_hdr = dstex->read_header(godot::String(out_path));
    GDEX_ASSERT_TRUE(!out_hdr.is_empty());
    GDEX_EXPECT_EQ(static_cast<int64_t>(out_hdr["compression_format"]),
            static_cast<int64_t>(godot::DSCompressionFormat::NONE));
    godot::Dictionary out_decoded = dstex->read_from_file(godot::String(out_path));
    godot::Array out_mips = out_decoded["mip_data"];
    GDEX_ASSERT_EQ(out_mips.size(), static_cast<int64_t>(1));
    godot::PackedByteArray out_mip0 = out_mips[0];
    GDEX_EXPECT_TRUE(out_mip0 == payload);

    godot::DirAccess::remove_absolute(godot::String(path));
    godot::DirAccess::remove_absolute(godot::String(out_path));
#endif
}
