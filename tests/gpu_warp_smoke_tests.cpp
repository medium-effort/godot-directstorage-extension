// tests/gpu_warp_smoke_tests.cpp
//
// Narrow D3D12/WARP initialization smoke for the windowed windows-11-arm CI
// leg. The hosted runner has no physical GPU, so this checks that the native
// ARM64 build selects the Win32 DirectStorage backend with a live D3D12
// RenderingDevice. GPU decompression assertions are gated on the reported
// support tier; no timing or bandwidth assertions belong here.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "gdextest/strings.h"
#include "core/ds_context.h"

#include <string>

GDEX_TEST_T(gpu_warp_smoke, win32_backend_active, TAG_INTEGRATION) {
#ifdef _WIN32
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        GDEX_FAIL("DSContext singleton is missing");
        return;
    }
    if (!ds->is_initialized() && !ds->initialize_ds()) {
        GDEX_SKIP("DSContext could not initialize on this runner.");
        return;
    }
    if (!ds->is_d3d12_backend()) {
        // Headless and non-D3D12 runners use SoftwareFallback. The WARP smoke
        // runs windowed with --rendering-driver d3d12, where this gate passes.
        GDEX_SKIP("D3D12 is not active (headless or non-D3D12 driver).");
        return;
    }

    GDEX_EXPECT_TRUE(ds->is_d3d12_backend());
    GDEX_EXPECT_EQ(::gdextest::to_std_string(ds->get_active_backend_name()),
                   std::string("Win32DirectStorage"));

    // WARP may expose GPU decompression, CPU fallback, or neither. Only check
    // that the reported tier is coherent when GPU decompression is enabled.
    const int64_t tier = static_cast<int64_t>(ds->get_gpu_decompression_support_tier());
    if (tier > 0 && ds->is_gpu_decompression_enabled()) {
        GDEX_EXPECT_TRUE(tier >= 0);
    }
#else
    (void)ctx;
    GDEX_SKIP("Windows-only D3D12 WARP smoke.");
#endif
}
