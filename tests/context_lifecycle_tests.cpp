// Live-engine DSContext lifecycle suite.
//
// Requires the REAL extension loaded via [gdextest.consumer_extension]
// (registered classes + DSContext/DSErrorHandler singletons). Because
// consumer_extension is NOT configured in compile-in test mode, these
// tests SKIP (green, non-failing) when singletons are absent and the
// deliverable reports the cause instead of editing TOML.
//
// Link discipline: ds_context.cpp / ds_request.cpp are NOT in the test
// build's compile-in sources (.gdextest.toml [gdextest.tests]), so this TU
// must not reference DSContext / DSRequest symbols directly. Every
// cross-extension call below uses dynamic Object::call dispatch through the
// Engine singleton, which needs only godot-cpp + gdextest headers.
//
// Fallback rule: assertions that can run on the SoftwareFallback backend
// must pass here. Anything requiring Win32 DirectStorage + D3D12 carries
// TAG_SLOW and defers to D3D12 backend tests (skips when the D3D12 backend is idle).

#include "gdextest/assert.h"
#include "gdextest/engine.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "core/ds_zstd_gate.h"
#include "compression/zstd_codec.h"
#include "integration/ds_stream_driver.h"
#include "register_types.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>
#include <atomic>

namespace {

// DSContext::InitStatus values (src/core/ds_context.h, verified).
constexpr int64_t INIT_STATUS_MIN = 0; // INIT_STATUS_UNINITIALIZED
constexpr int64_t INIT_STATUS_MAX = 3; // INIT_STATUS_FAILED

// DSRequest::Status::STATUS_FAILED (src/core/ds_request.h, verified).
constexpr int64_t REQUEST_STATUS_FAILED = 3;

// DSRequest::DSDestinationType values (ds_request.h).
constexpr int64_t DESTINATION_MEMORY = 0;
constexpr int64_t DESTINATION_GPU_TEXTURE = 2;

// DSRequest::CompressionFormat::COMPRESSION_GDEFLATE (ds_request.h).
constexpr int64_t COMPRESSION_GDEFLATE = 1;

godot::PackedByteArray create_pattern(int64_t size) {
    godot::PackedByteArray data;
    data.resize(size);
    for (int64_t i = 0; i < size; i++) {
        data[i] = static_cast<uint8_t>((i * 17 + 5) % 256);
    }
    return data;
}

godot::PackedByteArray compress_data(gdextest::TestContext &ctx, const godot::PackedByteArray &data) {
    if (!godot::ClassDB::class_exists(godot::StringName("GDeflateCompressor"))) {
        GDEX_SKIP("GDeflateCompressor class absent.");
    }
    godot::Ref<godot::RefCounted> compressor(
        godot::ClassDB::instantiate(godot::StringName("GDeflateCompressor")));
    GDEX_ASSERT_TRUE(compressor.is_valid());
    godot::Variant compressed_var = compressor->call(godot::StringName("compress"), data, 1);
    return static_cast<godot::PackedByteArray>(compressed_var);
}

// Fetch a live Engine singleton by name, or SKIP with the
// consumer_extension diagnostic (fallback step 2: report, don't fail).
godot::Object *require_singleton(gdextest::TestContext &ctx, const char *p_name) {
    (void)ctx;
    godot::Engine *engine = godot::Engine::get_singleton();
    godot::Object *obj = nullptr;
    if (engine != nullptr && engine->has_singleton(godot::StringName(p_name))) {
        obj = engine->get_singleton(godot::StringName(p_name));
    }
    if (obj == nullptr) {
        GDEX_SKIP(std::string("Engine singleton '") + p_name +
                  "' absent: [gdextest.consumer_extension] library is unset, "
                  "so the real extension (compile-in test mode) is "
                  "not loaded in this fixture.");
    }
    return obj;
}

// Instantiate DSRequest through the engine ClassDB (dynamic dispatch keeps
// this TU free of ds_request.cpp link dependencies). Skips when the real
// extension is absent. The caller's local Ref owns the reference; tracking
// keeps leak detection meaningful.
godot::Ref<godot::RefCounted> make_request(gdextest::TestContext &ctx) {
    if (!godot::ClassDB::class_exists(godot::StringName("DSRequest"))) {
        GDEX_SKIP("DSRequest class absent: real extension not loaded "
                  "(consumer_extension unset).");
    }
    godot::Ref<godot::RefCounted> req(
        godot::ClassDB::instantiate(godot::StringName("DSRequest")));
    GDEX_ASSERT_TRUE(req.is_valid());
    return req;
}

} // namespace

GDEX_TEST_T(context_lifecycle, singleton_present, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    GDEX_EXPECT_NOT_NULL(static_cast<void *>(ds));
}

GDEX_TEST_T(context_lifecycle, init_status_is_valid_enum, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    const int64_t status =
        static_cast<int64_t>(ds->call(godot::StringName("get_init_status")));
    GDEX_EXPECT_GE(status, INIT_STATUS_MIN);
    GDEX_EXPECT_LE(status, INIT_STATUS_MAX);
}

GDEX_TEST_T(context_lifecycle, startup_timings_are_recorded, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    if (!static_cast<bool>(ds->call(godot::StringName("is_initialized")))) {
        const bool init_ok = static_cast<bool>(
            ds->call(godot::StringName("initialize_ds")));
        GDEX_ASSERT_TRUE(init_ok);
    }
    const godot::Variant timings_variant =
        ds->call(godot::StringName("get_startup_timings"));
    GDEX_ASSERT_TRUE(timings_variant.get_type() == godot::Variant::DICTIONARY);
    const godot::Dictionary timings = static_cast<godot::Dictionary>(timings_variant);
    const char *required_keys[] = {
        "total_usec",
        "settings_usec",
        "adapter_autotune_usec",
        "vram_guard_usec",
        "win32_attempt_usec",
        "win32_cleanup_usec",
        "publish_usec",
        "fallback_usec",
    };
    for (const char *key : required_keys) {
        GDEX_EXPECT_TRUE(timings.has(key));
        GDEX_EXPECT_GE(static_cast<int64_t>(timings.get(key, -1)), 0);
    }
    GDEX_EXPECT_TRUE(timings.has("succeeded"));
    const godot::Dictionary capability_report =
        ds->call(godot::StringName("get_capability_report"));
    GDEX_EXPECT_TRUE(capability_report.has("startup_timings"));
    const godot::Variant nested_variant = timings.get("win32", godot::Dictionary());
    if (static_cast<bool>(ds->call(godot::StringName("is_d3d12_backend")))) {
        GDEX_ASSERT_TRUE(nested_variant.get_type() == godot::Variant::DICTIONARY);
        const godot::Dictionary win32 = static_cast<godot::Dictionary>(nested_variant);
        GDEX_EXPECT_FALSE(win32.is_empty());
        const char *win32_keys[] = {
            "total_usec",
            "renderer_gate_usec",
            "preflight_usec",
            "drive_probe_usec",
            "runtime_load_usec",
            "config_usec",
            "factory_usec",
            "staging_setup_usec",
            "queue_setup_usec",
            "thread_start_usec",
            "ready_log_usec",
        };
        for (const char *key : win32_keys) {
            GDEX_EXPECT_TRUE(win32.has(key));
            GDEX_EXPECT_GE(static_cast<int64_t>(win32.get(key, -1)), 0);
        }
    }
}

