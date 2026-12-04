// tests/gpu_prewarm_tests.cpp
//
// D3D12-only end-to-end coverage for the Phase-2 prewarm-owned GPU path
// (TAG_SLOW; run windowed via .vscode/run_d3d12_windowed.ps1, default
// filter "gpu_*"). Headless CI skips the DMA case: is_d3d12_backend() is
// false without a real D3D12 RenderingDevice.
//
// - gpu_prewarm.dma_fills_vram_texture stages a small v2 .dstex behind
//   res://textures.dspkg, runs prewarm_gpu_async(), drives the chunk
//   render callback + stream flush + completion pump until the tag
//   settles, then proves the cached resident is a Texture2DRD (DMA-filled
//   VRAM texture), not an ImageTexture fallback.
// - gpu_prewarm.graceful_memory_fallback forces prefer_gpu=false and
//   proves the same entry completes as an ImageTexture on any driver
//   (also guards the #0039 partial-chain fallback through the prewarm
//   memory path: 2 mips of a 7-mip chain arrive without mipmaps).
// - gpu_prewarm.linear_formats_fill_vram_texture stages BC5 and BC4 v2
//   .dstex fixtures (linear-only block formats with no sRGB view) and
//   proves both now take the GPU path: the cached resident is a
//   Texture2DRD whose RD format/mip count match, and whose mip bytes equal
//   the natural payload that was written (tight or row-padded readback).
// - gpu_prewarm.bc6h_layered_fill_vram_texture stages a layered BC6H
//   HDR lightmap fixture and proves the widened format gate delivers a
//   Texture2DArrayRD with the authored bytes on every layer.
//
// Linkage: extension sources compile into the test library
// (.gdextest.toml [gdextest.tests] sources), so direct includes are used.
// DSContext/DSTextureCache instances are owned per-test (teardown
// shutdown + memdelete); the static singletons are restored by the
// destructors. DSPreloader::shutdown() is called defensively at start so
// a stale archive resolution from an earlier suite cannot mask the
// staged textures.dspkg.

#include "gdextest/assert.h"
#include "gdextest/engine.h"
#include "gdextest/registry.h"
#include "gdextest/strings.h"

#include "core/ds_context.h"
#include "core/ds_request.h"
#include "formats/dspkg_format.h"
#include "formats/dstex_format.h"
#include "integration/ds_preloader.h"
#include "integration/ds_resource_format_loader.h"
#include "integration/ds_texture_cache.h"

#include <godot_cpp/classes/color_rect.hpp>
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rd_sampler_state.hpp>
#include <godot_cpp/classes/rd_shader_source.hpp>
#include <godot_cpp/classes/rd_shader_spirv.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_uniform.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/resource_format_loader.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/sub_viewport.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/texture2d_array_rd.hpp>
#include <godot_cpp/classes/texture2drd.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/viewport_texture.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/callable.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

bool has_live_d3d12_rendering_device() {
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    return rs != nullptr && rs->get_rendering_device() != nullptr &&
            rs->get_current_rendering_driver_name().to_lower() == "d3d12";
}

constexpr int kGpuTexWidth = 64;
constexpr int kGpuTexHeight = 64;
constexpr int kGpuMipCount = 2;
// Base 16384 (64x64 RGBA8) + mip1 4096 (32x32 RGBA8) natural bytes.
constexpr int64_t kGpuRawSize = 20480;
constexpr int64_t kGpuBaseSize = 16384;

// Linear-only fixtures (BC4/BC5). 64px keeps the base mip's compressed row
// exactly one 256B pitch, while mip 1 (32px) exercises the row-padding trim.
constexpr int kLinearTexWidth = 64;
constexpr int kLinearTexHeight = 64;
constexpr int kLinearMipCount = 2;

godot::PackedByteArray make_gpu_raw() {
    godot::PackedByteArray raw;
    raw.resize(kGpuRawSize);
    uint8_t *w = raw.ptrw();
    for (int64_t i = 0; i < kGpuRawSize; ++i) {
        w[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    }
    return raw;
}

void remove_abs(const char *p_path);

// Trivial render-thread payload for the post-mechanism smoke test.
// Plain function + atomic flag (no Godot types at file scope, so no
// DllMain static-init hazard).
namespace {
std::atomic<bool> g_render_cb_ran{ false };
void test_render_cb_body() {
    g_render_cb_ran.store(true);
}
} // namespace

// Writes a 2-mip v2 .dstex, wraps it in a textures.dspkg with entries for
// p_virtual_path and p_control_path, and publishes the archive at
// res://textures.dspkg. Does NOT register teardowns: the caller owns
// cleanup ordering.
bool stage_gpu_dspkg_impl(const char *p_dstex_path, const char *p_dspkg_path, const char *p_virtual_path, const char *p_control_path,
        const godot::PackedByteArray &p_raw, int p_width, int p_height, int p_mip_count) {
    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    if (dstex.is_null()) {
        return false;
    }
    if (dstex->write_to_file(godot::String(p_dstex_path), p_raw,
                p_width, p_height, godot::Image::FORMAT_RGBA8, p_mip_count, 1) != godot::OK) {
        return false;
    }
    godot::Ref<godot::DSPkg> builder;
    builder.instantiate();
    if (builder.is_null()) {
        return false;
    }
    if (builder->create(godot::String(p_dspkg_path)) != godot::OK) {
        return false;
    }
    if (builder->add_texture(godot::String(p_virtual_path), godot::String(p_dstex_path)) != godot::OK) {
        return false;
    }
    if (builder->add_texture(godot::String(p_control_path), godot::String(p_dstex_path)) != godot::OK) {
        return false;
    }
    if (builder->finalize() != godot::OK) {
        return false;
    }
    // Remove-then-copy with one retry: transient file locks (Defender
    // scan windows on fresh res:// files) have failed both the remove
    // and the safe-save commit before. A stale res://textures.dspkg
    // poisons every later resolve, so a failed verify retries once
    // after a short yield instead of trusting the copy return code.
    for (int attempt = 0; attempt < 2; ++attempt) {
        godot::Error remove_err = godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
        godot::Error copy_err = godot::DirAccess::copy_absolute(godot::String(p_dspkg_path), godot::String("res://textures.dspkg"));
        const bool exists = godot::FileAccess::file_exists(godot::String("res://textures.dspkg"));

        int64_t staged_len = -1;
        {
            godot::Ref<godot::FileAccess> staged = godot::FileAccess::open(godot::String("res://textures.dspkg"), godot::FileAccess::READ);
            if (staged.is_valid()) {
                staged_len = staged->get_length();
                staged->close();
            }
        }

        godot::Error open_err = godot::ERR_CANT_OPEN;
        int64_t entries = -1;
        bool has_virtual = false;
        bool has_control = false;
        godot::Ref<godot::DSPkg> verify;
        verify.instantiate();
        if (!verify.is_null()) {
            open_err = verify->open(godot::String("res://textures.dspkg"));
            entries = verify->get_entry_count();
            has_virtual = verify->has_texture(godot::String(p_virtual_path));
            has_control = verify->has_texture(godot::String(p_control_path));
        }

        if (exists && open_err == godot::OK && has_virtual && has_control) {
            return true;
        }

        godot::UtilityFunctions::push_warning(
                "gpu_prewarm stage attempt ", attempt,
                ": remove=", static_cast<int64_t>(remove_err),
                " copy=", static_cast<int64_t>(copy_err),
                " exists=", exists,
                " staged_len=", staged_len,
                " open=", static_cast<int64_t>(open_err),
                " entries=", entries,
                " has_virtual=", has_virtual,
                " has_control=", has_control);

        if (attempt == 0) {
            godot::OS *os = godot::OS::get_singleton();
            if (os != nullptr) {
                os->delay_msec(500);
            }
        }
    }
    return false;
}

bool stage_gpu_dspkg(const char *p_dstex_path, const char *p_dspkg_path, const char *p_virtual_path, const char *p_control_path) {
    return stage_gpu_dspkg_impl(p_dstex_path, p_dspkg_path, p_virtual_path, p_control_path,
            make_gpu_raw(), kGpuTexWidth, kGpuTexHeight, kGpuMipCount);
}

// Same staging, but with a payload large enough that the GPU copy is still
// running when the test cancels. kGpuTexWidth (64) retires in microseconds, so
// an in-flight assertion against it would be a coin flip; 2048^2 incompressible
// RGBA8 keeps the DMA + GDeflate decode window at tens of milliseconds (the
// shape gpu_drain_tests.cpp already relies on).
bool stage_large_gpu_dspkg(const char *p_dstex_path, const char *p_dspkg_path, const char *p_virtual_path, const char *p_control_path) {
    constexpr int kLargeSize = 2048;
    godot::PackedByteArray raw;
    raw.resize(static_cast<int64_t>(kLargeSize) * static_cast<int64_t>(kLargeSize) * 4);
    uint8_t *writer = raw.ptrw();
    uint32_t state = 0x9E3779B9u;
    for (int64_t i = 0; i < raw.size(); ++i) {
        state = state * 1664525u + 1013904223u;
        writer[i] = static_cast<uint8_t>(state >> 24);
    }
    return stage_gpu_dspkg_impl(p_dstex_path, p_dspkg_path, p_virtual_path, p_control_path,
            raw, kLargeSize, kLargeSize, 1);
}

// Copy a built .dspkg to res://textures.dspkg and verify the entries resolve.
// Remove-then-copy with one retry for the same Defender/safe-save window the
// existing staging helper documents.
bool publish_textures_dspkg(const char *p_dspkg_path, const char *p_virtual_a, const char *p_virtual_b) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
        godot::DirAccess::copy_absolute(godot::String(p_dspkg_path), godot::String("res://textures.dspkg"));
        godot::Ref<godot::DSPkg> verify;
        verify.instantiate();
        godot::Error open_err = godot::ERR_CANT_OPEN;
        bool has_a = false;
        bool has_b = true;
        if (!verify.is_null()) {
            open_err = verify->open(godot::String("res://textures.dspkg"));
            has_a = verify->has_texture(godot::String(p_virtual_a));
            has_b = p_virtual_b == nullptr || verify->has_texture(godot::String(p_virtual_b));
        }
        if (open_err == godot::OK && has_a && has_b) {
            return true;
        }
        if (attempt == 0) {
            godot::OS *os = godot::OS::get_singleton();
            if (os != nullptr) {
                os->delay_msec(500);
            }
        }
    }
    return false;
}

// Lock-in fixture: one v3 NPOT entry (storage 100x52, logical 100x50) beside
// one aligned v2 64x64 control, both in the same archive. The control proves
// the GPU path ran; the NPOT entry documents the padded storage size that the
// Texture2DRD wrap reports. Kept as loose .dstex files too for the
// render-thread loader case.
bool stage_npot_dspkg(const char *p_npot_dstex_path, const char *p_control_dstex_path,
        const char *p_dspkg_path, const char *p_npot_virtual, const char *p_control_virtual) {
    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    if (dstex.is_null()) {
        return false;
    }
    godot::PackedByteArray npot_raw;
    npot_raw.resize(100 * 52 * 4);
    memset(npot_raw.ptrw(), 0x5A, static_cast<size_t>(npot_raw.size()));
    if (dstex->write_to_file(godot::String(p_npot_dstex_path), npot_raw, 100, 52,
                godot::Image::FORMAT_RGBA8, 1, 1, true, false, 100, 50) != godot::OK) {
        return false;
    }
    godot::PackedByteArray control_raw;
    control_raw.resize(64 * 64 * 4);
    memset(control_raw.ptrw(), 0x3C, static_cast<size_t>(control_raw.size()));
    if (dstex->write_to_file(godot::String(p_control_dstex_path), control_raw, 64, 64,
                godot::Image::FORMAT_RGBA8, 1, 1, true, false) != godot::OK) {
        return false;
    }
    godot::Ref<godot::DSPkg> builder;
    builder.instantiate();
    if (builder.is_null()) {
        return false;
    }
    if (builder->create(godot::String(p_dspkg_path)) != godot::OK) {
        return false;
    }
    if (builder->add_texture(godot::String(p_npot_virtual), godot::String(p_npot_dstex_path)) != godot::OK) {
        return false;
    }
    if (builder->add_texture(godot::String(p_control_virtual), godot::String(p_control_dstex_path)) != godot::OK) {
        return false;
    }
    if (builder->finalize() != godot::OK) {
        return false;
    }
    return publish_textures_dspkg(p_dspkg_path, p_npot_virtual, p_control_virtual);
}

