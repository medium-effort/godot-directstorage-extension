// DSContext runtime-override latch suite.
//
// Uses dynamic Object::call dispatch through the Engine singleton, so this TU
// does not link ds_context.cpp (same discipline as context_lifecycle_tests.cpp).
// ProjectSettings is process-wide: every key is saved and restored in teardown,
// and the runtime override mask is cleared last.

#include "gdextest/assert.h"
#include "gdextest/engine.h"
#include "gdextest/registry.h"

// C++-only adapter seam for the auto-tune closure case. The seam is never bound.
#include "core/ds_context.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {

const char *kKeys[8] = {
    "dsgd_extension/staging_buffer_size_mb",
    "dsgd_extension/disable_gpu_decompression",
    "dsgd_extension/disable_gpu_decompression_metacommand",
    "dsgd_extension/force_disable_bypass_io",
    "dsgd_extension/force_software_fallback",
    "dsgd_extension/auto_tune_for_integrated_gpu",
    "dsgd_extension/auto_tune_for_low_vram_gpu",
    "dsgd_extension/queue_capacity",
};

const char *kSetters[8] = {
    "set_staging_buffer_size_mb",
    "set_disable_gpu_decompression",
    "set_disable_gpu_decompression_metacommand",
    "set_force_disable_bypass_io",
    "set_force_software_fallback",
    "set_auto_tune_for_integrated_gpu",
    "set_auto_tune_for_low_vram_gpu",
    "set_queue_capacity",
};

const char *kGetters[8] = {
    "get_staging_buffer_size_mb",
    "get_disable_gpu_decompression",
    "get_disable_gpu_decompression_metacommand",
    "get_force_disable_bypass_io",
    "get_force_software_fallback",
    "get_auto_tune_for_integrated_gpu",
    "get_auto_tune_for_low_vram_gpu",
    "get_queue_capacity",
};

struct SavedSetting {
    godot::String key;
    bool had = false;
    godot::Variant value;
};

godot::Object *require_singleton(gdextest::TestContext &ctx, const char *p_name) {
    (void)ctx;
    godot::Engine *engine = godot::Engine::get_singleton();
    godot::Object *obj = nullptr;
    if (engine != nullptr && engine->has_singleton(godot::StringName(p_name))) {
        obj = engine->get_singleton(godot::StringName(p_name));
    }
    if (obj == nullptr) {
        GDEX_SKIP(std::string("Engine singleton '") + p_name +
                  "' absent: [gdextest.consumer_extension] library is unset.");
    }
    return obj;
}

std::vector<SavedSetting> save_settings(godot::ProjectSettings *ps) {
    std::vector<SavedSetting> saved;
    saved.reserve(8);
    for (int i = 0; i < 8; ++i) {
        const godot::String key(kKeys[i]);
        SavedSetting entry;
        entry.key = key;
        entry.had = ps->has_setting(key);
        entry.value = entry.had ? ps->get_setting(key) : godot::Variant();
        saved.push_back(entry);
    }
    return saved;
}

void restore_settings(godot::ProjectSettings *ps, const std::vector<SavedSetting> &saved) {
    for (size_t i = 0; i < saved.size(); ++i) {
        if (saved[i].had) {
            ps->set_setting(saved[i].key, saved[i].value);
        } else {
            ps->clear(saved[i].key);
        }
    }
}

// Both sets force SoftwareFallback so this suite never depends on a D3D12
// device. Staging/queue values stay below every auto-tune cap; the settings
// leg disables auto-tune so its values are never clamped on low-VRAM hosts.
std::vector<godot::Variant> settings_values() {
    return {
        godot::Variant(int64_t(16)),
        godot::Variant(false),
        godot::Variant(false),
        godot::Variant(false),
        godot::Variant(true),
        godot::Variant(false),
        godot::Variant(false),
        godot::Variant(int64_t(384)),
    };
}

std::vector<godot::Variant> runtime_values() {
    return {
        godot::Variant(int64_t(24)),
        godot::Variant(true),
        godot::Variant(true),
        godot::Variant(true),
        godot::Variant(true),
        godot::Variant(true),
        godot::Variant(true),
        godot::Variant(int64_t(256)),
    };
}

void apply_settings(godot::ProjectSettings *ps, const std::vector<godot::Variant> &values) {
    for (int i = 0; i < 8; ++i) {
        ps->set_setting(godot::String(kKeys[i]), values[i]);
    }
}

void apply_runtime(godot::Object *ds, const std::vector<godot::Variant> &values) {
    for (int i = 0; i < 8; ++i) {
        ds->call(godot::StringName(kSetters[i]), values[i]);
    }
}

void expect_values(gdextest::TestContext &ctx, godot::Object *ds, const std::vector<godot::Variant> &values) {
    for (int i = 0; i < 8; ++i) {
        GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName(kGetters[i]))),
                static_cast<int64_t>(values[i]));
    }
}

} // namespace