GDEX_TEST_T(context_lifecycle, backend_selection_is_sane, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    GDEX_EXPECT_FALSE(backend.is_empty());
    // Backend names observed in-tree: "Win32DirectStorage"
    // (src/core/ds_context.cpp), "SoftwareFallback"
    // (src/platform/fallback/ds_fallback_backend.cpp), "None" (pre-init).
    const bool known = backend == godot::String("Win32DirectStorage") ||
        backend == godot::String("SoftwareFallback") ||
        backend == godot::String("None");
    GDEX_EXPECT_TRUE(known);
    // An active backend implies an initialized context (initialize_ds sets
    // both together); "None" is the legitimate pre-init state.
    if (backend != godot::String("None")) {
        const bool initialized = static_cast<bool>(
            ds->call(godot::StringName("is_initialized")));
        GDEX_EXPECT_TRUE(initialized);
    }
}

GDEX_TEST_T(context_lifecycle, invalid_path_enqueue_fails_with_request_error,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::Ref<godot::RefCounted> req = make_request(ctx);
    // Drain any leftovers on the way out; flush_batch is a safe no-op when
    // the queue is already idle.
    ctx.add_teardown([ds]() {
        ds->call(godot::StringName("flush_batch"));
    });

    req->call(godot::StringName("set_file_path"),
        godot::String("res://__gdextest__/does_not_exist.bin"));
    req->call(godot::StringName("set_size"), 64);

    ds->call(godot::StringName("enqueue_request"), godot::Variant(req));
    ds->call(godot::StringName("flush_batch"));
    // Sync on fallback; fence wait on Win32. Result ignored: terminal status
    // below is the assertion, this just bounds the wait on async backends.
    ds->call(godot::StringName("wait_for_completion"), 5000);

    // FallbackBackend::process_request fails FileAccess::open on a missing
    // file (STATUS_FAILED + message); the Win32 backend likewise reports a
    // terminal failure, so terminal-status + non-empty message holds on both.
    const int64_t status =
        static_cast<int64_t>(req->call(godot::StringName("get_status")));
    GDEX_EXPECT_EQ(status, REQUEST_STATUS_FAILED);
    const godot::String err = static_cast<godot::String>(
        req->call(godot::StringName("get_error_message")));
    GDEX_EXPECT_FALSE(err.is_empty());

    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    if (backend == godot::String("SoftwareFallback")) {
        GDEX_EXPECT_STR_CONTAINS(err, "Failed to open file");
    }
}

GDEX_TEST_T(context_lifecycle, invalid_request_reports_through_error_handler,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::Object *err_handler = require_singleton(ctx, "DSErrorHandler");
    godot::Ref<godot::RefCounted> req = make_request(ctx);
    // Restore shared-singleton state on the way out (teardowns run LIFO,
    // before the tracked-ref leak check).
    ctx.add_teardown([err_handler, ds]() {
        err_handler->call(godot::StringName("clear_error"));
        ds->call(godot::StringName("flush_batch"));
    });
    err_handler->call(godot::StringName("clear_error"));

    // GPU destinations are rejected unless the Win32 DirectStorage D3D12
    // backend is live (enqueue_request_internal reports to DSErrorHandler).
    // The D3D12-live half of this contract is tested with D3D12 backend tests; here we assert the
    // fallback-backend rejection path, which must pass here.
    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    const bool d3d12 = static_cast<bool>(
        ds->call(godot::StringName("is_d3d12_backend")));
    if (backend == godot::String("Win32DirectStorage") && d3d12) {
        GDEX_SKIP("D3D12 backend live: GPU-destination acceptance is a "
                  "D3D12 slow-suite assertion.");
    }

    req->call(godot::StringName("set_file_path"),
        godot::String("res://__gdextest__/does_not_exist.bin"));
    req->call(godot::StringName("set_size"), 64);
    req->call(
        godot::StringName("set_destination_type"), DESTINATION_GPU_TEXTURE);

    const bool enqueued = static_cast<bool>(ds->call(
        godot::StringName("enqueue_request"), godot::Variant(req)));
    GDEX_EXPECT_FALSE(enqueued);
    const bool has_error = static_cast<bool>(
        err_handler->call(godot::StringName("has_error")));
    GDEX_EXPECT_TRUE(has_error);
    const godot::String last = static_cast<godot::String>(
        err_handler->call(godot::StringName("get_last_error")));
    GDEX_EXPECT_FALSE(last.is_empty());
}

// D3D12-only assertions live here under TAG_SLOW so the default test run
// skips them when the fallback backend is active; D3D12 backend tests run them.
GDEX_TEST_T(context_lifecycle, d3d12_gpu_tier_matches_backend,
        TAG_INTEGRATION | TAG_SLOW) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    const bool d3d12 = static_cast<bool>(
        ds->call(godot::StringName("is_d3d12_backend")));
    if (backend != godot::String("Win32DirectStorage") || !d3d12) {
        GDEX_SKIP("Win32 D3D12 backend not active; D3D12 tier assertions "
                  "deferred to D3D12 backend tests.");
    }
    const int64_t tier = static_cast<int64_t>(ds->call(
        godot::StringName("get_gpu_decompression_support_tier")));
    GDEX_EXPECT_GE(tier, 0);
    const bool available = static_cast<bool>(ds->call(
        godot::StringName("is_gpu_decompression_available")));
    // is_gpu_decompression_available() is tier > 0 by implementation.
    GDEX_EXPECT_EQ(available, tier > 0);
}

GDEX_TEST(context_lifecycle, zstd_request_path_gate_truth_table) {
    GDEX_EXPECT_TRUE(godot::ds_zstd_request_path_allowed(false, false, false, 0, false));
    GDEX_EXPECT_TRUE(godot::ds_zstd_request_path_allowed(false, true, true, 2, false));
    GDEX_EXPECT_FALSE(godot::ds_zstd_request_path_allowed(true, true, true, 2, false));
    GDEX_EXPECT_FALSE(godot::ds_zstd_request_path_allowed(true, true, true, 1, true));
    GDEX_EXPECT_TRUE(godot::ds_zstd_request_path_allowed(true, true, true, 2, true));
    GDEX_EXPECT_TRUE(godot::ds_zstd_request_path_allowed(true, true, true, 3, true));
    GDEX_EXPECT_FALSE(godot::ds_zstd_request_path_allowed(true, false, true, 3, true));
    GDEX_EXPECT_FALSE(godot::ds_zstd_request_path_allowed(true, true, false, 3, true));
}

GDEX_TEST_T(context_lifecycle, zstd_enqueue_does_not_reenter_public_tier_lock, TAG_UNIT) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
    (void)ctx;
    GDEX_SKIP("The Zstd tier override and lock-call seams are DEBUG/DEV only.");
#elif !defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
    (void)ctx;
    GDEX_SKIP("Zstd encoder is not built in this configuration.");