// Chunked staging for the GPU prewarm test: two 1024x1024 entries in one
// archive, one incompressible (noise -> NONE raw row-slice chunks) and one
// compressible (solid -> GDeflate chunks). 256 KiB chunks give 16 row-range
// requests per mip at the base level; the noise entry carries a full 3-mip
// chain, so its 512x512 mip is 4 chunks and its 256x256 mip is a single chunk
// (a payload with no chunk-table entry for the tail, which still has to reach
// the GPU). Publishes res://textures.dspkg directly.
bool stage_chunked_gpu_dspkg(const char *p_noise_dstex_path, const char *p_solid_dstex_path,
        const char *p_dspkg_path, const char *p_noise_virtual, const char *p_solid_virtual,
        godot::PackedByteArray &r_noise_chain) {
    constexpr int kChunkedSize = 1024;
    constexpr int kChunkedMips = 3;
    constexpr int kChunkKb = 256;
    godot::PackedByteArray noise;
    {
        int width = kChunkedSize;
        int height = kChunkedSize;
        for (int mip = 0; mip < kChunkedMips; ++mip) {
            godot::PackedByteArray level;
            level.resize(static_cast<int64_t>(width) * static_cast<int64_t>(height) * 4);
            uint8_t *writer = level.ptrw();
            uint32_t state = 0x9E3779B9u + static_cast<uint32_t>(mip) * 7919u;
            for (int64_t i = 0; i < level.size(); ++i) {
                state = state * 1664525u + 1013904223u;
                writer[i] = static_cast<uint8_t>(state >> 24);
            }
            noise.append_array(level);
            width = std::max(1, width / 2);
            height = std::max(1, height / 2);
        }
    }
    godot::PackedByteArray solid;
    solid.resize(static_cast<int64_t>(kChunkedSize) * static_cast<int64_t>(kChunkedSize) * 4);
    memset(solid.ptrw(), 0x7F, static_cast<size_t>(solid.size()));

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    if (dstex.is_null()) {
        return false;
    }
    if (dstex->write_to_file(godot::String(p_noise_dstex_path), noise, kChunkedSize, kChunkedSize,
                godot::Image::FORMAT_RGBA8, kChunkedMips, 1, false, false, 0, 0, 0, kChunkKb) != godot::OK) {
        return false;
    }
    if (dstex->write_to_file(godot::String(p_solid_dstex_path), solid, kChunkedSize, kChunkedSize,
                godot::Image::FORMAT_RGBA8, 1, 1, false, false, 0, 0, 0, kChunkKb) != godot::OK) {
        return false;
    }
    godot::Dictionary noise_header = dstex->read_header(godot::String(p_noise_dstex_path));
    godot::Dictionary solid_header = dstex->read_header(godot::String(p_solid_dstex_path));
    if (noise_header.is_empty() || solid_header.is_empty() ||
            !(bool)noise_header.get("chunked", false) || !(bool)solid_header.get("chunked", false)) {
        return false;
    }
    r_noise_chain = noise;
    godot::Ref<godot::DSPkg> builder;
    builder.instantiate();
    if (builder.is_null()) {
        return false;
    }
    if (builder->create(godot::String(p_dspkg_path)) != godot::OK) {
        return false;
    }
    if (builder->add_texture(godot::String(p_noise_virtual), godot::String(p_noise_dstex_path)) != godot::OK) {
        return false;
    }
    if (builder->add_texture(godot::String(p_solid_virtual), godot::String(p_solid_dstex_path)) != godot::OK) {
        return false;
    }
    if (builder->finalize() != godot::OK) {
        return false;
    }
    return publish_textures_dspkg(p_dspkg_path, p_noise_virtual, p_solid_virtual);
}

// Deterministic *natural* (unpadded) block bytes for a linear-only RD format.
// Arbitrary block bytes are valid BC4/BC5 data (each block is an independent
// endpoint pair plus indices), and using them instead of a compressor output
// makes the readback equality check stricter: any misplaced byte, swapped row
// or wrong mip boundary shows up as a mismatch.
godot::PackedByteArray make_linear_raw(godot::Image::Format p_format, int p_width, int p_height, int p_mip_count) {
    int64_t total = 0;
    uint32_t mip_width = static_cast<uint32_t>(p_width);
    uint32_t mip_height = static_cast<uint32_t>(p_height);
    for (int i = 0; i < p_mip_count; ++i) {
        godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(mip_width, mip_height, p_format);
        total += static_cast<int64_t>(layout.source_size);
        mip_width = mip_width > 1 ? (mip_width >> 1) : 1;
        mip_height = mip_height > 1 ? (mip_height >> 1) : 1;
    }
    godot::PackedByteArray raw;
    raw.resize(total);
    uint8_t *writer = raw.ptrw();
    uint32_t state = 0x9E3779B9u ^ static_cast<uint32_t>(p_format);
    for (int64_t i = 0; i < total; ++i) {
        state = state * 1664525u + 1013904223u;
        writer[i] = static_cast<uint8_t>(state >> 24);
    }
    return raw;
}

// Chain totals for one mip set: natural (tight rows) and 256B-row footprints.
void linear_chain_sizes(godot::Image::Format p_format, int p_width, int p_height, int p_mip_count,
        int64_t &r_natural, int64_t &r_footprint) {
    r_natural = 0;
    r_footprint = 0;
    uint32_t mip_width = static_cast<uint32_t>(p_width);
    uint32_t mip_height = static_cast<uint32_t>(p_height);
    for (int i = 0; i < p_mip_count; ++i) {
        godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(mip_width, mip_height, p_format);
        r_natural += static_cast<int64_t>(layout.source_size);
        r_footprint += static_cast<int64_t>(layout.footprint_size);
        mip_width = mip_width > 1 ? (mip_width >> 1) : 1;
        mip_height = mip_height > 1 ? (mip_height >> 1) : 1;
    }
}

bool write_linear_dstex(const char *p_path, godot::Image::Format p_format, int p_width, int p_height,
        int p_mip_count, const godot::PackedByteArray &p_raw) {
    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    if (dstex.is_null()) {
        return false;
    }
    return dstex->write_to_file(godot::String(p_path), p_raw, p_width, p_height,
                   static_cast<int>(p_format), p_mip_count, 1) == godot::OK;
}

// BC7 chunked fixture for the row-range unit check. 256 wide gives a 1024-byte
// block row (64 blocks * 16 bytes, already 256-aligned), so a 16 KiB chunk
// target is exactly 16 block rows. A distinct constant per block row keeps the
// payload compressible (so the writer keeps the GDeflate chunk path instead of
// falling back to NONE) and makes any displaced band visible in the readback.
// For this width the padded footprint and the tight natural image are the same
// size and bytes, so the padded buffer can be compared as readback_matches_natural
// expects it.
bool write_chunked_bc7_dstex(const char *p_path, int p_width, int p_height, int p_chunk_kb,
        godot::PackedByteArray &r_expected) {
    const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(
            static_cast<uint32_t>(p_width), static_cast<uint32_t>(p_height),
            godot::Image::FORMAT_BPTC_RGBA);
    if (layout.footprint_size == 0 || layout.row_pitch == 0) {
        return false;
    }
    r_expected.resize(static_cast<int64_t>(layout.footprint_size));
    uint8_t *writer = r_expected.ptrw();
    for (uint64_t row = 0; row < layout.row_count; ++row) {
        memset(writer + row * layout.row_pitch, static_cast<int>((row * 37u + 11u) & 0xFFu),
                static_cast<size_t>(layout.row_pitch));
    }
    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    if (dstex.is_null()) {
        return false;
    }
    return dstex->write_to_file(godot::String(p_path), r_expected, p_width, p_height,
                   godot::Image::FORMAT_BPTC_RGBA, 1, 1, false, false, 0, 0, 0, p_chunk_kb) == godot::OK;
}

// Compares an RD readback against the natural payload that went into the
// fixture. The D3D12 copy path returns either tight rows or 256B-padded rows
// depending on the format path, so exactly one of those two shapes is accepted
// and compared byte-for-byte.
bool readback_matches_natural(const godot::PackedByteArray &p_readback, const godot::PackedByteArray &p_expected,
        godot::Image::Format p_format, int p_width, int p_height, int p_mip_count, std::string &r_detail) {
    int64_t natural_total = 0;
    int64_t footprint_total = 0;
    linear_chain_sizes(p_format, p_width, p_height, p_mip_count, natural_total, footprint_total);
    if (p_readback.size() == natural_total) {
        r_detail = "tight";
        return memcmp(p_readback.ptr(), p_expected.ptr(), static_cast<size_t>(natural_total)) == 0;
    }
    if (p_readback.size() != footprint_total) {
        r_detail = "unexpected readback size " + std::to_string(p_readback.size()) +
                " (tight=" + std::to_string(natural_total) + ", padded=" + std::to_string(footprint_total) + ")";
        return false;
    }
    r_detail = "padded";
    int64_t read_offset = 0;
    int64_t expected_offset = 0;
    uint32_t mip_width = static_cast<uint32_t>(p_width);
    uint32_t mip_height = static_cast<uint32_t>(p_height);
    for (int i = 0; i < p_mip_count; ++i) {
        godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(mip_width, mip_height, p_format);
        godot::PackedByteArray padded = p_readback.slice(read_offset, read_offset + static_cast<int64_t>(layout.footprint_size));
        godot::PackedByteArray natural = godot::DSTex::unpad_footprint_mip(padded, mip_width, mip_height, p_format);
        if (natural.size() != static_cast<int64_t>(layout.source_size) ||
                memcmp(natural.ptr(), p_expected.ptr() + expected_offset, static_cast<size_t>(layout.source_size)) != 0) {
            r_detail = "padded mip " + std::to_string(i) + " mismatch";
            return false;
        }
        read_offset += static_cast<int64_t>(layout.footprint_size);
        expected_offset += static_cast<int64_t>(layout.source_size);
        mip_width = mip_width > 1 ? (mip_width >> 1) : 1;
        mip_height = mip_height > 1 ? (mip_height >> 1) : 1;
    }
    return true;
}

void remove_abs(const char *p_path) {
    // Loud (not silent): a leftover res://textures.dspkg poisons every
    // later resolve, and silent ignores hid a locked-file incident for
    // hours. Failure here is advisory (callers re-verify after copy).
    godot::Error err = godot::DirAccess::remove_absolute(godot::String(p_path));
    if (err != godot::OK && err != godot::ERR_FILE_NOT_FOUND) {
        godot::UtilityFunctions::push_warning("gpu_prewarm test: remove failed for ", godot::String(p_path),
                " (leaving a possibly stale file): ", (int64_t)err);
    }
}

godot::DSContext *require_singleton_context(::gdextest::TestContext &ctx) {
    // Module-lifecycle singleton: register_types memnews DSContext at load
    // and the static singleton keeps the first instance, so a test memnew
    // can NEVER replace it (the ctor only sets the static when null).
    // Drive the real singleton: preloader/loader resolve through
    // get_singleton(), while a private instance would observe vacuous tag
    // progress (unknown tags read complete) and miss the cache.
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        GDEX_SKIP("DSContext singleton unavailable (module init did not run)");
    }
    if (!ds->is_initialized() && (!ds->initialize_ds() || !ds->is_initialized())) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
    }
    ctx.add_teardown([]() {
        godot::DSContext *live = godot::DSContext::get_singleton();
        if (live != nullptr) {
            live->shutdown_ds();
        }
    });
    return ds;
}

godot::DSTextureCache *new_test_cache(::gdextest::TestContext &ctx) {
    godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
    cache->set_enabled(true);
    ctx.add_teardown([cache]() {
        cache->clear();
        memdelete(cache);
    });
    return cache;
}

// Drives stream flush + completion collect + budgeted build until the tag
// settles or the deadline passes. The windowed render thread executes the
// posted GPU chunk callback on its own frames; this loop only pumps the
// main-thread side. (Time, not OS, carries get_ticks_msec in godot-cpp.)
bool drive_prewarm_to_settled(godot::DSContext *ds, godot::DSTextureCache *cache, uint64_t p_tag, uint64_t p_deadline_ms) {
    godot::OS *os = godot::OS::get_singleton();
    godot::Time *time = godot::Time::get_singleton();
    if (os == nullptr || time == nullptr) {
        return false;
    }
    while (time->get_ticks_msec() < p_deadline_ms) {
        cache->pump_gpu_prewarm();
        if (ds->has_stream_pending()) {
            ds->flush_stream_async();
        }
        ds->collect_completed_results();
        cache->poll_completed(p_tag, 0, 0);
        if (ds->is_prewarm_complete(p_tag)) {
            return true;
        }
        os->delay_msec(100);
    }
    return ds->is_prewarm_complete(p_tag);
}

} // namespace

GDEX_TEST(gpu_prewarm, render_post_smoke) {
    // Proves the call_on_render_thread post mechanism itself (no prewarm
    // state involved). Runs everywhere: the no-throw assertion holds on
    // any driver; the ran-flag is only asserted under d3d12 (headless
    // dummy has no pumping render thread).
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    if (rs == nullptr) {
        GDEX_SKIP("no RenderingServer singleton");
    }
    g_render_cb_ran.store(false);
    try {
        godot::Callable cb = callable_mp_static(test_render_cb_body);
        rs->call_on_render_thread(cb);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("trivial render post threw std: ") + e.what());
    } catch (...) {
        GDEX_FAIL("trivial render post threw unknown.");
    }
    if (rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
        return;
    }
    godot::OS *os = godot::OS::get_singleton();
    for (int i = 0; i < 40 && !g_render_cb_ran.load(); ++i) {
        if (os != nullptr) {
            os->delay_msec(50);
        }
    }
    GDEX_EXPECT_TRUE(g_render_cb_ran.load());
}