GDEX_TEST_T(runtime_override, setters_win_over_project_settings_on_reinitialize, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    GDEX_ASSERT_TRUE(ds->has_method(godot::StringName("reset_runtime_overrides")));
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    GDEX_ASSERT_TRUE(ps != nullptr);

    const std::vector<SavedSetting> saved = save_settings(ps);
    const std::vector<godot::Variant> ps_values = settings_values();
    const std::vector<godot::Variant> rt_values = runtime_values();
    ctx.add_teardown([ds, ps, saved]() {
        restore_settings(ps, saved);
        ds->call(godot::StringName("reset_runtime_overrides"));
        ds->call(godot::StringName("shutdown_ds"));
        ds->call(godot::StringName("initialize_ds"));
    });

    // Latch first, then make ProjectSettings disagree, then re-initialize.
    apply_runtime(ds, rt_values);
    ds->call(godot::StringName("shutdown_ds"));
    apply_settings(ps, ps_values);
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    expect_values(ctx, ds, rt_values);
}

GDEX_TEST_T(runtime_override, reset_restores_project_settings_on_reinitialize, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    GDEX_ASSERT_TRUE(ps != nullptr);

    const std::vector<SavedSetting> saved = save_settings(ps);
    const std::vector<godot::Variant> ps_values = settings_values();
    const std::vector<godot::Variant> rt_values = runtime_values();
    ctx.add_teardown([ds, ps, saved]() {
        restore_settings(ps, saved);
        ds->call(godot::StringName("reset_runtime_overrides"));
        ds->call(godot::StringName("shutdown_ds"));
        ds->call(godot::StringName("initialize_ds"));
    });

    apply_runtime(ds, rt_values);
    ds->call(godot::StringName("shutdown_ds"));
    apply_settings(ps, ps_values);
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    expect_values(ctx, ds, rt_values);

    // Clearing the latch changes the source of truth, not the live values.
    ds->call(godot::StringName("reset_runtime_overrides"));
    expect_values(ctx, ds, rt_values);

    ds->call(godot::StringName("shutdown_ds"));
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    expect_values(ctx, ds, ps_values);
}

GDEX_TEST_T(runtime_override, auto_tune_clamp_does_not_consume_runtime_override, TAG_INTEGRATION) {
#if !defined(_WIN32)
    (void)ctx;
    GDEX_SKIP("auto-tune clamp block is #ifdef _WIN32");
#else
    godot::DSContext *ds = static_cast<godot::DSContext *>(require_singleton(ctx, "DSContext"));
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    GDEX_ASSERT_TRUE(ps != nullptr);
    const std::vector<SavedSetting> saved = save_settings(ps);
    ctx.add_teardown([ds, ps, saved]() {
        ds->_debug_clear_autotune_adapter_for_testing();
        restore_settings(ps, saved);
        ds->call(godot::StringName("reset_runtime_overrides"));
        ds->call(godot::StringName("shutdown_ds"));
        ds->call(godot::StringName("initialize_ds"));
    });

    ds->call(godot::StringName("reset_runtime_overrides"));
    ds->call(godot::StringName("set_force_software_fallback"), godot::Variant(true));
    ds->call(godot::StringName("set_staging_buffer_size_mb"), godot::Variant(int64_t(128)));
    ds->call(godot::StringName("set_queue_capacity"), godot::Variant(int64_t(512)));
    ds->call(godot::StringName("set_auto_tune_for_integrated_gpu"), godot::Variant(true));
    ds->call(godot::StringName("set_auto_tune_for_low_vram_gpu"), godot::Variant(false));

    // leg 1: control, no adapter override, so no clamp
    ds->_debug_clear_autotune_adapter_for_testing();
    ds->call(godot::StringName("shutdown_ds"));
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_staging_buffer_size_mb()), static_cast<int64_t>(128));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_queue_capacity()), static_cast<int64_t>(512));

    // leg 2: fake integrated adapter, so the real clamp branch runs
    ds->_debug_set_autotune_adapter_for_testing(true, true, 0);
    ds->call(godot::StringName("shutdown_ds"));
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_staging_buffer_size_mb()), static_cast<int64_t>(64));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_queue_capacity()), static_cast<int64_t>(256));

    // leg 3: re-init without the clamp justification; the explicit value returns
    ds->_debug_clear_autotune_adapter_for_testing();
    ds->call(godot::StringName("shutdown_ds"));
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_staging_buffer_size_mb()), static_cast<int64_t>(128));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_queue_capacity()), static_cast<int64_t>(512));
#endif
}