#else
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        (void)ctx;
        GDEX_SKIP("DSContext singleton unavailable.");
    }
    if (!ds->is_initialized()) {
        GDEX_ASSERT_TRUE(ds->initialize_ds());
    }
    if (ds->get_active_backend_name() == "Win32DirectStorage" && ds->get_zstd_support_tier() < 2) {
        (void)ctx;
        GDEX_SKIP("Win32 Zstd queue tier unavailable on this host.");
    }
    ctx.add_teardown([ds]() { ds->_debug_set_zstd_support_tier_override_for_testing(-1); });
    ds->_debug_set_zstd_support_tier_override_for_testing(2);

    godot::PackedByteArray original;
    original.resize(256);
    for (int64_t i = 0; i < original.size(); ++i) {
        original[i] = static_cast<uint8_t>((i * 29 + 3) & 0xFF);
    }
    godot::PackedByteArray compressed;
    GDEX_ASSERT_EQ(static_cast<int64_t>(godot::zstd_codec::compress(
                           reinterpret_cast<const uint8_t *>(original.ptr()),
                           static_cast<size_t>(original.size()), 3, compressed)),
            static_cast<int64_t>(godot::OK));
    GDEX_ASSERT_TRUE(compressed.size() > 0);

    const godot::String path("user://__gdextest_zstd_lock_probe.bin");
    godot::Ref<godot::FileAccess> file = godot::FileAccess::open(path, godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(file.is_valid() && file->is_open());
    file->store_buffer(compressed);
    file->close();
    ctx.add_teardown([path]() { godot::DirAccess::remove_absolute(path); });

    godot::Ref<godot::DSRequest> req;
    req.instantiate();
    GDEX_ASSERT_TRUE(req.is_valid());
    req->set_file_path(path);
    req->set_offset(0);
    req->set_size(compressed.size());
    req->set_uncompressed_size(original.size());
    req->set_compression_format(godot::DSRequest::COMPRESSION_ZSTD);
    req->set_destination_type(godot::DSRequest::DESTINATION_MEMORY);
    GDEX_ASSERT_TRUE(req->resize_destination_buffer(original.size()));

    ds->_debug_reset_zstd_tier_public_lock_calls_for_testing();
    const bool enqueued = ds->enqueue_request(req, false);
    GDEX_EXPECT_TRUE(enqueued);
    // The enqueue path must use get_zstd_support_tier_locked() while holding
    // backend_lifecycle_mutex shared. A regression that calls the public getter
    // would re-lock the same shared_mutex and can deadlock on a queued writer.
    GDEX_EXPECT_EQ(ds->_debug_zstd_tier_public_lock_calls_for_testing(), static_cast<int64_t>(0));
    ds->flush_batch();
    ds->wait_for_completion(2000);
#endif
}

GDEX_TEST_T(context_lifecycle, zstd_tier_override_and_capability_report, TAG_UNIT) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
    (void)ctx;
    GDEX_SKIP("The Zstd tier override seam is compiled out of release builds.");
#else
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        (void)ctx;
        GDEX_SKIP("DSContext singleton unavailable.");
    }
    ctx.add_teardown([ds]() { ds->_debug_set_zstd_support_tier_override_for_testing(-1); });

    ds->_debug_set_zstd_support_tier_override_for_testing(2);
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_zstd_support_tier()), static_cast<int64_t>(2));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("get_zstd_support_tier"))), static_cast<int64_t>(2));
    godot::Dictionary cap = static_cast<godot::Dictionary>(
            ds->call(godot::StringName("get_capability_report")));
    GDEX_EXPECT_EQ(static_cast<int64_t>(cap.get("zstd_support_tier", -1)), static_cast<int64_t>(2));
    GDEX_EXPECT_TRUE(static_cast<bool>(cap.get("zstd_gpu_available", false)));
    GDEX_EXPECT_TRUE(cap.has("prewarm_skipped_unsupported_codec"));

    ds->_debug_set_zstd_support_tier_override_for_testing(1);
    cap = static_cast<godot::Dictionary>(ds->call(godot::StringName("get_capability_report")));
    GDEX_EXPECT_EQ(static_cast<int64_t>(cap.get("zstd_support_tier", -1)), static_cast<int64_t>(1));
    GDEX_EXPECT_FALSE(static_cast<bool>(cap.get("zstd_gpu_available", true)));
    ds->_debug_set_zstd_support_tier_override_for_testing(-1);
#endif
}