GDEX_TEST_T(gpu_prewarm, dma_fills_vram_texture, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    // Drop file handles an earlier suite may still have in flight before
    // staging: a previously loaded res://textures.dspkg cannot be removed or
    // replaced while a batch owns its handle (the copy reports success and the
    // safe-save commit rolls back). Handles close at batch completion now, so
    // this only covers a batch that has not retired yet.
    // require_singleton_context re-initializes right after.
    if (godot::DSContext *pre = godot::DSContext::get_singleton()) {
        pre->shutdown_ds();
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *dstex_path = "user://gdextest_gpu_prewarm_dma.dstex";
    const char *dspkg_path = "user://gdextest_gpu_prewarm_dma.dspkg";
    const char *virtual_path = "res://gdextest_gpu_prewarm_dma.png";
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
    }
    ctx.add_teardown([ds, ps]() {
        if (ps) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        // Shutdown FIRST: a batch can still own the IDStorageFile handle for
        // res://textures.dspkg, and Windows refuses the remove while it does
        // (removing first fails silently and poisons the next suite with a
        // stale archive).
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_gpu_prewarm_dma.dstex");
        remove_abs("user://gdextest_gpu_prewarm_dma.dspkg");
        godot::DSPreloader::shutdown();
    });
    if (!stage_gpu_dspkg(dstex_path, dspkg_path, virtual_path, "res://gdextest_gpu_prewarm_dctl.png")) {
        GDEX_ABORT_TEST("textures.dspkg staging failed");
    }

    // Staging proof (mirrors the mem test): the DMA virtual path must
    // resolve with v2 GPU metadata before the prewarm calls run.
    {
        godot::Ref<godot::DSPkg> probe;
        probe.instantiate();
        GDEX_ASSERT_TRUE(probe.is_valid());
        GDEX_ASSERT_EQ((int64_t)probe->open(godot::String("res://textures.dspkg")), (int64_t)godot::OK);
        GDEX_EXPECT_TRUE(probe->has_texture(godot::String(virtual_path)));
        godot::Dictionary info = probe->get_entry_info(godot::String(virtual_path));
        GDEX_EXPECT_TRUE((bool)info.get("has_gpu_metadata", false));
        GDEX_EXPECT_EQ((int64_t)info.get("mip_count", 0), (int64_t)kGpuMipCount);
    }

    // Old-path probe removed after diagnosis (the control in
    // graceful_memory_fallback covers the shared path permanently):
    // resolve works for both entries; the DMA miss was vacuous
    // completion, not resolution.
    godot::PackedStringArray paths;
    paths.push_back(godot::String(virtual_path));
    // Phase wrappers: neither block contains GDEX macros (which must
    // propagate), so a C++ exception here is named instead of surfacing
    // as "unexpected exception in test body".
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);
    // Denominator contract proof: the expected total must be established upfront
    // at frame 0, before driving completion, so progress ratio never regresses.
    {
        godot::Vector2i initial_prog = ds->get_prewarm_progress(tag);
        GDEX_EXPECT_GT((int64_t)initial_prog.y, (int64_t)0);
    }

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    bool settled = false;
    try {
        settled = drive_prewarm_to_settled(ds, cache, tag, deadline);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("drive loop threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("drive loop threw an unknown exception.");
    }
    if (!settled) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("GPU prewarm tag did not settle (done=") +
                std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
    }
    // Enqueue proof: the render-thread chunk must have attached at least
    // one request (total>0). total==0 with a settled tag means the chunk
    // never allocated/enqueued (vacuous completion).
    {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_EXPECT_GT((int64_t)progress.y, (int64_t)0);
        GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(tag), 0);
    }

    godot::Ref<godot::Texture2D> tex =
            cache->get_cached(godot::String(virtual_path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(tex.is_valid());
    GDEX_EXPECT_EQ(tex->get_width(), kGpuTexWidth);
    GDEX_EXPECT_EQ(tex->get_height(), kGpuTexHeight);
    // DMA proof: the resident must be a VRAM-backed Texture2DRD, not the
    // ImageTexture the CPU fallback would have built.
    godot::Ref<godot::Texture2DRD> gpu = tex;
    GDEX_EXPECT_TRUE(gpu.is_valid());
}

GDEX_TEST_T(gpu_prewarm, chunked_dma_fills_vram_texture, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (godot::DSContext *pre = godot::DSContext::get_singleton()) {
        pre->shutdown_ds();
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("no RenderingDevice for the chunked prewarm readback");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *noise_dstex_path = "user://gdextest_gpu_chunked_noise.dstex";
    const char *solid_dstex_path = "user://gdextest_gpu_chunked_solid.dstex";
    const char *dspkg_path = "user://gdextest_gpu_chunked.dspkg";
    const char *noise_virtual_path = "res://gdextest_gpu_chunked_noise.png";
    const char *solid_virtual_path = "res://gdextest_gpu_chunked_solid.png";
    godot::PackedByteArray noise_chain;
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
    }
    ctx.add_teardown([ds, ps]() {
        if (ps) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_gpu_chunked_noise.dstex");
        remove_abs("user://gdextest_gpu_chunked_solid.dstex");
        remove_abs("user://gdextest_gpu_chunked.dspkg");
        godot::DSPreloader::shutdown();
    });
    if (!stage_chunked_gpu_dspkg(noise_dstex_path, solid_dstex_path, dspkg_path, noise_virtual_path,
                solid_virtual_path, noise_chain)) {
        GDEX_ABORT_TEST("chunked textures.dspkg staging failed");
    }

    // Both entries must resolve as chunked before the prewarm runs: this is
    // what routes them to the per-chunk row-range GPU path instead of the
    // single-request path (or the CPU fallback).
    {
        godot::Ref<godot::DSPkg> probe;
        probe.instantiate();
        GDEX_ASSERT_TRUE(probe.is_valid());
        GDEX_ASSERT_EQ((int64_t)probe->open(godot::String("res://textures.dspkg")), (int64_t)godot::OK);
        for (const char *entry_path : { noise_virtual_path, solid_virtual_path }) {
            GDEX_ASSERT_TRUE(probe->has_texture(godot::String(entry_path)));
            godot::Dictionary info = probe->get_entry_info(godot::String(entry_path));
            GDEX_EXPECT_TRUE((bool)info.get("chunked", false));
        }
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(noise_virtual_path));
    paths.push_back(godot::String(solid_virtual_path));
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 30000;
    bool settled = false;
    try {
        settled = drive_prewarm_to_settled(ds, cache, tag, deadline);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("drive loop threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("drive loop threw an unknown exception.");
    }
    if (!settled) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("Chunked GPU prewarm tag did not settle (done=") +
                std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
    }
    // The tag total must count one unit per staged request, not one per texture
    // (#0247). The noise entry fans out to 16 + 4 + 1 units (its 256x256 tail mip
    // is a single chunk) and the solid entry to 16, so a regression to
    // texture-granular totals shows up here as total == 2 and a progress bar
    // that reads 100% while most of the DMA is still in flight.
    {
        int64_t expected_units = 0;
        for (const char *dstex_path : { noise_dstex_path, solid_dstex_path }) {
            godot::Ref<godot::DSTex> probe;
            probe.instantiate();
            godot::Dictionary header = probe->read_header(godot::String(dstex_path));
            GDEX_ASSERT_TRUE(header.has("mip_chunk_counts"));
            const godot::PackedInt32Array counts = header["mip_chunk_counts"];
            for (int64_t mip = 0; mip < counts.size(); ++mip) {
                expected_units += counts[mip] > 1 ? counts[mip] : 1;
            }
        }
        GDEX_EXPECT_GT(expected_units, static_cast<int64_t>(2));
        const godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_EXPECT_EQ(static_cast<int64_t>(progress.y), expected_units);
        GDEX_EXPECT_EQ(static_cast<int64_t>(progress.x), expected_units);
    }
    // Settle on the build queue too: the native tag flag can turn true while an
    // entry is still waiting for poll_completed() to wrap its RID.
    {
        const uint64_t build_deadline = godot::Time::get_singleton()->get_ticks_msec() + 10000;
        while (godot::DSPreloader::get_unbuilt_prewarm_count(tag) > 0 &&
                godot::Time::get_singleton()->get_ticks_msec() < build_deadline) {
            cache->poll_completed(tag, 0, 0);
            godot::OS::get_singleton()->delay_msec(20);
        }
        GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(tag), 0);
    }

    // Both residents must be VRAM-backed Texture2DRD: the NONE path (noise)
    // and the GDeflate path (solid) each fanned out to row-range requests, and
    // neither may have fallen back to the CPU ImageTexture route.
    for (const char *entry_path : { noise_virtual_path, solid_virtual_path }) {
        godot::Ref<godot::Texture2D> tex =
                cache->get_cached(godot::String(entry_path), godot::DSTextureCache::CACHE_MODE_REUSE);
        GDEX_ASSERT_TRUE(tex.is_valid());
        GDEX_EXPECT_EQ(tex->get_width(), 1024);
        GDEX_EXPECT_EQ(tex->get_height(), 1024);
        godot::Ref<godot::Texture2DRD> gpu = tex;
        GDEX_EXPECT_TRUE(gpu.is_valid());
    }

    // The whole chain must have landed, including the single-chunk tail mips
    // that carry no chunk-table entry: read the resident back and compare every
    // mip, not just the base level the residency check covers.
    {
        godot::Ref<godot::Texture2D> tex =
                cache->get_cached(godot::String(noise_virtual_path), godot::DSTextureCache::CACHE_MODE_REUSE);
        GDEX_ASSERT_TRUE(tex.is_valid());
        godot::Ref<godot::Texture2DRD> gpu = tex;
        GDEX_ASSERT_TRUE(gpu.is_valid());
        const godot::RID rid = gpu->get_texture_rd_rid();
        GDEX_ASSERT_TRUE(rid.is_valid());
        const godot::PackedByteArray readback = rd->texture_get_data(rid, 0);
        GDEX_ASSERT_EQ(readback.size(), noise_chain.size());
        GDEX_EXPECT_TRUE(memcmp(readback.ptr(), noise_chain.ptr(),
                static_cast<size_t>(noise_chain.size())) == 0);
    }
}

GDEX_TEST_T(gpu_prewarm, linear_formats_fill_vram_texture, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("no RenderingDevice for the readback check");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    struct LinearCase {
        const char *path;
        godot::Image::Format format;
        const char *label;
    };
    const LinearCase cases[] = {
        { "user://gdextest_gpu_prewarm_bc5.dstex", godot::Image::FORMAT_RGTC_RG, "BC5" },
        { "user://gdextest_gpu_prewarm_bc4.dstex", godot::Image::FORMAT_RGTC_R, "BC4" },
    };
    const int case_count = static_cast<int>(sizeof(cases) / sizeof(cases[0]));

    ctx.add_teardown([ds]() {
        // Shutdown FIRST: a batch may still own the staged file handle, and a
        // failed remove poisons later suites through a stale fixture.
        ds->shutdown_ds();
        remove_abs("user://gdextest_gpu_prewarm_bc5.dstex");
        remove_abs("user://gdextest_gpu_prewarm_bc4.dstex");
        godot::DSPreloader::shutdown();
    });

    godot::PackedStringArray paths;
    godot::PackedByteArray expected[2];
    for (int i = 0; i < case_count; ++i) {
        expected[i] = make_linear_raw(cases[i].format, kLinearTexWidth, kLinearTexHeight, kLinearMipCount);
        if (!write_linear_dstex(cases[i].path, cases[i].format, kLinearTexWidth, kLinearTexHeight, kLinearMipCount, expected[i])) {
            GDEX_ABORT_TEST("linear .dstex staging failed");
        }
        paths.push_back(godot::String(cases[i].path));
    }

    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);
    {
        // Both payloads must be counted up front; a memory-path fallback would
        // also report this total, so this only guards the denominator contract.
        godot::Vector2i initial_prog = ds->get_prewarm_progress(tag);
        GDEX_EXPECT_EQ(static_cast<int64_t>(initial_prog.y), static_cast<int64_t>(case_count));
    }

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("linear prewarm tag did not settle (done=") + std::to_string(progress.x) +
                ", total=" + std::to_string(progress.y) + ").");
    }
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::DSPreloader::get_unbuilt_prewarm_count(tag)), static_cast<int64_t>(0));

    for (int i = 0; i < case_count; ++i) {
        const std::string label(cases[i].label);
        godot::Ref<godot::Texture2D> tex =
                cache->get_cached(godot::String(cases[i].path), godot::DSTextureCache::CACHE_MODE_REUSE);
        GDEX_ASSERT_TRUE(tex.is_valid());
        GDEX_EXPECT_EQ(static_cast<int64_t>(tex->get_width()), static_cast<int64_t>(kLinearTexWidth));
        GDEX_EXPECT_EQ(static_cast<int64_t>(tex->get_height()), static_cast<int64_t>(kLinearTexHeight));
        // The widened gate must put this entry on the GPU path: before the
        // change the identical payload completed as an ImageTexture.
        godot::Ref<godot::Texture2DRD> gpu = tex;
        GDEX_EXPECT_TRUE(gpu.is_valid());
        if (gpu.is_null()) {
            continue;
        }
        godot::RID texture_rid = gpu->get_texture_rd_rid();
        GDEX_EXPECT_TRUE(texture_rid.is_valid());
        if (!texture_rid.is_valid()) {
            continue;
        }
        godot::Ref<godot::RDTextureFormat> rd_format = rd->texture_get_format(texture_rid);
        GDEX_EXPECT_TRUE(rd_format.is_valid());
        if (rd_format.is_valid()) {
            GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_format()),
                    static_cast<int64_t>(godot::DSTex::godot_format_to_rd_format(static_cast<int>(cases[i].format))));
            GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_mipmaps()), static_cast<int64_t>(kLinearMipCount));
        }
        // Content proof: DMA-filled bytes must equal the natural payload that
        // went into the fixture (padded rows trimmed).
        godot::PackedByteArray readback = rd->texture_get_data(texture_rid, 0);
        std::string detail;
        if (!readback_matches_natural(readback, expected[i], cases[i].format,
                    kLinearTexWidth, kLinearTexHeight, kLinearMipCount, detail)) {
            GDEX_FAIL(label + " GPU readback mismatch (readback=" + std::to_string(readback.size()) + "): " + detail);
        }
    }
}

