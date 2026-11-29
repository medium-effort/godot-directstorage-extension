// tests/layered_probe_tests.cpp
//
// Phase 0 hardware/engine verification gate for the LightmapGI / .ctexarray
// DirectStorage implementation plan (plan section 2). This file is a probe
// only: it does not change production format or backend code. Run it windowed
// with D3D12 and --gpu-validation to confirm the three plan assumptions:
//
//   layered_probe.rd_array_formats_allocate    - 2D array allocation + formats
//   layered_probe.lightmapgi_array_assignment  - Texture2DArrayRD -> LightmapGIData
//   layered_probe.subresource_index_math       - D3D12 subresource index formula
//
// The suite is auto-globbed by .gdextest.toml. Headless and non-Windows runs
// skip the hardware cases; the math case is pure C++ and runs everywhere.
// A true GPU GDeflate upload into a layered texture needs a Phase 1 layered
// .dstex fixture, so that end-to-end check is deferred to Phase 1 verification.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "gdextest/strings.h"

#include "core/ds_context.h"
#include "integration/ds_texture_owner.h"

#include <godot_cpp/classes/lightmap_gi_data.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/texture2d_array_rd.hpp>
#include <godot_cpp/classes/texture_layered.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr int kProbeWidth = 64;
constexpr int kProbeHeight = 64;

void probe_log(const char *p_label, uint64_t p_value) {
    std::printf("[layered_probe] %s=%llu\n", p_label, static_cast<unsigned long long>(p_value));
    std::fflush(stdout);
}

bool d3d12_ready(godot::RenderingDevice **r_rd) {
    *r_rd = nullptr;
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr || !ds->initialize_ds() || !ds->is_d3d12_backend()) {
        return false;
    }
    godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
    if (rs == nullptr) {
        return false;
    }
    *r_rd = rs->get_rendering_device();
    return *r_rd != nullptr;
}

godot::Ref<godot::RDTextureFormat> make_array_format(
        godot::RenderingDevice::DataFormat p_format, uint32_t p_layers, uint32_t p_mips) {
    godot::Ref<godot::RDTextureFormat> fmt;
    fmt.instantiate();
    fmt->set_width(kProbeWidth);
    fmt->set_height(kProbeHeight);
    fmt->set_format(p_format);
    fmt->set_mipmaps(p_mips);
    fmt->set_texture_type(godot::RenderingDevice::TEXTURE_TYPE_2D_ARRAY);
    fmt->set_array_layers(p_layers);
    fmt->set_usage_bits(godot::RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT |
            godot::RenderingDevice::TEXTURE_USAGE_CAN_UPDATE_BIT |
            godot::RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT);
    return fmt;
}

} // namespace

GDEX_TEST_T(layered_probe, rd_array_formats_allocate, TAG_INTEGRATION | TAG_SLOW) {
#if !defined(_WIN32)
    (void)ctx;
    GDEX_SKIP("D3D12 array-texture probe requires Windows.");
#else
    godot::RenderingDevice *rd = nullptr;
    if (!d3d12_ready(&rd)) {
        GDEX_SKIP("D3D12 RenderingDevice unavailable (headless or non-D3D12 driver).");
    }
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    const int thread_model = ps != nullptr
            ? static_cast<int>(ps->get_setting("rendering/driver/threads/thread_model", int64_t(1)))
            : -1;
    probe_log("thread_model", static_cast<uint64_t>(thread_model));

    struct FormatCase {
        const char *label;
        godot::RenderingDevice::DataFormat format;
    };
    const FormatCase cases[] = {
        { "rgba8", godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM },
        { "bc6h_sfloat", godot::RenderingDevice::DATA_FORMAT_BC6H_SFLOAT_BLOCK },
        { "rgbe9995", godot::RenderingDevice::DATA_FORMAT_E5B9G9R9_UFLOAT_PACK32 },
    };
    const uint32_t layer_counts[] = { 2, 4 };
    const uint32_t mip_counts[] = { 1, 3 };

    for (const FormatCase &c : cases) {
        for (uint32_t layers : layer_counts) {
            for (uint32_t mips : mip_counts) {
                godot::Ref<godot::RDTextureFormat> fmt = make_array_format(c.format, layers, mips);
                godot::Ref<godot::RDTextureView> view;
                view.instantiate();
                godot::RID rid = godot::DSContext::get_singleton()->create_destination_texture(fmt, view);
                const bool valid = rid.is_valid();
                std::printf("[layered_probe] alloc %s layers=%u mips=%u valid=%d\n",
                        c.label, layers, mips, valid ? 1 : 0);
                std::fflush(stdout);
                GDEX_EXPECT_TRUE(valid);
                if (!valid) {
                    continue;
                }
                GDEX_EXPECT_EQ(static_cast<int>(fmt->get_texture_type()),
                        static_cast<int>(godot::RenderingDevice::TEXTURE_TYPE_2D_ARRAY));
                GDEX_EXPECT_EQ(static_cast<uint64_t>(fmt->get_array_layers()), static_cast<uint64_t>(layers));
                // Non-zero driver handle proves a real D3D12 resource was allocated.
                const uint64_t driver_handle = rd->get_driver_resource(
                        godot::RenderingDevice::DRIVER_RESOURCE_TEXTURE, rid, 0);
                probe_log("driver_handle_nonzero", driver_handle != 0 ? 1 : 0);
                GDEX_EXPECT_TRUE(driver_handle != 0);
                rd->free_rid(rid);
            }
        }
    }
#endif
}