GDEX_TEST_T(context_lifecycle, fallback_gdeflate_corrupted_payload_fails_gracefully,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::PackedByteArray original = create_pattern(4096);
    godot::PackedByteArray compressed = compress_data(ctx, original);
    GDEX_ASSERT_TRUE(compressed.size() > 0);

    // Corrupt the compressed payload data (leaves header and tile table intact)
    for (int64_t i = 16; i < compressed.size(); i++) {
        compressed[i] = static_cast<uint8_t>(compressed[i] ^ 0xFF);
    }

    const godot::String file_path = "user://__gdextest_corrupt.bin";
    godot::Ref<godot::FileAccess> f = godot::FileAccess::open(file_path, godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(f.is_valid());
    f->store_buffer(compressed);
    f->close();

    ctx.add_teardown([ds, file_path]() {
        ds->call(godot::StringName("flush_batch"));
        godot::DirAccess::remove_absolute(file_path);
    });

    godot::Ref<godot::RefCounted> req = make_request(ctx);
    req->call(godot::StringName("set_file_path"), file_path);
    req->call(godot::StringName("set_size"), compressed.size());
    req->call(godot::StringName("set_uncompressed_size"), original.size());
    req->call(godot::StringName("set_compression_format"), COMPRESSION_GDEFLATE);
    req->call(godot::StringName("set_destination_type"), DESTINATION_MEMORY);

    const bool enqueued = static_cast<bool>(ds->call(
        godot::StringName("enqueue_request"), godot::Variant(req)));
    GDEX_EXPECT_TRUE(enqueued);
    ds->call(godot::StringName("flush_batch"));
    ds->call(godot::StringName("wait_for_completion"), 5000);

    const int64_t status = static_cast<int64_t>(req->call(godot::StringName("get_status")));
    GDEX_EXPECT_EQ(status, REQUEST_STATUS_FAILED);
    const godot::String err = static_cast<godot::String>(req->call(godot::StringName("get_error_message")));
    GDEX_EXPECT_FALSE(err.is_empty());

    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    if (backend == godot::String("SoftwareFallback")) {
        GDEX_EXPECT_STR_CONTAINS(err, "GDeflate");
    }
}

GDEX_TEST_T(context_lifecycle, fallback_gdeflate_size_mismatch_fails_gracefully,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::PackedByteArray original = create_pattern(4096);
    godot::PackedByteArray compressed = compress_data(ctx, original);
    GDEX_ASSERT_TRUE(compressed.size() > 0);

    const godot::String file_path = "user://__gdextest_size_mismatch.bin";
    godot::Ref<godot::FileAccess> f = godot::FileAccess::open(file_path, godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(f.is_valid());
    f->store_buffer(compressed);
    f->close();

    ctx.add_teardown([ds, file_path]() {
        ds->call(godot::StringName("flush_batch"));
        godot::DirAccess::remove_absolute(file_path);
    });

    godot::Ref<godot::RefCounted> req = make_request(ctx);
    req->call(godot::StringName("set_file_path"), file_path);
    req->call(godot::StringName("set_size"), compressed.size());
    // Mismatched uncompressed size (2048 requested vs 4096 header): must not overflow
    req->call(godot::StringName("set_uncompressed_size"), 2048);
    req->call(godot::StringName("set_compression_format"), COMPRESSION_GDEFLATE);
    req->call(godot::StringName("set_destination_type"), DESTINATION_MEMORY);

    // Rejection may land at enqueue (Win32 validates the GDeflate stream header
    // against the declared size before submission) or at completion (software
    // fallback decodes and fails); both are graceful failures.
    const bool enqueued = static_cast<bool>(ds->call(
        godot::StringName("enqueue_request"), godot::Variant(req)));
    if (enqueued) {
        ds->call(godot::StringName("flush_batch"));
        ds->call(godot::StringName("wait_for_completion"), 5000);
    }

    const int64_t status = static_cast<int64_t>(req->call(godot::StringName("get_status")));
    GDEX_EXPECT_EQ(status, REQUEST_STATUS_FAILED);
    const godot::String err = static_cast<godot::String>(req->call(godot::StringName("get_error_message")));
    GDEX_EXPECT_FALSE(err.is_empty());

    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    if (backend == godot::String("SoftwareFallback")) {
        GDEX_EXPECT_STR_CONTAINS(err, "GDeflate");
    }
}

// Sentinel proof for the GDeflate size contract. The declared uncompressed size
// is what sizes the destination, so decompression must never write past it. The
// CPU fallback enforces that in GDeflateDecompressor::validate_stream; the
// hardware path must reject the request before submission instead of letting
// DirectStorage decode the tiles the stream itself declares.
GDEX_TEST_T(context_lifecycle, fallback_gdeflate_size_mismatch_never_overruns_destination,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::PackedByteArray original = create_pattern(4096);
    godot::PackedByteArray compressed = compress_data(ctx, original);
    GDEX_ASSERT_TRUE(compressed.size() > 0);

    const godot::String file_path = "user://__gdextest_size_mismatch_canary.bin";
    godot::Ref<godot::FileAccess> f = godot::FileAccess::open(file_path, godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(f.is_valid());
    f->store_buffer(compressed);
    f->close();

    ctx.add_teardown([ds, file_path]() {
        ds->call(godot::StringName("flush_batch"));
        godot::DirAccess::remove_absolute(file_path);
    });

    // 4096-byte destination with a 2048-byte declared size: bytes
    // [2048, 4096) are the canary and must survive any completion. A driver
    // that decodes the 4096-byte stream regardless of the declaration
    // overwrites them - with a destination sized from the declaration that is
    // a heap overflow.
    godot::PackedByteArray canary;
    canary.resize(4096);
    for (int64_t i = 0; i < 4096; ++i) {
        canary[i] = 0xAA;
    }

    godot::Ref<godot::RefCounted> req = make_request(ctx);
    req->call(godot::StringName("set_file_path"), file_path);
    req->call(godot::StringName("set_size"), compressed.size());
    req->call(godot::StringName("set_uncompressed_size"), 2048);
    req->call(godot::StringName("set_compression_format"), COMPRESSION_GDEFLATE);
    req->call(godot::StringName("set_destination_type"), DESTINATION_MEMORY);
    req->call(godot::StringName("set_destination_buffer"), canary);

    const bool enqueued = static_cast<bool>(ds->call(
        godot::StringName("enqueue_request"), godot::Variant(req)));
    if (enqueued) {
        ds->call(godot::StringName("flush_batch"));
        ds->call(godot::StringName("wait_for_completion"), 5000);
    }

    const int64_t status = static_cast<int64_t>(req->call(godot::StringName("get_status")));
    godot::PackedByteArray result = static_cast<godot::PackedByteArray>(
            req->call(godot::StringName("get_destination_buffer")));

    // The software fallback resizes the destination to the declared size before
    // decoding, so the canary can only be observed on a path that never wrote
    // (the hardware rejection); scan whatever is left.
    int64_t first_overrun = -1;
    for (int64_t i = 2048; i < result.size(); ++i) {
        if (result[i] != 0xAA) {
            first_overrun = i;
            break;
        }
    }
    if (first_overrun >= 0) {
        GDEX_FAIL("destination overrun: canary byte " + std::to_string(first_overrun) +
                " changed although only 2048 uncompressed bytes were declared (status=" +
                std::to_string(status) + ")");
    }

    GDEX_EXPECT_EQ(status, REQUEST_STATUS_FAILED);
    const godot::String err = static_cast<godot::String>(req->call(godot::StringName("get_error_message")));
    GDEX_EXPECT_FALSE(err.is_empty());
}

GDEX_TEST_T(context_lifecycle, fallback_gdeflate_truncated_header_fails_gracefully,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    godot::PackedByteArray truncated;
    truncated.resize(4);
    truncated[0] = 0x47;
    truncated[1] = 0x44;
    truncated[2] = 0x01;
    truncated[3] = 0x00;

    const godot::String file_path = "user://__gdextest_truncated.bin";
    godot::Ref<godot::FileAccess> f = godot::FileAccess::open(file_path, godot::FileAccess::WRITE);
    GDEX_ASSERT_TRUE(f.is_valid());
    f->store_buffer(truncated);
    f->close();

    ctx.add_teardown([ds, file_path]() {
        ds->call(godot::StringName("flush_batch"));
        godot::DirAccess::remove_absolute(file_path);
    });

    godot::Ref<godot::RefCounted> req = make_request(ctx);
    req->call(godot::StringName("set_file_path"), file_path);
    req->call(godot::StringName("set_size"), truncated.size());
    req->call(godot::StringName("set_uncompressed_size"), 4096);
    req->call(godot::StringName("set_compression_format"), COMPRESSION_GDEFLATE);
    req->call(godot::StringName("set_destination_type"), DESTINATION_MEMORY);

    // Rejection may land at enqueue (Win32 rejects a payload shorter than a
    // tile-stream header) or at completion (software fallback); both are
    // graceful failures.
    const bool enqueued = static_cast<bool>(ds->call(
        godot::StringName("enqueue_request"), godot::Variant(req)));
    if (enqueued) {
        ds->call(godot::StringName("flush_batch"));
        ds->call(godot::StringName("wait_for_completion"), 5000);
    }

    const int64_t status = static_cast<int64_t>(req->call(godot::StringName("get_status")));
    GDEX_EXPECT_EQ(status, REQUEST_STATUS_FAILED);
    const godot::String err = static_cast<godot::String>(req->call(godot::StringName("get_error_message")));
    GDEX_EXPECT_FALSE(err.is_empty());

    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    if (backend == godot::String("SoftwareFallback")) {
        GDEX_EXPECT_STR_CONTAINS(err, "GDeflate");
    }
}

GDEX_TEST_T(context_lifecycle, shutdown_drain_rejects_subsequent_enqueue,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");

    // Explicitly call shutdown_ds to put backend into shutdown state
    ds->call(godot::StringName("shutdown_ds"));
    const int64_t init_status = static_cast<int64_t>(ds->call(godot::StringName("get_init_status")));
    GDEX_EXPECT_EQ(init_status, 0);

    // New request creation
    godot::Ref<godot::RefCounted> req = make_request(ctx);
    req->call(godot::StringName("set_file_path"), "user://dummy.bin");
    req->call(godot::StringName("set_size"), 1024);
    req->call(godot::StringName("set_destination_type"), DESTINATION_MEMORY);

    // Enqueue must immediately reject and return false
    const bool enqueued = static_cast<bool>(ds->call(
        godot::StringName("enqueue_request"), godot::Variant(req)));
    GDEX_EXPECT_FALSE(enqueued);

    const int64_t status = static_cast<int64_t>(req->call(godot::StringName("get_status")));
    GDEX_EXPECT_EQ(status, REQUEST_STATUS_FAILED);

    // Re-initialize DSContext cleanly so subsequent tests have a valid state
    ds->call(godot::StringName("initialize_ds"));
}

GDEX_TEST_T(context_lifecycle, concurrent_lazy_initialization_stress, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    ds->call(godot::StringName("shutdown_ds"));

    // Spawn 16 threads attempting to initialize concurrently
    constexpr int NUM_THREADS = 16;
    std::vector<std::thread> workers;
    workers.reserve(NUM_THREADS);
    std::atomic<int> success_count{0};

    for (int i = 0; i < NUM_THREADS; ++i) {
        workers.emplace_back([ds, &success_count]() {
            bool ok = static_cast<bool>(ds->call(godot::StringName("initialize_ds")));
            if (ok) {
                success_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (auto &t : workers) {
        if (t.joinable()) {
            t.join();
        }
    }

    GDEX_EXPECT_EQ(success_count.load(), NUM_THREADS);
    GDEX_EXPECT_TRUE(static_cast<bool>(ds->call(godot::StringName("is_initialized"))));
}

GDEX_TEST_T(context_lifecycle, concurrent_reader_queries_during_shutdown_stress, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");

    // Reader count follows the host: this test exists to race reader queries
    // against shutdown/init, not to saturate the CPU. Clamp 2..8 keeps multiple
    // shared-lock holders on 8+ core machines and shrinks to 2 on a 2-vCPU
    // runner. The per-reader pass budget below bounds their total work.
    godot::OS *os = godot::OS::get_singleton();
    const int host_cpus = os ? os->get_processor_count() : 4;
    const int num_readers = std::max(2, std::min(host_cpus, 8));

    // A fixed pass budget keeps the race deterministic and bounded. An
    // unbounded spin makes the runtime depend on how long it takes the main
    // thread to win the lifecycle locks against eight continuously runnable
    // readers, which cost seconds without adding meaningful interleavings.
    constexpr int kPassesPerReader = 256;
    std::vector<std::thread> readers;
    readers.reserve(num_readers);

    godot::DSContext *ctx_ds = static_cast<godot::DSContext *>(ds);
    for (int i = 0; i < num_readers; ++i) {
        readers.emplace_back([ctx_ds]() {
            for (int pass = 0; pass < kPassesPerReader; ++pass) {
                // Direct calls exercise the same lock-protected reader paths as
                // Object::call without paying Variant dispatch on every pass.
                (void)ctx_ds->get_async_batches_submitted();
                (void)ctx_ds->get_in_flight_async_batch_count();
                (void)ctx_ds->get_completion_fence();
                (void)ctx_ds->wait_for_completion(0);
                std::this_thread::yield();
            }
        });
    }

    // Main test thread alternates shutdown and initialization. A few cycles are
    // enough to interleave with the bounded reader passes; each cycle logs three
    // lines through UtilityFunctions::print, which dominates this test in an
    // editor-hosted runner.
    constexpr int kCycles = 4;
    for (int cycle = 0; cycle < kCycles; ++cycle) {
        ds->call(godot::StringName("shutdown_ds"));
        ds->call(godot::StringName("initialize_ds"));
    }

    for (auto &t : readers) {
        if (t.joinable()) {
            t.join();
        }
    }

    GDEX_EXPECT_TRUE(static_cast<bool>(ds->call(godot::StringName("is_initialized"))));
}

GDEX_TEST_T(context_lifecycle, auto_tune_setting_toggle_and_defaults, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    // Verify default auto-tune setting is true (reduction-only UMA clamp active)
    const bool default_auto_tune = static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_integrated_gpu")));
    GDEX_EXPECT_TRUE(default_auto_tune);
    // Independent low-VRAM policy defaults on as well; the two settings must not
    // be aliases of each other.
    const bool default_low_vram = static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_low_vram_gpu")));
    GDEX_EXPECT_TRUE(default_low_vram);

    // Ensure state cleans up on teardown
    ctx.add_teardown([ds, default_auto_tune, default_low_vram]() {
        ds->call(godot::StringName("set_auto_tune_for_integrated_gpu"), default_auto_tune);
        ds->call(godot::StringName("set_auto_tune_for_low_vram_gpu"), default_low_vram);
    });

    // Toggle off
    ds->call(godot::StringName("set_auto_tune_for_integrated_gpu"), false);
    GDEX_EXPECT_FALSE(static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_integrated_gpu"))));
    // Flipping one policy must leave the other alone.
    GDEX_EXPECT_TRUE(static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_low_vram_gpu"))));

    ds->call(godot::StringName("set_auto_tune_for_low_vram_gpu"), false);
    GDEX_EXPECT_FALSE(static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_low_vram_gpu"))));
    GDEX_EXPECT_FALSE(static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_integrated_gpu"))));

    // Toggle back on
    ds->call(godot::StringName("set_auto_tune_for_integrated_gpu"), true);
    ds->call(godot::StringName("set_auto_tune_for_low_vram_gpu"), true);
    GDEX_EXPECT_TRUE(static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_integrated_gpu"))));
    GDEX_EXPECT_TRUE(static_cast<bool>(
        ds->call(godot::StringName("get_auto_tune_for_low_vram_gpu"))));
}

// The driver-metacommand switch is a separate binding from the GPU/CPU switch:
// a build that couples them again would silently remove the only way to compare
// the two GPU decompression implementations on one machine.
GDEX_TEST_T(context_lifecycle, metacommand_toggle_is_independent_of_gpu_decompression, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    GDEX_ASSERT_TRUE(ds->has_method(godot::StringName("get_disable_gpu_decompression_metacommand")));
    GDEX_ASSERT_TRUE(ds->has_method(godot::StringName("set_disable_gpu_decompression_metacommand")));

    const bool original_gpu = static_cast<bool>(
        ds->call(godot::StringName("get_disable_gpu_decompression")));
    const bool original_meta = static_cast<bool>(
        ds->call(godot::StringName("get_disable_gpu_decompression_metacommand")));
    ctx.add_teardown([ds, original_gpu, original_meta]() {
        ds->call(godot::StringName("set_disable_gpu_decompression"), original_gpu);
        ds->call(godot::StringName("set_disable_gpu_decompression_metacommand"), original_meta);
    });

    // Metacommand off alone: GPU decompression stays enabled.
    ds->call(godot::StringName("set_disable_gpu_decompression"), false);
    ds->call(godot::StringName("set_disable_gpu_decompression_metacommand"), true);
    GDEX_EXPECT_TRUE(static_cast<bool>(
        ds->call(godot::StringName("get_disable_gpu_decompression_metacommand"))));
    GDEX_EXPECT_FALSE(static_cast<bool>(
        ds->call(godot::StringName("get_disable_gpu_decompression"))));

    // GPU decompression off alone: the metacommand switch reports its own value.
    ds->call(godot::StringName("set_disable_gpu_decompression"), true);
    ds->call(godot::StringName("set_disable_gpu_decompression_metacommand"), false);
    GDEX_EXPECT_TRUE(static_cast<bool>(
        ds->call(godot::StringName("get_disable_gpu_decompression"))));
    GDEX_EXPECT_FALSE(static_cast<bool>(
        ds->call(godot::StringName("get_disable_gpu_decompression_metacommand"))));
}

GDEX_TEST_T(context_lifecycle, gpu_adapter_info_schema_and_uma_invariants, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");

    // Call get_gpu_adapter_info and verify Dictionary schema
    godot::Variant adapter_var = ds->call(godot::StringName("get_gpu_adapter_info"));
    GDEX_ASSERT_EQ(adapter_var.get_type(), godot::Variant::DICTIONARY);
    godot::Dictionary adapter = static_cast<godot::Dictionary>(adapter_var);

    // Required schema keys
    GDEX_EXPECT_TRUE(adapter.has("available"));
    GDEX_EXPECT_TRUE(adapter.has("adapter_name"));
    GDEX_EXPECT_TRUE(adapter.has("adapter_vendor"));
    GDEX_EXPECT_TRUE(adapter.has("vendor_id"));
    GDEX_EXPECT_TRUE(adapter.has("device_id"));
    GDEX_EXPECT_TRUE(adapter.has("dedicated_vram_mb"));
    GDEX_EXPECT_TRUE(adapter.has("shared_system_mb"));
    GDEX_EXPECT_TRUE(adapter.has("software_adapter"));
    GDEX_EXPECT_TRUE(adapter.has("is_uma"));
    GDEX_EXPECT_TRUE(adapter.has("is_cache_coherent_uma"));
    GDEX_EXPECT_TRUE(adapter.has("integrated_gpu_guess"));

    // Check capability report schema
    godot::Variant cap_var = ds->call(godot::StringName("get_capability_report"));
    GDEX_ASSERT_EQ(cap_var.get_type(), godot::Variant::DICTIONARY);
    godot::Dictionary cap = static_cast<godot::Dictionary>(cap_var);
    GDEX_EXPECT_TRUE(cap.has("is_uma"));
    GDEX_EXPECT_TRUE(cap.has("is_cache_coherent_uma"));

    // Direct methods vs Dictionary consistency
    const bool is_uma_method = static_cast<bool>(ds->call(godot::StringName("is_uma")));
    const bool is_uma_dict = static_cast<bool>(adapter.get("is_uma", false));
    GDEX_EXPECT_EQ(is_uma_method, is_uma_dict);

    const bool is_igpu_method = static_cast<bool>(ds->call(godot::StringName("is_integrated_gpu")));

    // Logical invariant: if hardware reports UMA == true, it MUST be recognized as integrated GPU
    if (is_uma_method) {
        GDEX_EXPECT_TRUE(is_igpu_method);
    }
}

GDEX_TEST_T(context_lifecycle, vram_budget_info_schema_and_fallback_invariants, TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");

    godot::Variant info_var = ds->call(godot::StringName("get_vram_budget_info"));
    GDEX_ASSERT_EQ(info_var.get_type(), godot::Variant::DICTIONARY);
    godot::Dictionary info = static_cast<godot::Dictionary>(info_var);

    GDEX_EXPECT_TRUE(info.has("available"));
    GDEX_EXPECT_TRUE(info.has("current_usage"));
    GDEX_EXPECT_TRUE(info.has("budget"));
    GDEX_EXPECT_TRUE(info.has("non_local_usage"));
    GDEX_EXPECT_TRUE(info.has("non_local_budget"));
    GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("available", godot::Variant()).get_type()),
            static_cast<int64_t>(godot::Variant::BOOL));
    GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("current_usage", godot::Variant()).get_type()),
            static_cast<int64_t>(godot::Variant::INT));
    GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("budget", godot::Variant()).get_type()),
            static_cast<int64_t>(godot::Variant::INT));
    GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("non_local_usage", godot::Variant()).get_type()),
            static_cast<int64_t>(godot::Variant::INT));
    GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("non_local_budget", godot::Variant()).get_type()),
            static_cast<int64_t>(godot::Variant::INT));

    const bool available = static_cast<bool>(info.get("available", false));
    const int64_t current_usage = static_cast<int64_t>(info.get("current_usage", static_cast<int64_t>(-1)));
    const int64_t budget = static_cast<int64_t>(info.get("budget", static_cast<int64_t>(-1)));
    const int64_t non_local_usage = static_cast<int64_t>(info.get("non_local_usage", static_cast<int64_t>(-1)));
    const int64_t non_local_budget = static_cast<int64_t>(info.get("non_local_budget", static_cast<int64_t>(-1)));
    if (available) {
        // Live D3D12 device: budget must be a positive byte count and usage counts non-negative.
        GDEX_EXPECT_TRUE(budget > 0);
        GDEX_EXPECT_TRUE(current_usage >= 0);
        GDEX_EXPECT_TRUE(non_local_usage >= 0);
        GDEX_EXPECT_TRUE(non_local_budget >= 0);
    } else {
        // Off Windows / headless / no D3D12 device: all values are zeroed.
        GDEX_EXPECT_EQ(current_usage, static_cast<int64_t>(0));
        GDEX_EXPECT_EQ(budget, static_cast<int64_t>(0));
        GDEX_EXPECT_EQ(non_local_usage, static_cast<int64_t>(0));
        GDEX_EXPECT_EQ(non_local_budget, static_cast<int64_t>(0));
    }

    // Stateless per-call diagnostic: a second call returns the same schema.
    godot::Variant info2_var = ds->call(godot::StringName("get_vram_budget_info"));
    GDEX_ASSERT_EQ(info2_var.get_type(), godot::Variant::DICTIONARY);
    godot::Dictionary info2 = static_cast<godot::Dictionary>(info2_var);
    GDEX_EXPECT_EQ(static_cast<int64_t>(info2.get("available", false)),
            static_cast<int64_t>(available));
}

// Lifecycle smoke for the DSContext init/shutdown wrapper. The old lost-wakeup
// risk (a stop flag stored outside the mutex that guards the worker's wait
// predicate) is now structurally closed: StopSignal owns the flag and the CV,
// and its only writer takes that same mutex. Keep a small repeated cycle here
// to catch wrapper/teardown mistakes without sampling a race that can no
// longer be expressed.
GDEX_TEST_T(context_lifecycle, repeated_initialize_shutdown_has_no_lost_wakeup,
        TAG_INTEGRATION) {
    godot::Object *ds = require_singleton(ctx, "DSContext");
    // Read the backend while a context is live. In editor-hosted gdextest,
    // each init/shutdown cycle spawns/joins worker threads and emits
    // UtilityFunctions::print() lines (~100-230 ms/cycle on SoftwareFallback,
    // 86-199 ms/cycle on Win32DirectStorage). Keep a deterministic, bounded
    // cycle count so the smoke stays fast, and suppress Win32Backend probe
    // logs during the SoftwareFallback loop.
    ds->call(godot::StringName("initialize_ds"));
    const godot::String backend = static_cast<godot::String>(
        ds->call(godot::StringName("get_active_backend_name")));
    ds->call(godot::StringName("shutdown_ds"));

    const bool is_fallback = (backend == godot::String("SoftwareFallback"));
    if (is_fallback) {
        godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
        if (ps != nullptr) {
            const godot::String key("dsgd_extension/force_software_fallback");
            const bool had = ps->has_setting(key);
            const godot::Variant prev = had ? ps->get_setting(key) : godot::Variant();
            const bool prev_flag = had ? static_cast<bool>(prev) : false;
            ctx.add_teardown([ps, ds, key, had, prev, prev_flag]() {
                if (ps != nullptr) {
                    if (had) {
                        ps->set_setting(key, prev);
                    } else {
                        ps->clear(key);
                    }
                }
                if (ds != nullptr) {
                    ds->call(godot::StringName("set_force_software_fallback"), prev_flag);
                    if (static_cast<bool>(ds->call(godot::StringName("is_initialized")))) {
                        ds->call(godot::StringName("shutdown_ds"));
                        ds->call(godot::StringName("initialize_ds"));
                    }
                }
            });
            ps->set_setting(key, true);
        }
    }

    // The direct backend stress was reduced for the same reason. This loop
    // only verifies wrapper lifecycle and teardown state restoration.
    constexpr int kCycles = 2;
    for (int i = 0; i < kCycles; ++i) {
        GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
        ds->call(godot::StringName("shutdown_ds"));
        GDEX_EXPECT_FALSE(static_cast<bool>(ds->call(godot::StringName("is_initialized"))));
    }

    // Leave the singleton initialized; the rest of the suite expects that.
    GDEX_EXPECT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
}

// Arms a bounded gate on a real DSContext CPU_POLL payload, then replays the
// order-sensitive teardown slice while that worker is still inside execute_task.
// The cache must not be freed until the stream tasks have been joined.
GDEX_TEST_T(context_lifecycle, teardown_joins_stream_tasks_before_cache_delete,
        TAG_INTEGRATION) {
    (void)ctx;
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        GDEX_SKIP("DSContext singleton absent.");
    }
    if (!ds->is_initialized()) {
        GDEX_ASSERT_TRUE(ds->initialize_ds());
    }
    ds->tick_stream(0.016, false);
    godot::DSStreamDriver *driver = ds->get_stream_driver();
    GDEX_ASSERT_NOT_NULL(static_cast<void *>(driver));

    godot::DSStreamDriver::_debug_reset_shutdown_probe_for_testing();
    driver->_debug_arm_task_gate_for_testing(5000);
    driver->_debug_dispatch_cpu_poll_for_testing(2, 8000);

    godot::Time *time = godot::Time::get_singleton();
    const uint64_t deadline = time != nullptr ? time->get_ticks_usec() + 2000000ULL : 0;
    bool seen = false;
    while (deadline != 0 && time->get_ticks_usec() < deadline) {
        if (godot::DSStreamDriver::_debug_active_execute_tasks_for_testing() > 0) {
            seen = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    GDEX_EXPECT_TRUE(seen);

    bool cache_freed = true;
    bool join_before_cache = false;
    ds_debug_replay_teardown_order(cache_freed, join_before_cache);
    // Assert the invariant, not a crash symptom: with a live worker the
    // teardown slice must join first and must not free the cache.
    GDEX_EXPECT_FALSE(cache_freed);
    GDEX_EXPECT_TRUE(join_before_cache);

    godot::DSStreamDriver::_debug_release_task_gate_for_testing();
    godot::Time *exit_time = godot::Time::get_singleton();
    const uint64_t exit_deadline = exit_time != nullptr ? exit_time->get_ticks_usec() + 4000000ULL : 0;
    bool worker_exited = false;
    while (exit_deadline != 0 && exit_time->get_ticks_usec() < exit_deadline) {
        if (godot::DSStreamDriver::_debug_active_execute_tasks_for_testing() == 0) {
            worker_exited = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    GDEX_EXPECT_TRUE(worker_exited);
    if (worker_exited) {
        ds->_debug_reset_stream_worker_leak_for_testing();
    }
}

// A stream worker that survives the bounded join must not leave the backend
// or DSContext freed under it. The leak latch keeps the decision sticky once
// shutdown_ds() reports a failed join; the clean leg first proves the same
// shutdown path still frees cleanly when no worker leaked.
GDEX_TEST_T(context_lifecycle, shutdown_parks_backend_when_stream_join_times_out,
        TAG_INTEGRATION) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        GDEX_SKIP("DSContext singleton absent.");
    }
    const bool was_initialized = ds->is_initialized();
    if (!was_initialized) {
        GDEX_ASSERT_TRUE(ds->initialize_ds());
    }
    ctx.add_teardown([ds, was_initialized]() {
        godot::Time *t = godot::Time::get_singleton();
        godot::DSStreamDriver::_debug_release_task_gate_for_testing();
        const uint64_t deadline = t != nullptr ? t->get_ticks_usec() + 4000000ULL : 0;
        while (deadline != 0 && t->get_ticks_usec() < deadline &&
                godot::DSStreamDriver::_debug_active_execute_tasks_for_testing() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (ds != nullptr) {
            if (godot::DSStreamDriver::_debug_active_execute_tasks_for_testing() == 0) {
                ds->_debug_reset_stream_worker_leak_for_testing();
            }
            if (was_initialized) {
                if (!ds->is_initialized()) {
                    ds->initialize_ds();
                }
            } else if (ds->is_initialized()) {
                ds->shutdown_ds();
            }
        }
    });

    // Control leg: a clean shutdown with no leaked stream task keeps the
    // abandoned-backend count unchanged and reports a clean drain.
    const int abandoned_before_control = ds->_debug_abandoned_backend_count_for_testing();
    ds->shutdown_ds();
    GDEX_EXPECT_TRUE(ds->was_last_shutdown_clean());
    GDEX_EXPECT_EQ(ds->_debug_abandoned_backend_count_for_testing(), abandoned_before_control);
    GDEX_ASSERT_TRUE(ds->initialize_ds());

    ds->tick_stream(0.016, false);
    godot::DSStreamDriver *driver = ds->get_stream_driver();
    GDEX_ASSERT_NOT_NULL(static_cast<void *>(driver));

    godot::DSStreamDriver::_debug_reset_shutdown_probe_for_testing();
    driver->_debug_arm_task_gate_for_testing(3000);
    driver->_debug_dispatch_cpu_poll_for_testing(2, 8000);

    godot::Time *time = godot::Time::get_singleton();
    const uint64_t deadline = time != nullptr ? time->get_ticks_usec() + 2000000ULL : 0;
    bool seen = false;
    while (deadline != 0 && time->get_ticks_usec() < deadline) {
        if (godot::DSStreamDriver::_debug_active_execute_tasks_for_testing() > 0) {
            seen = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    GDEX_ASSERT_TRUE(seen);

    const int abandoned_before = ds->_debug_abandoned_backend_count_for_testing();
    const int64_t t0 = time != nullptr ? time->get_ticks_msec() : 0;
    ds->shutdown_ds();
    const int64_t elapsed_ms = (time != nullptr ? time->get_ticks_msec() : 0) - t0;

    // Precondition: the worker held the join past its 2 s deadline and the
    // driver reported the payload leak.
    GDEX_EXPECT_TRUE(elapsed_ms >= 1990);
    GDEX_EXPECT_TRUE(godot::DSStreamDriver::_debug_last_shutdown_leaked_for_testing());
    // Invariant: a backend whose stream join failed is parked, never freed,
    // and the failure is published through was_last_shutdown_clean().
    GDEX_EXPECT_EQ(ds->_debug_abandoned_backend_count_for_testing(), abandoned_before + 1);
    GDEX_EXPECT_FALSE(ds->was_last_shutdown_clean());
    GDEX_EXPECT_FALSE(ds->is_initialized());
    GDEX_EXPECT_TRUE(godot::String(ds->get_active_backend_name()) == "None");

    godot::DSStreamDriver::_debug_release_task_gate_for_testing();
    const uint64_t exit_deadline = time != nullptr ? time->get_ticks_usec() + 3000000ULL : 0;
    bool worker_exited = false;
    while (exit_deadline != 0 && time->get_ticks_usec() < exit_deadline) {
        if (godot::DSStreamDriver::_debug_active_execute_tasks_for_testing() == 0) {
            worker_exited = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    GDEX_EXPECT_TRUE(worker_exited);

    // The failed join stays latched across calls and across a later init, so
    // the module-teardown order (join_stream_tasks first, then shutdown_ds
    // with a null driver) cannot lose the failure and free the new backend.
    GDEX_EXPECT_FALSE(ds->join_stream_tasks());
    GDEX_ASSERT_TRUE(ds->initialize_ds());
    const int abandoned_before_latched_shutdown = ds->_debug_abandoned_backend_count_for_testing();
    ds->shutdown_ds();
    GDEX_EXPECT_EQ(ds->_debug_abandoned_backend_count_for_testing(), abandoned_before_latched_shutdown + 1);
    GDEX_EXPECT_FALSE(ds->was_last_shutdown_clean());
    GDEX_EXPECT_FALSE(ds->is_initialized());
#else
    (void)ctx;
    GDEX_SKIP("The stream task gate seam is compiled out of release builds.");
#endif
}

GDEX_TEST_T(context_lifecycle, unified_codec_tiers_respect_lifecycle, TAG_UNIT) {
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        (void)ctx;
        GDEX_SKIP("DSContext singleton unavailable.");
    }
    const bool was_initialized = ds->is_initialized();
    ctx.add_teardown([ds, was_initialized]() {
        if (was_initialized) {
            if (!ds->is_initialized()) {
                (void)ds->initialize_ds();
            }
        } else if (ds->is_initialized()) {
            ds->shutdown_ds();
        }
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
        ds->_debug_set_zstd_support_tier_override_for_testing(-1);
#endif
    });
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
    ds->_debug_set_zstd_support_tier_override_for_testing(-1);
#endif
    if (ds->is_initialized()) {
        ds->shutdown_ds();
    }
    GDEX_EXPECT_FALSE(ds->is_initialized());
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_NONE), 0);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_GDEFLATE), 0);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_ZSTD), 0);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(99), 0);
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_NONE));
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_GDEFLATE));
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_ZSTD));
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(99));
    const godot::Dictionary cap = ds->get_capability_report();
    const godot::Dictionary codecs = cap.get("codecs", godot::Dictionary());
    GDEX_ASSERT_TRUE(codecs.has("gdeflate"));
    GDEX_ASSERT_TRUE(codecs.has("zstd"));
    const godot::Dictionary gdeflate = codecs.get("gdeflate", godot::Dictionary());
    const godot::Dictionary zstd = codecs.get("zstd", godot::Dictionary());
    GDEX_EXPECT_EQ(static_cast<int64_t>(gdeflate.get("tier", -1)), 0);
    GDEX_EXPECT_EQ(static_cast<int64_t>(zstd.get("tier", -1)), 0);
    GDEX_EXPECT_STR_EQ(godot::String(gdeflate.get("label", "")), godot::String("NONE"));
    GDEX_EXPECT_STR_EQ(godot::String(zstd.get("label", "")), godot::String("NONE"));
    GDEX_EXPECT_FALSE(static_cast<bool>(gdeflate.get("gpu_available", true)));
    GDEX_EXPECT_FALSE(static_cast<bool>(zstd.get("gpu_available", true)));
    GDEX_EXPECT_FALSE(static_cast<bool>(gdeflate.get("enabled", true)));
    GDEX_EXPECT_FALSE(static_cast<bool>(zstd.get("enabled", true)));
    GDEX_EXPECT_STR_EQ(godot::String(gdeflate.get("queue_type", "")), godot::String("none"));
    GDEX_EXPECT_STR_EQ(godot::String(zstd.get("queue_type", "")), godot::String("none"));
}