GDEX_TEST_T(gpu_prewarm, bc7_fill_vram_texture, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("no RenderingDevice for the readback check");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *path = "user://gdextest_gpu_prewarm_bc7.dstex";
    ctx.add_teardown([ds, path]() {
        ds->shutdown_ds();
        remove_abs(path);
        godot::DSPreloader::shutdown();
    });

    // Arbitrary bytes are valid as BC7 texture data (the GPU samples, it does
    // not decode on upload), and they make any misplaced byte visible.
    godot::PackedByteArray expected =
            make_linear_raw(godot::Image::FORMAT_BPTC_RGBA, kLinearTexWidth, kLinearTexHeight, kLinearMipCount);
    if (!write_linear_dstex(path, godot::Image::FORMAT_BPTC_RGBA, kLinearTexWidth, kLinearTexHeight,
                kLinearMipCount, expected)) {
        GDEX_ABORT_TEST("BC7 .dstex staging failed");
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(path));
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("BC7 prewarm tag did not settle (done=") + std::to_string(progress.x) +
                ", total=" + std::to_string(progress.y) + ").");
    }
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::DSPreloader::get_unbuilt_prewarm_count(tag)), static_cast<int64_t>(0));

    godot::Ref<godot::Texture2D> tex = cache->get_cached(godot::String(path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(tex.is_valid());
    GDEX_EXPECT_EQ(static_cast<int64_t>(tex->get_width()), static_cast<int64_t>(kLinearTexWidth));
    GDEX_EXPECT_EQ(static_cast<int64_t>(tex->get_height()), static_cast<int64_t>(kLinearTexHeight));

    godot::Ref<godot::Texture2DRD> gpu = tex;
    GDEX_EXPECT_TRUE(gpu.is_valid());
    if (gpu.is_null()) {
        return;
    }
    godot::RID texture_rid = gpu->get_texture_rd_rid();
    GDEX_EXPECT_TRUE(texture_rid.is_valid());
    if (!texture_rid.is_valid()) {
        return;
    }
    godot::Ref<godot::RDTextureFormat> rd_format = rd->texture_get_format(texture_rid);
    GDEX_EXPECT_TRUE(rd_format.is_valid());
    if (rd_format.is_valid()) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_format()),
                static_cast<int64_t>(godot::DSTex::godot_format_to_rd_format(static_cast<int>(godot::Image::FORMAT_BPTC_RGBA))));
        GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_mipmaps()), static_cast<int64_t>(kLinearMipCount));
    }

    godot::PackedByteArray readback = rd->texture_get_data(texture_rid, 0);
    std::string detail;
    if (!readback_matches_natural(readback, expected, godot::Image::FORMAT_BPTC_RGBA,
                kLinearTexWidth, kLinearTexHeight, kLinearMipCount, detail)) {
        GDEX_FAIL("BC7 GPU readback mismatch (readback=" + std::to_string(readback.size()) + "): " + detail);
    }
}

GDEX_TEST_T(gpu_prewarm, bc6h_layered_fill_vram_texture, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("no RenderingDevice for the readback check");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *path = "user://gdextest_gpu_prewarm_bc6h_array.dstex";
    ctx.add_teardown([ds, path]() {
        ds->shutdown_ds();
        remove_abs(path);
        godot::DSPreloader::shutdown();
    });

    // HDR lightmap atlases are layered BC6H 2D_ARRAYs. Arbitrary block bytes
    // are valid BC6H data; a per-layer XOR makes a swapped or misplaced layer
    // visible in the readback proof.
    constexpr int kLayers = 2;
    godot::TypedArray<godot::PackedByteArray> layers;
    godot::PackedByteArray expected[kLayers];
    for (int layer = 0; layer < kLayers; ++layer) {
        expected[layer] = make_linear_raw(godot::Image::FORMAT_BPTC_RGBF,
                kLinearTexWidth, kLinearTexHeight, 1);
        uint8_t *bytes = expected[layer].ptrw();
        for (int64_t i = 0; i < expected[layer].size(); ++i) {
            bytes[i] = static_cast<uint8_t>(bytes[i] ^ (layer * 0x5A));
        }
        layers.push_back(expected[layer]);
    }

    godot::Ref<godot::DSTex> writer;
    writer.instantiate();
    GDEX_ASSERT_EQ(static_cast<int64_t>(writer->write_layered_to_file(
            godot::String(path), layers, kLinearTexWidth, kLinearTexHeight,
            godot::Image::FORMAT_BPTC_RGBF, 1, 1)),
            static_cast<int64_t>(godot::OK));

    godot::PackedStringArray paths;
    paths.push_back(godot::String(path));
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);
    const godot::Vector2i initial_progress = ds->get_prewarm_progress(tag);
    GDEX_EXPECT_EQ(static_cast<int64_t>(initial_progress.y), static_cast<int64_t>(1));

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("BC6H layered prewarm tag did not settle (done=") +
                std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
    }
    const godot::Vector2i settled_progress = ds->get_prewarm_progress(tag);
    GDEX_EXPECT_EQ(static_cast<int64_t>(settled_progress.x), static_cast<int64_t>(1));
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::DSPreloader::get_unbuilt_prewarm_count(tag)), static_cast<int64_t>(0));

    // Layered fixtures are TextureLayered, not Texture2D, so the Texture-typed
    // accessor is required here.
    godot::Ref<godot::Texture> tex = cache->get_cached_texture(godot::String(path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(tex.is_valid());

    // The widened gate must put this entry on the GPU path, not ImageTexture.
    godot::Ref<godot::Texture2DArrayRD> gpu = tex;
    GDEX_EXPECT_TRUE(gpu.is_valid());
    if (gpu.is_null()) {
        return;
    }
    const godot::RID texture_rid = gpu->get_texture_rd_rid();
    GDEX_EXPECT_TRUE(texture_rid.is_valid());
    if (!texture_rid.is_valid()) {
        return;
    }
    godot::Ref<godot::RDTextureFormat> rd_format = rd->texture_get_format(texture_rid);
    GDEX_EXPECT_TRUE(rd_format.is_valid());
    if (rd_format.is_valid()) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_format()),
                static_cast<int64_t>(godot::DSTex::godot_format_to_rd_format(
                        static_cast<int>(godot::Image::FORMAT_BPTC_RGBF))));
        GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_array_layers()), static_cast<int64_t>(kLayers));
        GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_mipmaps()), static_cast<int64_t>(1));
    }
    for (int layer = 0; layer < kLayers; ++layer) {
        const godot::PackedByteArray readback = rd->texture_get_data(texture_rid, static_cast<uint32_t>(layer));
        std::string detail;
        if (!readback_matches_natural(readback, expected[layer], godot::Image::FORMAT_BPTC_RGBF,
                    kLinearTexWidth, kLinearTexHeight, 1, detail)) {
            GDEX_FAIL("BC6H layer " + std::to_string(layer) + " GPU readback mismatch: " + detail);
        }
    }
}

GDEX_TEST_T(gpu_prewarm, bc6h_2d_fill_vram_texture, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("no RenderingDevice for the readback check");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *path = "user://gdextest_gpu_prewarm_bc6h_2d.dstex";
    ctx.add_teardown([ds, path]() {
        ds->shutdown_ds();
        remove_abs(path);
        godot::DSPreloader::shutdown();
    });

    // Arbitrary block bytes are valid BC6H storage; a deterministic pattern
    // makes a misplaced or truncated subresource visible in readback.
    godot::PackedByteArray expected = make_linear_raw(
            godot::Image::FORMAT_BPTC_RGBF, kLinearTexWidth, kLinearTexHeight, 1);
    if (!write_linear_dstex(path, godot::Image::FORMAT_BPTC_RGBF,
                kLinearTexWidth, kLinearTexHeight, 1, expected)) {
        GDEX_ABORT_TEST("2D BC6H .dstex staging failed");
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(path));
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("2D BC6H prewarm tag did not settle (done=") +
                std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
    }
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::DSPreloader::get_unbuilt_prewarm_count(tag)), static_cast<int64_t>(0));

    godot::Ref<godot::Texture2D> tex = cache->get_cached(godot::String(path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(tex.is_valid());

    // The widened eligibility gate must yield a Texture2DRD, not ImageTexture.
    godot::Ref<godot::Texture2DRD> gpu = tex;
    GDEX_EXPECT_TRUE(gpu.is_valid());
    if (gpu.is_null()) {
        return;
    }
    const godot::RID texture_rid = gpu->get_texture_rd_rid();
    GDEX_EXPECT_TRUE(texture_rid.is_valid());
    if (!texture_rid.is_valid()) {
        return;
    }
    godot::Ref<godot::RDTextureFormat> rd_format = rd->texture_get_format(texture_rid);
    GDEX_EXPECT_TRUE(rd_format.is_valid());
    if (rd_format.is_valid()) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_format()),
                static_cast<int64_t>(godot::DSTex::godot_format_to_rd_format(
                        static_cast<int>(godot::Image::FORMAT_BPTC_RGBF))));
        GDEX_EXPECT_EQ(static_cast<int64_t>(rd_format->get_mipmaps()), static_cast<int64_t>(1));
    }
    const godot::PackedByteArray readback = rd->texture_get_data(texture_rid, 0);
    std::string detail;
    if (!readback_matches_natural(readback, expected, godot::Image::FORMAT_BPTC_RGBF,
                kLinearTexWidth, kLinearTexHeight, 1, detail)) {
        GDEX_FAIL("2D BC6H GPU readback mismatch: " + detail);
    }
}