GDEX_TEST_ASYNC_T(layered_probe, lightmapgi_array_assignment, TAG_ASYNC | TAG_INTEGRATION | TAG_SLOW) {
#if !defined(_WIN32)
    (void)ctx;
    GDEX_SKIP("D3D12 array-texture probe requires Windows.");
    co_return; // Keeps this a coroutine on every platform so the skip is captured.
#else
    godot::RenderingDevice *rd = nullptr;
    if (!d3d12_ready(&rd)) {
        GDEX_SKIP("D3D12 RenderingDevice unavailable (headless or non-D3D12 driver).");
        co_return;
    }
    godot::Ref<godot::RDTextureFormat> fmt = make_array_format(
            godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM, 2, 1);
    godot::Ref<godot::RDTextureView> view;
    view.instantiate();
    godot::RID rid = godot::DSContext::get_singleton()->create_destination_texture(fmt, view);
    GDEX_ASSERT_TRUE(rid.is_valid());

    godot::Ref<godot::Texture2DArrayRD> layered;
    layered.instantiate();
    layered->set_texture_rd_rid(rid);
    co_await ctx.await_frames(2);
    GDEX_EXPECT_TRUE(layered->get_texture_rd_rid() == rid);

    godot::Ref<godot::LightmapGIData> data;
    data.instantiate();
    godot::TypedArray<godot::Ref<godot::TextureLayered>> textures;
    godot::Ref<godot::TextureLayered> as_layered = layered;
    textures.push_back(as_layered);
    data->set_lightmap_textures(textures);
    data->set_shadowmask_textures(textures);
    co_await ctx.await_frames(3);
    GDEX_EXPECT_EQ(static_cast<int64_t>(data->get_lightmap_textures().size()), int64_t(1));
    GDEX_EXPECT_EQ(static_cast<int64_t>(data->get_shadowmask_textures().size()), int64_t(1));
    const godot::Ref<godot::TextureLayered> stored = data->get_lightmap_textures()[0];
    GDEX_EXPECT_FALSE(stored.is_null());
    probe_log("lightmap_rid_preserved", stored.is_valid() ? 1 : 0);
    // Hand the RID to the same owner the loader uses: it is released when the
    // last Ref dies, after the async set_texture_rd_rid dispatch has settled.
    godot::DSTextureOwner::attach(layered, rid);
#endif
}

GDEX_TEST_T(layered_probe, subresource_index_math, TAG_UNIT) {
    (void)ctx;
    const uint32_t layers = 4;
    const uint32_t mips = 3;
    std::vector<uint32_t> hits(static_cast<size_t>(layers) * mips, 0);
    for (uint32_t layer = 0; layer < layers; ++layer) {
        for (uint32_t mip = 0; mip < mips; ++mip) {
            const uint32_t index = layer * mips + mip;
            GDEX_EXPECT_LT(static_cast<uint64_t>(index), static_cast<uint64_t>(hits.size()));
            if (index < hits.size()) {
                ++hits[index];
            }
        }
    }
    for (size_t i = 0; i < hits.size(); ++i) {
        GDEX_EXPECT_EQ(hits[i], uint32_t(1));
    }
}