GDEX_TEST_T(context_lifecycle, unified_codec_tiers_override_and_per_codec_gate, TAG_UNIT) {
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
    (void)ctx;
    GDEX_SKIP("The Zstd tier override seam is compiled out of release builds.");
#else
    godot::DSContext *ds = godot::DSContext::get_singleton();
    if (ds == nullptr) {
        (void)ctx;
        GDEX_SKIP("DSContext singleton unavailable.");
    }
    if (!ds->is_initialized()) {
        GDEX_ASSERT_TRUE(ds->initialize_ds());
    }
    ctx.add_teardown([ds]() { ds->_debug_set_zstd_support_tier_override_for_testing(-1); });
    godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
    GDEX_ASSERT_TRUE(ps != nullptr);
    const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
    const bool had_gate = ps->has_setting(gate_key);
    const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
    const bool prev_disable = ds->get_disable_gpu_decompression();
    ctx.add_teardown([ds, ps, gate_key, had_gate, prev_gate, prev_disable]() {
        if (ps != nullptr) {
            if (had_gate) {
                ps->set_setting(gate_key, prev_gate);
            } else {
                ps->clear(gate_key);
            }
        }
        ds->set_disable_gpu_decompression(prev_disable);
    });
    ps->set_setting(gate_key, true);
    ds->set_disable_gpu_decompression(false);
    ds->_debug_set_zstd_support_tier_override_for_testing(-1);
    const int gdeflate_tier = ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_GDEFLATE);
    const bool gdeflate_enabled = ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_GDEFLATE);

    ds->_debug_set_zstd_support_tier_override_for_testing(2);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_ZSTD), 2);
    // The override applies only to ZSTD.
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_GDEFLATE), gdeflate_tier);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_NONE), 0);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(99), 0);
    GDEX_EXPECT_TRUE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_ZSTD));

    godot::Dictionary cap = ds->get_capability_report();
    godot::Dictionary codecs = cap.get("codecs", godot::Dictionary());
    godot::Dictionary zstd = codecs.get("zstd", godot::Dictionary());
    GDEX_EXPECT_EQ(static_cast<int64_t>(zstd.get("tier", -1)), 2);
    GDEX_EXPECT_STR_EQ(godot::String(zstd.get("label", "")), godot::String("GPU_FALLBACK"));
    GDEX_EXPECT_TRUE(static_cast<bool>(zstd.get("gpu_available", false)));
    GDEX_EXPECT_TRUE(static_cast<bool>(zstd.get("enabled", false)));

    // Capability tier ignores the global disable toggle; enabled state follows it.
    ds->set_disable_gpu_decompression(true);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_ZSTD), 2);
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_ZSTD));
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_GDEFLATE));
    cap = ds->get_capability_report();
    codecs = cap.get("codecs", godot::Dictionary());
    zstd = codecs.get("zstd", godot::Dictionary());
    GDEX_EXPECT_EQ(static_cast<int64_t>(zstd.get("tier", -1)), 2);
    GDEX_EXPECT_FALSE(static_cast<bool>(zstd.get("enabled", true)));
    ds->set_disable_gpu_decompression(false);

    // The Zstd setting gates only Zstd; GDeflate enable state is unaffected.
    ps->set_setting(gate_key, false);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_ZSTD), 2);
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_ZSTD));
    GDEX_EXPECT_EQ(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_GDEFLATE), gdeflate_enabled);
    ps->set_setting(gate_key, true);
    GDEX_EXPECT_TRUE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_ZSTD));

    // Gate decoupling: a GPU-capable Zstd tier enables Zstd even where GDeflate
    // is unavailable (fallback) or not GPU-capable, while legacy remains GDeflate-only.
    if (gdeflate_tier < 2) {
        GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_GDEFLATE));
        GDEX_EXPECT_TRUE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_ZSTD));
        GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled());
    }

    ds->_debug_set_zstd_support_tier_override_for_testing(1);
    GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_ZSTD), 1);
    GDEX_EXPECT_FALSE(ds->is_gpu_decompression_enabled_for(godot::DSRequest::COMPRESSION_ZSTD));
    cap = ds->get_capability_report();
    codecs = cap.get("codecs", godot::Dictionary());
    zstd = codecs.get("zstd", godot::Dictionary());
    GDEX_EXPECT_EQ(static_cast<int64_t>(zstd.get("tier", -1)), 1);
    GDEX_EXPECT_STR_EQ(godot::String(zstd.get("label", "")), godot::String("CPU_FALLBACK"));
    GDEX_EXPECT_FALSE(static_cast<bool>(zstd.get("gpu_available", true)));
    GDEX_EXPECT_FALSE(static_cast<bool>(zstd.get("enabled", true)));
#endif
}