// Go/no-go gate for the 2D BC6H eligibility change: a D3D12 compute shader
// samples the prewarmed Texture2DRD and writes the decoded RGBA to a storage
// texture. The byte-exact readback above proves the DMA; this proves the
// sampler can actually decode 2D BC6H, which was the original reason 2D BC6H
// stayed on ImageTexture.
GDEX_TEST_T(gpu_prewarm, bc6h_2d_sampling_spike, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("no RenderingDevice for the sampling check");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *path = "user://gdextest_gpu_prewarm_bc6h_sample.dstex";
    ctx.add_teardown([ds, path]() {
        ds->shutdown_ds();
        remove_abs(path);
        godot::DSPreloader::shutdown();
    });

    // Compress a known constant HDR colour with Godot's own BC6H encoder so
    // the expected sampled value is known. BC6H is lossy, hence a tolerance.
    godot::Ref<godot::Image> source = godot::Image::create(4, 4, false, godot::Image::FORMAT_RGBAF);
    GDEX_ASSERT_TRUE(source.is_valid());
    const godot::Color expected_color(1.5f, 0.75f, 0.25f, 1.0f);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            source->set_pixel(x, y, expected_color);
        }
    }
    GDEX_ASSERT_EQ(static_cast<int64_t>(source->compress(
                           godot::Image::COMPRESS_BPTC, godot::Image::COMPRESS_SOURCE_GENERIC)),
            static_cast<int64_t>(godot::OK));
    const godot::Image::Format compressed_format = source->get_format();
    if (compressed_format != godot::Image::FORMAT_BPTC_RGBF &&
            compressed_format != godot::Image::FORMAT_BPTC_RGBFU) {
        GDEX_ABORT_TEST("HDR BPTC compression did not produce BC6H");
    }
    if (!write_linear_dstex(path, compressed_format, 4, 4, 1, source->get_data())) {
        GDEX_ABORT_TEST("2D BC6H sampling .dstex staging failed");
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(path));
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);
    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        GDEX_FAIL("2D BC6H sampling prewarm tag did not settle");
    }
    godot::Ref<godot::Texture2D> tex = cache->get_cached(godot::String(path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(tex.is_valid());
    godot::Ref<godot::Texture2DRD> gpu = tex;
    GDEX_ASSERT_TRUE(gpu.is_valid());
    if (gpu.is_null()) {
        return;
    }
    const godot::RID tex_rid = gpu->get_texture_rd_rid();
    GDEX_ASSERT_TRUE(tex_rid.is_valid());
    if (!tex_rid.is_valid()) {
        return;
    }

    // Runtime-compiled compute shader: separate sampled image and sampler
    // uniforms bound to the prewarmed BC6H texture, storing the decoded
    // colour into a 1x1 RGBA32F storage texture.
    static const char kComputeSource[] = R"(#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform texture2D src_tex;
layout(set = 0, binding = 1) uniform sampler src_sampler;
layout(set = 0, binding = 2, rgba32f) uniform image2D dst_img;

void main() {
    vec4 value = texture(sampler2D(src_tex, src_sampler), vec2(0.5, 0.5));
    imageStore(dst_img, ivec2(0, 0), value);
}
)";
    godot::Ref<godot::RDShaderSource> shader_source;
    shader_source.instantiate();
    shader_source->set_stage_source(godot::RenderingDevice::SHADER_STAGE_COMPUTE, godot::String(kComputeSource));
    godot::Ref<godot::RDShaderSPIRV> spirv = rd->shader_compile_spirv_from_source(shader_source, false);
    if (spirv.is_null()) {
        GDEX_FAIL("BC6H sampling compute shader failed to compile (null SPIR-V)");
        return;
    }
    const godot::String shader_error = spirv->get_stage_compile_error(godot::RenderingDevice::SHADER_STAGE_COMPUTE);
    if (!shader_error.is_empty()) {
        GDEX_FAIL("BC6H sampling compute shader compile error: " + ::gdextest::to_std_string(shader_error));
        return;
    }
    const godot::RID shader = rd->shader_create_from_spirv(spirv);
    if (!shader.is_valid()) {
        GDEX_FAIL("BC6H sampling compute shader RID is invalid");
        return;
    }
    const godot::RID pipeline = rd->compute_pipeline_create(shader);
    if (!pipeline.is_valid()) {
        GDEX_FAIL("BC6H sampling compute pipeline is invalid");
        return;
    }

    godot::Ref<godot::RDTextureFormat> out_format;
    out_format.instantiate();
    out_format->set_width(1);
    out_format->set_height(1);
    out_format->set_format(godot::RenderingDevice::DATA_FORMAT_R32G32B32A32_SFLOAT);
    out_format->set_mipmaps(1);
    out_format->set_texture_type(godot::RenderingDevice::TEXTURE_TYPE_2D);
    out_format->set_usage_bits(godot::RenderingDevice::TEXTURE_USAGE_STORAGE_BIT |
            godot::RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT);
    godot::Ref<godot::RDTextureView> out_view;
    out_view.instantiate();
    const godot::RID out_tex = rd->texture_create(out_format, out_view, godot::TypedArray<godot::PackedByteArray>());
    if (!out_tex.is_valid()) {
        GDEX_FAIL("BC6H sampling output texture is invalid");
        return;
    }
    godot::Ref<godot::RDSamplerState> sampler_state;
    sampler_state.instantiate();
    const godot::RID sampler = rd->sampler_create(sampler_state);

    godot::TypedArray<godot::Ref<godot::RDUniform>> uniforms;
    godot::Ref<godot::RDUniform> tex_uniform;
    tex_uniform.instantiate();
    tex_uniform->set_uniform_type(godot::RenderingDevice::UNIFORM_TYPE_TEXTURE);
    tex_uniform->set_binding(0);
    tex_uniform->add_id(tex_rid);
    uniforms.push_back(tex_uniform);
    godot::Ref<godot::RDUniform> sampler_uniform;
    sampler_uniform.instantiate();
    sampler_uniform->set_uniform_type(godot::RenderingDevice::UNIFORM_TYPE_SAMPLER);
    sampler_uniform->set_binding(1);
    sampler_uniform->add_id(sampler);
    uniforms.push_back(sampler_uniform);
    godot::Ref<godot::RDUniform> image_uniform;
    image_uniform.instantiate();
    image_uniform->set_uniform_type(godot::RenderingDevice::UNIFORM_TYPE_IMAGE);
    image_uniform->set_binding(2);
    image_uniform->add_id(out_tex);
    uniforms.push_back(image_uniform);
    const godot::RID uniform_set = rd->uniform_set_create(uniforms, shader, 0);
    if (!uniform_set.is_valid()) {
        GDEX_FAIL("BC6H sampling uniform set is invalid");
        return;
    }

    const int64_t list = rd->compute_list_begin();
    rd->compute_list_bind_compute_pipeline(list, pipeline);
    rd->compute_list_bind_uniform_set(list, uniform_set, 0);
    rd->compute_list_dispatch(list, 1, 1, 1);
    rd->compute_list_end();
    rd->submit();
    rd->sync();

    const godot::PackedByteArray out_bytes = rd->texture_get_data(out_tex, 0);
    if (out_bytes.size() < 16) {
        GDEX_FAIL("BC6H sampling readback too small: " + std::to_string(out_bytes.size()));
        return;
    }
    float decoded[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    std::memcpy(decoded, out_bytes.ptr(), sizeof(decoded));
    const float wanted[4] = { 1.5f, 0.75f, 0.25f, 1.0f };
    std::string detail;
    for (int i = 0; i < 4; ++i) {
        if (std::fabs(decoded[i] - wanted[i]) > 0.05f) {
            detail += " channel " + std::to_string(i) + " expected " + std::to_string(wanted[i]) +
                    " got " + std::to_string(decoded[i]);
        }
    }
    if (!detail.empty()) {
        GDEX_FAIL("2D BC6H shader sampling mismatch:" + detail);
    }

    rd->free_rid(uniform_set);
    rd->free_rid(sampler);
    rd->free_rid(out_tex);
    rd->free_rid(pipeline);
    rd->free_rid(shader);
}

// End-to-end counterpart of the compute spike: bind the prewarmed 2D BC6H
// Texture2DRD to a ShaderMaterial, render a ColorRect into a SubViewport and
// read the decoded pixel back. This proves the Godot material path, not just
// the RD sampler.
GDEX_TEST_ASYNC_T(gpu_prewarm, bc6h_2d_material_binding_spike,
        TAG_ASYNC | TAG_INTEGRATION | TAG_SLOW) {
#if !defined(_WIN32)
    (void)ctx;
    GDEX_SKIP("D3D12 material sampling check requires Windows.");
    co_return;
#else
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
        co_return;
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
        co_return;
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized() ||
            !ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled() ||
            !godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("D3D12 GPU prewarm unavailable.");
        co_return;
    }
    godot::SceneTree *tree = gdextest::engine_tree(ctx);
    if (tree == nullptr || tree->get_root() == nullptr) {
        GDEX_SKIP("No live SceneTree for the material check.");
        co_return;
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *path = "user://gdextest_gpu_prewarm_bc6h_material.dstex";
    ctx.add_teardown([ds, path]() {
        ds->shutdown_ds();
        remove_abs(path);
        godot::DSPreloader::shutdown();
    });

    godot::Ref<godot::Image> source = godot::Image::create(4, 4, false, godot::Image::FORMAT_RGBAF);
    GDEX_ASSERT_TRUE(source.is_valid());
    const godot::Color authored(0.2f, 0.4f, 0.6f, 1.0f);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            source->set_pixel(x, y, authored);
        }
    }
    GDEX_ASSERT_EQ(static_cast<int64_t>(source->compress(
                           godot::Image::COMPRESS_BPTC, godot::Image::COMPRESS_SOURCE_GENERIC)),
            static_cast<int64_t>(godot::OK));
    const godot::Image::Format compressed_format = source->get_format();
    if (compressed_format != godot::Image::FORMAT_BPTC_RGBF &&
            compressed_format != godot::Image::FORMAT_BPTC_RGBFU) {
        GDEX_ABORT_TEST("HDR BPTC compression did not produce BC6H");
    }
    if (!write_linear_dstex(path, compressed_format, 4, 4, 1, source->get_data())) {
        GDEX_ABORT_TEST("BC6H material .dstex staging failed");
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(path));
    const uint64_t tag = cache->prewarm_gpu_async(paths, 16, true);
    GDEX_ASSERT_TRUE(tag != 0);
    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        GDEX_FAIL("BC6H material prewarm tag did not settle");
        co_return;
    }
    godot::Ref<godot::Texture2D> cached = cache->get_cached(godot::String(path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(cached.is_valid());
    godot::Ref<godot::Texture2DRD> gpu = cached;
    GDEX_ASSERT_TRUE(gpu.is_valid());
    if (gpu.is_null()) {
        co_return;
    }

    godot::Ref<godot::Shader> shader;
    shader.instantiate();
    shader->set_code("shader_type canvas_item;\n"
                     "uniform sampler2D src_tex;\n"
                     "void fragment() { COLOR = texture(src_tex, UV); }\n");
    godot::Ref<godot::ShaderMaterial> material;
    material.instantiate();
    material->set_shader(shader);
    material->set_shader_parameter("src_tex", gpu);

    godot::SubViewport *viewport = memnew(godot::SubViewport);
    viewport->set_size(godot::Vector2i(4, 4));
    viewport->set_update_mode(godot::SubViewport::UPDATE_ALWAYS);
    viewport->set_clear_mode(godot::SubViewport::CLEAR_MODE_ALWAYS);
    godot::ColorRect *rect = memnew(godot::ColorRect);
    rect->set_size(godot::Vector2(4, 4));
    rect->set_material(material);
    viewport->add_child(rect);
    tree->get_root()->add_child(viewport);

    co_await ctx.await_frames(3);

    godot::Ref<godot::ViewportTexture> viewport_tex = viewport->get_texture();
    godot::Ref<godot::Image> rendered = viewport_tex.is_valid() ? viewport_tex->get_image() : godot::Ref<godot::Image>();
    if (rendered.is_null() || rendered->get_width() < 4 || rendered->get_height() < 4) {
        GDEX_FAIL("BC6H material viewport readback unavailable");
    } else {
        const godot::Color got = rendered->get_pixel(2, 2);
        const godot::Color as_linear = authored;
        const godot::Color as_srgb = authored.linear_to_srgb();
        auto close = [](const godot::Color &p_a, const godot::Color &p_b) {
            return std::fabs(p_a.r - p_b.r) <= 0.08f && std::fabs(p_a.g - p_b.g) <= 0.08f &&
                    std::fabs(p_a.b - p_b.b) <= 0.08f && std::fabs(p_a.a - p_b.a) <= 0.08f;
        };
        if (!close(got, as_linear) && !close(got, as_srgb)) {
            GDEX_FAIL(std::string("2D BC6H material sampling mismatch: got (") +
                    std::to_string(got.r) + ", " + std::to_string(got.g) + ", " + std::to_string(got.b) +
                    ", " + std::to_string(got.a) + ")");
        }
    }

    tree->get_root()->remove_child(viewport);
    viewport->queue_free();
    material.unref();
    shader.unref();
    gpu.unref();
#endif
}

// Prewarm-side counterpart of the loader row-range check: a chunked BC7 payload
// fans out to one row-range request per chunk through walk_gpu_upload_units. If
// that walker keeps its bands in 4x4 block rows, the destination box covers a
// quarter of the mip's texel rows and the readback mismatches even though every
// request completes.
GDEX_TEST_T(gpu_prewarm, chunked_bc7_fill_vram_texture, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("no RenderingDevice for the readback check");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    constexpr int kChunkedWidth = 256;
    constexpr int kChunkedHeight = 256;
    const char *path = "user://gdextest_gpu_prewarm_bc7_chunked.dstex";
    ctx.add_teardown([ds, path]() {
        ds->shutdown_ds();
        remove_abs(path);
        godot::DSPreloader::shutdown();
    });

    godot::PackedByteArray expected;
    if (!write_chunked_bc7_dstex(path, kChunkedWidth, kChunkedHeight, 16, expected)) {
        GDEX_ABORT_TEST("chunked BC7 .dstex staging failed");
    }
    // Fixture guard: without a real chunk table the prewarm emits one whole-mip
    // request and never exercises the row-range path.
    {
        godot::Ref<godot::DSTex> probe;
        probe.instantiate();
        const godot::Dictionary header = probe->read_header(godot::String(path));
        GDEX_ASSERT_TRUE(!header.is_empty());
        GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
        const godot::PackedInt32Array counts = (godot::PackedInt32Array)header["mip_chunk_counts"];
        GDEX_ASSERT_EQ(static_cast<int64_t>(counts.size()), static_cast<int64_t>(1));
        GDEX_EXPECT_EQ(static_cast<int64_t>(counts[0]), static_cast<int64_t>(4));
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(path));
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("chunked BC7 prewarm tag did not settle (done=") +
                std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
    }
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::DSPreloader::get_unbuilt_prewarm_count(tag)),
            static_cast<int64_t>(0));

    godot::Ref<godot::Texture2D> tex = cache->get_cached(godot::String(path),
            godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(tex.is_valid());
    godot::Ref<godot::Texture2DRD> gpu = tex;
    GDEX_ASSERT_TRUE(gpu.is_valid());
    const godot::RID texture_rid = gpu->get_texture_rd_rid();
    GDEX_ASSERT_TRUE(texture_rid.is_valid());

    const godot::PackedByteArray readback = rd->texture_get_data(texture_rid, 0);
    std::string detail;
    if (!readback_matches_natural(readback, expected, godot::Image::FORMAT_BPTC_RGBA,
                kChunkedWidth, kChunkedHeight, 1, detail)) {
        GDEX_FAIL("chunked BC7 GPU readback mismatch (readback=" +
                std::to_string(readback.size()) + "): " + detail);
    }
}