GDEX_TEST_T(runtime_override, setter_immediate_effect_under_fake_adapter, TAG_INTEGRATION) {
#if !defined(_WIN32)
    (void)ctx;
    GDEX_SKIP("auto-tune clamp block is #ifdef _WIN32");
#else
    godot::DSContext *ds = static_cast<godot::DSContext *>(require_singleton(ctx, "DSContext"));
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    GDEX_ASSERT_TRUE(ps != nullptr);
    const std::vector<SavedSetting> saved = save_settings(ps);
    ctx.add_teardown([ds, ps, saved]() {
        ds->_debug_clear_autotune_adapter_for_testing();
        restore_settings(ps, saved);
        ds->call(godot::StringName("reset_runtime_overrides"));
        ds->call(godot::StringName("shutdown_ds"));
        ds->call(godot::StringName("initialize_ds"));
    });

    ds->call(godot::StringName("reset_runtime_overrides"));
    ds->call(godot::StringName("set_force_software_fallback"), godot::Variant(true));
    ds->call(godot::StringName("set_auto_tune_for_integrated_gpu"), godot::Variant(true));
    ds->call(godot::StringName("set_auto_tune_for_low_vram_gpu"), godot::Variant(false));

    ds->_debug_set_autotune_adapter_for_testing(true, true, 0);
    ds->call(godot::StringName("shutdown_ds"));
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_staging_buffer_size_mb()), static_cast<int64_t>(32));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_queue_capacity()), static_cast<int64_t>(256));

    // A bound setter must take effect immediately, with no re-init in between.
    ds->call(godot::StringName("set_staging_buffer_size_mb"), godot::Variant(int64_t(128)));
    ds->call(godot::StringName("set_queue_capacity"), godot::Variant(int64_t(512)));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_staging_buffer_size_mb()), static_cast<int64_t>(128));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_queue_capacity()), static_cast<int64_t>(512));
#endif
}

// Pre-fix diagnostic / closure case for negative settings. Test-only while the
// probe runs: production code is unchanged, so a RED result attributes the
// defect to the cast-before-check sites rather than to the clamp helpers.
GDEX_TEST_T(runtime_override, negative_settings_and_setters_fall_back_to_defaults, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    GDEX_ASSERT_TRUE(ps != nullptr);

    const std::vector<SavedSetting> saved = save_settings(ps);
    ctx.add_teardown([ds, ps, saved]() {
        restore_settings(ps, saved);
        ds->call(godot::StringName("reset_runtime_overrides"));
        ds->call(godot::StringName("shutdown_ds"));
        ds->call(godot::StringName("initialize_ds"));
    });

    // Direct conversion proof: the godot-cpp Variant -> unsigned path wraps -1.
    GDEX_EXPECT_EQ(static_cast<uint32_t>(godot::Variant(int64_t(-1))), uint32_t(4294967295u));
    GDEX_EXPECT_EQ(static_cast<uint16_t>(godot::Variant(int64_t(-1))), uint16_t(65535));

    // Part A: negative ProjectSettings values must resolve to the documented defaults.
    ds->call(godot::StringName("reset_runtime_overrides"));
    const std::vector<godot::Variant> negative_values = {
        godot::Variant(int64_t(-1)), // staging
        godot::Variant(false),
        godot::Variant(false),
        godot::Variant(false),
        godot::Variant(true),  // force software fallback
        godot::Variant(false), // no auto-tune
        godot::Variant(false), // no auto-tune
        godot::Variant(int64_t(-1)), // queue
    };
    apply_settings(ps, negative_values);
    ds->call(godot::StringName("shutdown_ds"));
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_staging_buffer_size_mb"))), static_cast<int64_t>(32));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_queue_capacity"))), static_cast<int64_t>(512));

    // Part B: negative script values through the bound setters.
    ds->call(godot::StringName("set_staging_buffer_size_mb"), godot::Variant(int64_t(-1)));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_staging_buffer_size_mb"))), static_cast<int64_t>(32));
    ds->call(godot::StringName("set_queue_capacity"), godot::Variant(int64_t(-1)));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_queue_capacity"))), static_cast<int64_t>(512));

    // Part B2 diagnostic: an explicitly wrapped unsigned value must reach MAX.
    ds->call(godot::StringName("set_staging_buffer_size_mb"), godot::Variant(uint32_t(4294967295u)));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_staging_buffer_size_mb"))), static_cast<int64_t>(2048));

    // Part C: same-shape valid inputs are honored exactly (harness controls).
    ds->call(godot::StringName("reset_runtime_overrides"));
    apply_settings(ps, settings_values());
    ds->call(godot::StringName("shutdown_ds"));
    GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_staging_buffer_size_mb"))), static_cast<int64_t>(16));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_queue_capacity"))), static_cast<int64_t>(384));
    apply_runtime(ds, runtime_values());
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_staging_buffer_size_mb"))), static_cast<int64_t>(24));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_queue_capacity"))), static_cast<int64_t>(256));
}