GDEX_TEST_T(gpu_prewarm, graceful_memory_fallback, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *dstex_path = "user://gdextest_gpu_prewarm_mem.dstex";
    const char *dspkg_path = "user://gdextest_gpu_prewarm_mem.dspkg";
    const char *virtual_path = "res://gdextest_gpu_prewarm_mem.png";
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
    }
    ctx.add_teardown([ds, ps]() {
        if (ps) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        // Shutdown first (see dma test): release backend file handles
        // before deleting the archive they may hold open.
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_gpu_prewarm_mem.dstex");
        remove_abs("user://gdextest_gpu_prewarm_mem.dspkg");
        godot::DSPreloader::shutdown();
    });
    if (!stage_gpu_dspkg(dstex_path, dspkg_path, virtual_path, "res://gdextest_gpu_prewarm_ctl.png")) {
        GDEX_ABORT_TEST("textures.dspkg staging failed");
    }

    // Staging proof (no backend involved): the virtual path resolves with
    // v2 GPU metadata. If this fails, the fixture (not the prewarm path)
    // is broken.
    {
        godot::Ref<godot::DSPkg> probe;
        probe.instantiate();
        GDEX_ASSERT_TRUE(probe.is_valid());
        GDEX_ASSERT_EQ((int64_t)probe->open(godot::String("res://textures.dspkg")), (int64_t)godot::OK);
        GDEX_EXPECT_TRUE(probe->has_texture(godot::String(virtual_path)));
        godot::Dictionary info = probe->get_entry_info(godot::String(virtual_path));
        GDEX_EXPECT_TRUE((bool)info.get("has_gpu_metadata", false));
        GDEX_EXPECT_EQ((int64_t)info.get("mip_count", 0), (int64_t)kGpuMipCount);
    }

    // Loader cross-check (loud errors): the same virtual asset through the
    // sync CPU path. Pass => asset + backend read/decompress are fine and
    // the fault is in the prewarm completion path; fail => asset/backend.
    {
        godot::Ref<godot::DSResourceFormatLoader> loader;
        loader.instantiate();
        GDEX_ASSERT_TRUE(loader.is_valid());
        godot::Variant lres = loader->_load(godot::String(virtual_path), godot::String(""),
                false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
        godot::Ref<godot::Texture2D> ltex(lres);
        GDEX_EXPECT_TRUE(ltex.is_valid());
    }

    // Old-path control: the pre-existing prewarm_async() on the second
    // archive entry. Hit => shared poll/store works and the fault is in
    // the new prewarm_gpu_async split; miss => shared/backend issue.
    const char *control_path = "res://gdextest_gpu_prewarm_ctl.png";
    godot::PackedStringArray ctl_paths;
    ctl_paths.push_back(godot::String(control_path));
    const uint64_t ctl_tag = cache->prewarm_async(ctl_paths);
    GDEX_ASSERT_TRUE(ctl_tag != 0);
    const uint64_t ctl_deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    GDEX_ASSERT_TRUE(drive_prewarm_to_settled(ds, cache, ctl_tag, ctl_deadline));
    godot::Ref<godot::Texture2D> ctl_tex =
            cache->get_cached(godot::String(control_path), godot::DSTextureCache::CACHE_MODE_REUSE);
    // Post-drive state split: unbuilt>0 => poll never consumed the entry;
    // unbuilt==0 + miss => entry consumed but store/get lost it.
    {
        godot::Vector2i progress = ds->get_prewarm_progress(ctl_tag);
        GDEX_EXPECT_EQ((int64_t)progress.y, (int64_t)2);
        GDEX_EXPECT_EQ((int64_t)progress.x, (int64_t)2);
        GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(ctl_tag), 0);
    }
    GDEX_EXPECT_TRUE(ctl_tex.is_valid());

    // Backend probe (no preloader involved): one v2 mip request straight
    // at the staged archive, pumped like stream_maintenance. Proves the
    // fallback backend can read + GDeflate-decompress archive spans, and
    // surfaces the backend error_message when it cannot.
    {
        godot::Ref<godot::DSPkg> probe;
        probe.instantiate();
        GDEX_ASSERT_TRUE(probe.is_valid());
        GDEX_ASSERT_EQ((int64_t)probe->open(godot::String("res://textures.dspkg")), (int64_t)godot::OK);
        godot::Dictionary info = probe->get_entry_info(godot::String(virtual_path));
        godot::PackedInt64Array offs = info.get("mip_offsets", godot::PackedInt64Array());
        godot::PackedInt32Array sizes = info.get("mip_sizes", godot::PackedInt32Array());
        godot::PackedInt32Array uncomps = info.get("mip_uncompressed_sizes", godot::PackedInt32Array());
        GDEX_ASSERT_TRUE(offs.size() > 0 && sizes.size() > 0 && uncomps.size() > 0);
        godot::String archive = info.get("archive_path", godot::String("res://textures.dspkg"));
        godot::Ref<godot::DSRequest> req;
        req.instantiate();
        req->set_file_path(archive);
        req->set_offset((uint64_t)offs[0]);
        req->set_size((uint32_t)sizes[0]);
        req->set_uncompressed_size((uint32_t)uncomps[0]);
        // The archive entry's codec comes from the container: a texture whose
        // compression lost to the raw footprint is stored as NONE.
        const int entry_compression_format = info.has("compression_format") ?
                (int)info["compression_format"] : static_cast<int>(godot::DSCompressionFormat::GDEFLATE);
        req->set_compression_format(entry_compression_format == static_cast<int>(godot::DSCompressionFormat::GDEFLATE) ?
                godot::DSRequest::COMPRESSION_GDEFLATE : godot::DSRequest::COMPRESSION_NONE);
        req->get_destination_buffer_ref().resize(uncomps[0]);
        GDEX_ASSERT_TRUE(ds->enqueue_request(req, true));
        GDEX_ASSERT_EQ((int64_t)ds->flush_stream_async(), (int64_t)godot::OK);
        bool terminal = false;
        for (int i = 0; i < 100; ++i) {
            ds->flush_stream_async();
            ds->wait_for_completion(500);
            godot::OS::get_singleton()->delay_msec(50);
            ds->flush_stream_async();
            const int64_t st = static_cast<int64_t>(req->get_status());
            if (st == static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED) ||
                    st == static_cast<int64_t>(godot::DSRequest::STATUS_FAILED)) {
                terminal = true;
                break;
            }
        }
        GDEX_ASSERT_TRUE(terminal);
        if (static_cast<int64_t>(req->get_status()) != static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED)) {
            GDEX_FAIL(std::string("archive mip request failed: ") +
                    ::gdextest::to_std_string(req->get_error_message()));
        }
        GDEX_EXPECT_GT(req->get_destination_buffer().size(), 0);
    }

    // prefer_gpu=false forces the memory path on any driver (including
    // headless CI): identical contract, ImageTexture result.
    godot::PackedStringArray paths;
    paths.push_back(godot::String(virtual_path));
    const uint64_t tag = cache->prewarm_gpu_async(paths, 16, false);
    GDEX_ASSERT_TRUE(tag != 0);
    {
        godot::Vector2i initial_prog = ds->get_prewarm_progress(tag);
        GDEX_EXPECT_GT((int64_t)initial_prog.y, (int64_t)0);
    }
    // Resolve proof: the payload must be tracked (not skipped as
    // unresolvable) before driving completion.
    GDEX_EXPECT_GT(godot::DSPreloader::get_unbuilt_prewarm_count(tag), 0);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    if (!drive_prewarm_to_settled(ds, cache, tag, deadline)) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("memory-fallback prewarm tag did not settle (done=") +
                std::to_string(progress.x) + ", total=" + std::to_string(progress.y) +
                ", unbuilt=" + std::to_string(godot::DSPreloader::get_unbuilt_prewarm_count(tag)) + ").");
    }

    godot::Ref<godot::Texture2D> tex =
            cache->get_cached(godot::String(virtual_path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(tex.is_valid());
    GDEX_EXPECT_EQ(tex->get_width(), kGpuTexWidth);
    GDEX_EXPECT_EQ(tex->get_height(), kGpuTexHeight);
    godot::Ref<godot::ImageTexture> img_tex = tex;
    GDEX_ASSERT_TRUE(img_tex.is_valid());
    godot::Ref<godot::Image> img = img_tex->get_image();
    GDEX_ASSERT_TRUE(img.is_valid());
    // Partial chain (2 of 7) arrives as base-only without mipmaps (#0039).
    GDEX_EXPECT_FALSE(img->has_mipmaps());
    GDEX_EXPECT_EQ(img->get_data().size(), kGpuBaseSize);
}

GDEX_TEST_T(gpu_prewarm, shutdown_while_prewarm_in_flight_drains_safely, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *dstex_path = "user://gdextest_gpu_prewarm_drain.dstex";
    const char *dspkg_path = "user://gdextest_gpu_prewarm_drain.dspkg";
    const char *virtual_path = "res://gdextest_gpu_prewarm_drain.png";
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
        ps->set_setting("dsgd_extension/shutdown_drain_timeout_ms", 5000);
    }
    ctx.add_teardown([ds, ps]() {
        if (ps) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_gpu_prewarm_drain.dstex");
        remove_abs("user://gdextest_gpu_prewarm_drain.dspkg");
        godot::DSPreloader::shutdown();
    });
    if (!stage_gpu_dspkg(dstex_path, dspkg_path, virtual_path, "res://gdextest_gpu_prewarm_drain_ctl.png")) {
        GDEX_ABORT_TEST("textures.dspkg staging failed");
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(virtual_path));
    const uint64_t tag = cache->prewarm_gpu_async(paths, 16, false);
    GDEX_ASSERT_TRUE(tag != 0);

    // Immediately trigger shutdown while prewarm batch is in flight / queued.
    // Must drain queue safely without access violation, deadlock, or crash.
    ds->shutdown_ds();
    GDEX_EXPECT_FALSE(ds->is_initialized());
}

GDEX_TEST_T(gpu_prewarm, cancellation_while_gpu_in_flight_retires_safely, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *dstex_path = "user://gdextest_gpu_cancel_drain.dstex";
    const char *dspkg_path = "user://gdextest_gpu_cancel_drain.dspkg";
    const char *virtual_path = "res://gdextest_gpu_cancel_drain.png";
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
    }
    ctx.add_teardown([ds, ps]() {
        if (ps) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_gpu_cancel_drain.dstex");
        remove_abs("user://gdextest_gpu_cancel_drain.dspkg");
        godot::DSPreloader::shutdown();
    });
    if (!stage_gpu_dspkg(dstex_path, dspkg_path, virtual_path, "res://gdextest_gpu_cancel_drain_ctl.png")) {
        GDEX_ABORT_TEST("textures.dspkg staging failed");
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(virtual_path));
    const uint64_t tag = cache->prewarm_gpu_async(paths, 16, true);
    GDEX_ASSERT_TRUE(tag != 0);

    // Immediately cancel the in-flight GPU prewarm
    ds->cancel_prewarm(tag);

    // Drive frames to pump completion and orphan collection. The context pump is
    // part of it: a cancelled GPU prewarm keeps its parent request in flight until
    // the batch fence retires, so the per-tag report is finalized by the next
    // collect_completed_results() (DSRuntime does this every frame) rather than by
    // cancel_prewarm() alone.
    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 10000;
    while (godot::Time::get_singleton()->get_ticks_msec() < deadline) {
        ds->collect_completed_results();
        cache->poll_completed(tag, 16, 4000);
        if (ds->is_prewarm_complete(tag) && godot::DSPreloader::get_unbuilt_prewarm_count(tag) == 0) {
            break;
        }
        godot::OS::get_singleton()->delay_usec(2000);
    }

    // Must have settled without leaking pending entries or hanging
    GDEX_EXPECT_TRUE(ds->is_prewarm_complete(tag));
    GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(tag), 0);
}

GDEX_TEST_T(gpu_prewarm, cancel_in_flight_keeps_parent_and_rid_owned, TAG_INTEGRATION | TAG_SLOW) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
    (void)ctx;
    GDEX_SKIP("The prewarm tracking seam is compiled out of release builds.");
#else
    // Cancelling an in-flight GPU prewarm must not let the
    // destination RID be freed while DirectStorage is still writing into it.
    // The preloader decides that from the PARENT request's is_gpu_in_flight(), so
    // the parent flag and the chunked-state lifetime are the things under test.
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
    if (rd == nullptr) {
        GDEX_SKIP("RenderingDevice unavailable (run windowed with --rendering-driver d3d12)");
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *dstex_path = "user://gdextest_crit01_cancel_inflight.dstex";
    const char *dspkg_path = "user://gdextest_crit01_cancel_inflight.dspkg";
    const char *virtual_path = "res://gdextest_crit01_cancel_inflight.png";
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
    }
    ctx.add_teardown([ds, ps]() {
        if (ps) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_crit01_cancel_inflight.dstex");
        remove_abs("user://gdextest_crit01_cancel_inflight.dspkg");
        godot::DSPreloader::shutdown();
    });
    if (!stage_large_gpu_dspkg(dstex_path, dspkg_path, virtual_path, "res://gdextest_crit01_cancel_ctl.png")) {
        GDEX_ABORT_TEST("textures.dspkg staging failed");
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(virtual_path));
    const uint64_t tag = cache->prewarm_gpu_async(paths, 16, true);
    GDEX_ASSERT_TRUE(tag != 0);

    // Drive until the tracked entry exists and its parent request is live.
    godot::RID rid;
    godot::Ref<godot::DSRequest> parent;
    const uint64_t observe_deadline = godot::Time::get_singleton()->get_ticks_msec() + 15000;
    while (godot::Time::get_singleton()->get_ticks_msec() < observe_deadline) {
        godot::DSPreloader::pump_gpu_prewarm();
        ds->flush_stream_async();
        rid = godot::DSPreloader::_get_gpu_prewarm_rid_for_testing(tag);
        parent = godot::DSPreloader::_get_gpu_prewarm_request_for_testing(tag);
        if (rid.is_valid() && parent.is_valid()) {
            break;
        }
        ds->wait_for_completion(50);
        godot::OS::get_singleton()->delay_usec(2000);
    }
    GDEX_ASSERT_TRUE(rid.is_valid());
    GDEX_ASSERT_TRUE(parent.is_valid());

    // 1) A GPU-texture chunked parent must report the hardware window. Before the
    //    fix the parent was never marked, so the preloader believed a cancel had
    //    already retired a batch that was still writing.
    GDEX_ASSERT_TRUE(parent->is_gpu_in_flight());

    // 2) Cancellation cannot make it look terminal while the fence is unsignaled.
    ds->cancel_prewarm(tag);
    GDEX_EXPECT_TRUE(parent->is_gpu_in_flight());
    GDEX_EXPECT_FALSE(godot::DSPreloader::is_terminal(parent));

    // 3) ... which is what keeps the tracked entry alive. A pre-fix build consumes
    //    it here (get_unbuilt_prewarm_count drops to 0) and hands the destination
    //    RID to the orphan free path.
    cache->poll_completed(tag, 16, 4000);
    GDEX_EXPECT_TRUE(godot::DSPreloader::get_unbuilt_prewarm_count(tag) > 0);

    // The RID may only disappear once the hardware is done with it.
    GDEX_EXPECT_TRUE(rd->texture_is_valid(rid) || !ds->is_resource_in_flight(rid));

    // 4) Retirement must still finish: no permanently stuck in-flight flag.
    const uint64_t retire_deadline = godot::Time::get_singleton()->get_ticks_msec() + 15000;
    while (godot::Time::get_singleton()->get_ticks_msec() < retire_deadline) {
        cache->poll_completed(tag, 16, 4000);
        godot::DSPreloader::pump_gpu_prewarm();
        ds->collect_completed_results();
        if (!ds->is_resource_in_flight(rid) && !parent->is_gpu_in_flight()) {
            break;
        }
        ds->wait_for_completion(20);
        godot::OS::get_singleton()->delay_usec(2000);
    }
    GDEX_EXPECT_FALSE(parent->is_gpu_in_flight());
    GDEX_EXPECT_TRUE(godot::DSPreloader::is_terminal(parent));

    // Deliberate leak guard: never free under live DMA, but do not leave the RID
    // behind either.
    if (rd->texture_is_valid(rid)) {
        if (ds->is_resource_in_flight(rid)) {
            GDEX_FAIL("destination RID stayed in flight past the retirement deadline");
        } else {
            rd->free_rid(rid);
        }
    }
#endif
}

namespace {

// Render-thread loader probe for the NPOT storage-size contract. Kept in the
// test file only; not part of the shipped extension.
struct RenderLoadProbe {
    std::mutex mutex;
    godot::Ref<godot::Texture2D> texture;
    std::atomic<bool> done{ false };
};

std::atomic<RenderLoadProbe *> g_render_load_probe{ nullptr };
std::atomic<const char *> g_render_load_path{ nullptr };

void render_load_probe_body() {
    RenderLoadProbe *probe = g_render_load_probe.load();
    if (probe == nullptr) {
        return;
    }
    const char *path = g_render_load_path.load();
    godot::Ref<godot::DSResourceFormatLoader> loader;
    loader.instantiate();
    godot::Variant result;
    if (loader.is_valid() && path != nullptr) {
        result = loader->_load(godot::String(path), godot::String(""), false,
                godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
    }
    {
        std::lock_guard<std::mutex> lock(probe->mutex);
        probe->texture = godot::Ref<godot::Texture2D>(result);
    }
    probe->done.store(true);
}

bool run_render_load(const char *p_path, godot::Ref<godot::Texture2D> &r_out, int p_timeout_ms) {
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    godot::OS *os = godot::OS::get_singleton();
    godot::Time *time = godot::Time::get_singleton();
    if (rs == nullptr || os == nullptr || time == nullptr) {
        return false;
    }
    RenderLoadProbe *probe = new RenderLoadProbe();
    g_render_load_path.store(p_path);
    g_render_load_probe.store(probe);
    rs->call_on_render_thread(callable_mp_static(render_load_probe_body));
    const uint64_t deadline = time->get_ticks_msec() + static_cast<uint64_t>(p_timeout_ms);
    while (!probe->done.load() && time->get_ticks_msec() < deadline) {
        os->delay_msec(5);
    }
    if (!probe->done.load()) {
        // The render callback may still be inside _load; leak the probe rather
        // than free memory it can still write through.
        g_render_load_probe.store(nullptr);
        godot::UtilityFunctions::push_warning(
                "gpu_prewarm diagnostic: render-thread load timed out for ", godot::String(p_path));
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(probe->mutex);
        r_out = probe->texture;
    }
    g_render_load_probe.store(nullptr);
    delete probe;
    return true;
}

bool write_loose_npot_fixture(const char *p_path, int p_width, int p_height,
        int p_logical_width, int p_logical_height) {
    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    if (dstex.is_null()) {
        return false;
    }
    godot::PackedByteArray raw;
    raw.resize(static_cast<int64_t>(p_width) * static_cast<int64_t>(p_height) * 4);
    memset(raw.ptrw(), 0x5A, static_cast<size_t>(raw.size()));
    return dstex->write_to_file(godot::String(p_path), raw, p_width, p_height,
                   godot::Image::FORMAT_RGBA8, 1, 1, true, false, p_logical_width, p_logical_height) == godot::OK;
}

} // namespace

GDEX_TEST_T(gpu_prewarm, npot_prewarm_reports_storage_dims, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (godot::DSContext *pre = godot::DSContext::get_singleton()) {
        pre->shutdown_ds();
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();

    const char *npot_dstex = "user://gdextest_gpu_npot.dstex";
    const char *control_dstex = "user://gdextest_gpu_npot_control.dstex";
    const char *dspkg_path = "user://gdextest_gpu_npot.dspkg";
    const char *npot_virtual = "res://gdextest_gpu_npot.png";
    const char *control_virtual = "res://gdextest_gpu_npot_control.png";

    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
    }
    ctx.add_teardown([ds, ps]() {
        if (ps) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_gpu_npot.dstex");
        remove_abs("user://gdextest_gpu_npot_control.dstex");
        remove_abs("user://gdextest_gpu_npot.dspkg");
        godot::DSPreloader::shutdown();
    });

    if (!stage_npot_dspkg(npot_dstex, control_dstex, dspkg_path, npot_virtual, control_virtual)) {
        GDEX_ABORT_TEST("NPOT textures.dspkg staging failed");
    }

    {
        godot::Ref<godot::DSPkg> probe;
        probe.instantiate();
        GDEX_ASSERT_TRUE(probe.is_valid());
        GDEX_ASSERT_EQ((int64_t)probe->open(godot::String("res://textures.dspkg")), (int64_t)godot::OK);
        godot::Dictionary info = probe->get_entry_info(godot::String(npot_virtual));
        GDEX_ASSERT_FALSE(info.is_empty());
        GDEX_EXPECT_EQ((int64_t)info["format_version"], (int64_t)5);
        GDEX_EXPECT_EQ((int64_t)info["width"], (int64_t)100);
        GDEX_EXPECT_EQ((int64_t)info["height"], (int64_t)52);
        GDEX_EXPECT_EQ((int64_t)info["logical_width"], (int64_t)100);
        GDEX_EXPECT_EQ((int64_t)info["logical_height"], (int64_t)50);
        GDEX_EXPECT_TRUE((bool)info.get("has_gpu_metadata", false));
    }

    godot::PackedStringArray paths;
    paths.push_back(godot::String(npot_virtual));
    paths.push_back(godot::String(control_virtual));
    uint64_t tag = 0;
    try {
        tag = cache->prewarm_gpu_async(paths, 16, true);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("prewarm_gpu_async threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("prewarm_gpu_async threw an unknown exception.");
    }
    GDEX_ASSERT_TRUE(tag != 0);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    GDEX_ASSERT_TRUE(drive_prewarm_to_settled(ds, cache, tag, deadline));

    godot::Ref<godot::Texture2D> control_tex = cache->get_cached(godot::String(control_virtual), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(control_tex.is_valid());
    godot::Ref<godot::Texture2DRD> control_rd = control_tex;
    GDEX_EXPECT_TRUE(control_rd.is_valid());

    godot::Ref<godot::Texture2D> npot_tex = cache->get_cached(godot::String(npot_virtual), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(npot_tex.is_valid());
    godot::UtilityFunctions::print("DIAG npot_prewarm type=", npot_tex->get_class(),
            " size=", npot_tex->get_width(), "x", npot_tex->get_height());
    // Documented GPU behaviour: the wrap is a Texture2DRD at the padded storage
    // size because Texture2DRD has no size setter. compatibility/as_image_texture
    // is the supported CPU-path escape for logical dimensions.
    godot::Ref<godot::Texture2DRD> npot_rd = npot_tex;
    GDEX_EXPECT_TRUE(npot_rd.is_valid());
    GDEX_EXPECT_EQ((int64_t)npot_tex->get_width(), (int64_t)100);
    GDEX_EXPECT_EQ((int64_t)npot_tex->get_height(), (int64_t)52);
}

GDEX_TEST_T(gpu_prewarm, npot_loader_render_thread_reports_storage_dims, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext")) {
        GDEX_SKIP("DSContext class unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (godot::DSContext *pre = godot::DSContext::get_singleton()) {
        pre->shutdown_ds();
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }

    const char *control_path = "user://gdextest_npot_loader_control.dstex";
    const char *npot_path = "user://gdextest_npot_loader_v3.dstex";
    ctx.add_teardown([ds]() {
        ds->shutdown_ds();
        remove_abs("user://gdextest_npot_loader_control.dstex");
        remove_abs("user://gdextest_npot_loader_v3.dstex");
    });

    if (!write_loose_npot_fixture(control_path, 64, 64, 0, 0)) {
        GDEX_ABORT_TEST("v2 control fixture write failed");
    }
    if (!write_loose_npot_fixture(npot_path, 100, 52, 100, 50)) {
        GDEX_ABORT_TEST("v3 NPOT fixture write failed");
    }

    godot::Ref<godot::Texture2D> control_tex;
    GDEX_ASSERT_TRUE(run_render_load(control_path, control_tex, 10000));
    godot::UtilityFunctions::print("DIAG npot_loader_control type=", control_tex->get_class(),
            " size=", control_tex->get_width(), "x", control_tex->get_height());
    godot::Ref<godot::Texture2DRD> control_rd = control_tex;
    GDEX_EXPECT_TRUE(control_rd.is_valid());

    godot::Ref<godot::Texture2D> npot_tex;
    GDEX_ASSERT_TRUE(run_render_load(npot_path, npot_tex, 10000));
    godot::UtilityFunctions::print("DIAG npot_loader type=", npot_tex->get_class(),
            " size=", npot_tex->get_width(), "x", npot_tex->get_height());
    // Same documented behaviour through the render-thread loader path.
    godot::Ref<godot::Texture2DRD> npot_rd = npot_tex;
    GDEX_EXPECT_TRUE(npot_rd.is_valid());
    GDEX_EXPECT_EQ((int64_t)npot_tex->get_width(), (int64_t)100);
    GDEX_EXPECT_EQ((int64_t)npot_tex->get_height(), (int64_t)52);
}

GDEX_TEST_T(gpu_prewarm, chunked_bcn_full_mip_chain_tail_mips_succeed, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext or DSTextureCache class unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (godot::DSContext *pre = godot::DSContext::get_singleton()) {
        pre->shutdown_ds();
    }
    godot::DSPreloader::shutdown();
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (!godot::DSPreloader::is_gpu_prewarm_available()) {
        GDEX_SKIP("GPU prewarm unavailable (no live D3D12 RenderingDevice)");
    }

    godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
    GDEX_ASSERT_TRUE(cache != nullptr);
    cache->set_enabled(true);

    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps) {
        // Record the prior value: this setting is process-wide and another suite may
        // already have forced it, so a hard reset to false would silently change
        // that suite's environment (gdextest ProjectSettings rule).
        const bool had_force = ps->has_setting("dsgd_extension/force_archive_resolution");
        const godot::Variant prev_force = had_force
                ? ps->get_setting("dsgd_extension/force_archive_resolution")
                : godot::Variant();
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
        ctx.add_teardown([ps, had_force, prev_force]() {
            if (had_force) {
                ps->set_setting("dsgd_extension/force_archive_resolution", prev_force);
            } else {
                ps->clear("dsgd_extension/force_archive_resolution");
            }
        });
    }

    const char *dstex_path = "user://gdextest_chunked_bc5_tail.dstex";
    const char *dspkg_path = "user://gdextest_chunked_bc5_tail.dspkg";
    const char *virtual_path = "res://gdextest_chunked_bc5_tail.png";

    ctx.add_teardown([ps, ds, cache, dstex_path, dspkg_path]() {
        cache->clear();
        memdelete(cache);
        godot::DSPreloader::shutdown();
        ds->shutdown_ds();
        remove_abs(dstex_path);
        remove_abs(dspkg_path);
        remove_abs("res://textures.dspkg");
    });

    // 256x256 BC5 (FORMAT_RGTC_RG) with 9 mips down to 1x1 (mip 7 = 2x2, mip 8 = 1x1).
    constexpr int kWidth = 256;
    constexpr int kHeight = 256;
    constexpr int kMips = 9;
    godot::PackedByteArray raw;
    int64_t total_raw_bytes = 0;
    for (int m = 0; m < kMips; ++m) {
        const int mw = std::max(1, kWidth >> m);
        const int mh = std::max(1, kHeight >> m);
        const int blocks_w = std::max(1, (mw + 3) / 4);
        const int blocks_h = std::max(1, (mh + 3) / 4);
        total_raw_bytes += static_cast<int64_t>(blocks_w) * blocks_h * 16;
    }
    raw.resize(total_raw_bytes);
    uint8_t *wptr = raw.ptrw();
    for (int64_t i = 0; i < total_raw_bytes; ++i) {
        // 16-byte runs. Measured for this shape: 8540 compressed bytes against a
        // 90368-byte footprint, so the container is unambiguously GDeflate. The
        // pseudo-random bytes this used to write land at 89608, close enough to the
        // NONE fallback threshold that a writer tweak could quietly turn the case
        // into a raw-copy test (#0264).
        wptr[i] = static_cast<uint8_t>(((i / 16) & 1) ? 0xFF : 0x00);
    }

    godot::Ref<godot::DSTex> dstex;
    dstex.instantiate();
    GDEX_ASSERT_TRUE(dstex.is_valid());
    // chunk_size_kb = 16 splits mip 0 (65536 bytes) into multiple chunks while
    // leaving tail mips (including 2x2 and 1x1) as single-chunk mips.
    GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
            godot::String(dstex_path), raw, kWidth, kHeight,
            godot::Image::FORMAT_RGTC_RG, kMips, 1, false, false, 0, 0, 0, 16)),
            static_cast<int64_t>(godot::OK));

    godot::Dictionary hdr = dstex->read_header(godot::String(dstex_path));
    GDEX_ASSERT_TRUE((bool)hdr.get("chunked", false));
    // The container must really hold GDeflate: an incompressible fixture is stored
    // verbatim as NONE, which exercises only the raw-copy branch of the routing
    // this case exists to protect (#0264).
    const int64_t container_codec = static_cast<int64_t>(static_cast<int>(hdr.get("compression_format", -1)));
    GDEX_EXPECT_EQ(container_codec, static_cast<int64_t>(static_cast<int>(godot::DSCompressionFormat::GDEFLATE)));
    GDEX_EXPECT_TRUE(static_cast<int64_t>(hdr.get("compressed_size", 0)) <
            static_cast<int64_t>(hdr.get("original_size", 0)));

    godot::Ref<godot::DSPkg> builder;
    builder.instantiate();
    GDEX_ASSERT_TRUE(builder.is_valid());
    GDEX_ASSERT_EQ(static_cast<int64_t>(builder->create(godot::String(dspkg_path))), static_cast<int64_t>(godot::OK));
    GDEX_ASSERT_EQ(static_cast<int64_t>(builder->add_texture(godot::String(virtual_path), godot::String(dstex_path))), static_cast<int64_t>(godot::OK));
    GDEX_ASSERT_EQ(static_cast<int64_t>(builder->finalize()), static_cast<int64_t>(godot::OK));

    godot::DirAccess::remove_absolute(godot::String("res://textures.dspkg"));
    GDEX_ASSERT_EQ(static_cast<int64_t>(godot::DirAccess::copy_absolute(
            godot::String(dspkg_path), godot::String("res://textures.dspkg"))),
            static_cast<int64_t>(godot::OK));

    // 1) Exported archive prewarm path (DSPreloader::prewarm_gpu_async).
    godot::PackedStringArray paths;
    paths.push_back(godot::String(virtual_path));
    const uint64_t tag = cache->prewarm_gpu_async(paths, 16, true);
    GDEX_ASSERT_TRUE(tag != 0);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    GDEX_ASSERT_TRUE(drive_prewarm_to_settled(ds, cache, tag, deadline));

    godot::Ref<godot::Texture2D> prewarm_tex = cache->get_cached(godot::String(virtual_path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_ASSERT_TRUE(prewarm_tex.is_valid());
    godot::Ref<godot::Texture2DRD> prewarm_rd = prewarm_tex;
    GDEX_EXPECT_TRUE(prewarm_rd.is_valid());
    GDEX_EXPECT_EQ(static_cast<int64_t>(prewarm_tex->get_width()), static_cast<int64_t>(kWidth));
    GDEX_EXPECT_EQ(static_cast<int64_t>(prewarm_tex->get_height()), static_cast<int64_t>(kHeight));

    // 2) Loose .dstex loader path (DSResourceFormatLoader::_load_texture_payload).
    cache->clear();
    godot::Ref<godot::Texture2D> loader_tex;
    GDEX_ASSERT_TRUE(run_render_load(dstex_path, loader_tex, 10000));
    godot::Ref<godot::Texture2DRD> loader_rd = loader_tex;
    GDEX_EXPECT_TRUE(loader_rd.is_valid());
}

GDEX_TEST_T(gpu_prewarm, live_gpu_toggle_drains_unposted_chunks, TAG_INTEGRATION | TAG_SLOW) {
    if (!godot::ClassDB::class_exists("DSContext") || !godot::ClassDB::class_exists("DSTextureCache")) {
        GDEX_SKIP("DSContext/DSTextureCache classes unavailable");
    }
    if (!has_live_d3d12_rendering_device()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    if (godot::DSContext *pre = godot::DSContext::get_singleton()) {
        pre->shutdown_ds();
    }
    godot::DSContext *ds = require_singleton_context(ctx);
    if (!ds->initialize_ds() || !ds->is_initialized()) {
        GDEX_SKIP("DSContext backend unavailable (initialize_ds failed)");
    }
    if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
        GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver)");
    }
    godot::DSTextureCache *cache = new_test_cache(ctx);
    godot::DSPreloader::shutdown();
    const bool original_gpu_toggle = ds->get_disable_gpu_decompression();

    const char *dstex_path = "user://gdextest_gpu_live_toggle.dstex";
    const char *dspkg_path = "user://gdextest_gpu_live_toggle.dspkg";
    const char *virtual_path = "res://gdextest_gpu_live_toggle.png";
    const char *control_path = "res://gdextest_gpu_live_toggle_ctl.png";
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    if (ps != nullptr) {
        ps->set_setting("dsgd_extension/force_archive_resolution", true);
    }
    cache->set_background_pacing(true);
    ds->set_stream_background_pacing(true);
    ctx.add_teardown([ds, cache, ps, original_gpu_toggle]() {
        if (ps != nullptr) {
            ps->set_setting("dsgd_extension/force_archive_resolution", false);
        }
        cache->set_background_pacing(false);
        ds->set_stream_background_pacing(false);
        // This test toggles GPU decompression off mid-prewarm. Restore it and
        // clear the latch so later GPU cases do not inherit a disabled backend.
        ds->set_disable_gpu_decompression(original_gpu_toggle);
        ds->reset_runtime_overrides();
        ds->shutdown_ds();
        remove_abs("res://textures.dspkg");
        remove_abs("user://gdextest_gpu_live_toggle.dstex");
        remove_abs("user://gdextest_gpu_live_toggle.dspkg");
        godot::DSPreloader::shutdown();
    });
    if (!stage_gpu_dspkg(dstex_path, dspkg_path, virtual_path, control_path)) {
        GDEX_ABORT_TEST("textures.dspkg staging failed");
    }

    // Two entries, one chunk each. In background pacing mode a single pump
    // posts at most one chunk, so the second is still queued when we toggle.
    godot::PackedStringArray paths;
    paths.push_back(godot::String(virtual_path));
    paths.push_back(godot::String(control_path));
    const uint64_t tag = cache->prewarm_gpu_async(paths, 1, true);
    GDEX_ASSERT_TRUE(tag != 0);
    cache->pump_gpu_prewarm();

    // Preset change while an unposted chunk is still waiting.
    ds->set_disable_gpu_decompression(true);

    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 20000;
    bool settled = false;
    try {
        settled = drive_prewarm_to_settled(ds, cache, tag, deadline);
    } catch (const std::exception &e) {
        GDEX_FAIL(std::string("drive loop threw: ") + e.what());
    } catch (...) {
        GDEX_FAIL("drive loop threw an unknown exception.");
    }
    if (!settled) {
        godot::Vector2i progress = ds->get_prewarm_progress(tag);
        GDEX_FAIL(std::string("GPU prewarm tag wedged after live toggle (done=") +
                std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
    }
    GDEX_EXPECT_EQ(godot::DSPreloader::get_unbuilt_prewarm_count(tag), 0);
    // The first chunk (virtual_path) was posted before the toggle and may
    // legitimately complete on GPU. The second chunk (control_path) is the one
    // that was still queued when routing was disabled.
    godot::Ref<godot::Texture2D> no_gpu = cache->get_cached(
            godot::String(control_path), godot::DSTextureCache::CACHE_MODE_REUSE);
    GDEX_EXPECT_TRUE(no_gpu.is_null());

    // Subsequent load must take the CPU path and record the reason.
    godot::Ref<godot::DSResourceFormatLoader> loader;
    loader.instantiate();
    GDEX_ASSERT_TRUE(loader.is_valid());
    godot::Dictionary cap_before = ds->get_capability_report();
    godot::Dictionary fb_before = cap_before.get("loader_cpu_fallbacks", godot::Dictionary());
    const int64_t gpu_disabled_before = static_cast<int64_t>(fb_before.get("gpu_disabled", 0));
    godot::Variant result = loader->_load(godot::String(control_path), godot::String(""), false,
            godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
    godot::Ref<godot::Texture2D> cpu_tex(result);
    GDEX_ASSERT_TRUE(cpu_tex.is_valid());
    godot::Dictionary cap_after = ds->get_capability_report();
    godot::Dictionary fb_after = cap_after.get("loader_cpu_fallbacks", godot::Dictionary());
    const int64_t gpu_disabled_after = static_cast<int64_t>(fb_after.get("gpu_disabled", 0));
    GDEX_EXPECT_GT(gpu_disabled_after, gpu_disabled_before);
}


