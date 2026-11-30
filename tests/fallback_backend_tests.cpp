#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "core/ds_profiler.h"
#include "platform/fallback/ds_fallback_backend.h"
#include "compression/gdeflate_compressor.h"
#include "compression/zstd_codec.h"
#include "integration/ds_texture_pipeline_common.h"

#include <chrono>
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/json.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/time.hpp>

// FallbackBackend: pre-allocation guards in process_request(), plus the lifetime
// of the per-worker input handle cache.
//
// The soft-decompress path sizes its destination from the request's declared
// uncompressed_size. Nothing bounded that value or checked the payload's
// TileStream header first, so a hostile size allocated before any validation
// and a truncated tile table was only rejected after the allocation. Each guard
// case asserts on the destination buffer's size because the return status alone
// cannot distinguish "rejected up front" from "allocated, then failed in the
// codec". Those cases are driven through the public entry points: enqueue_request()
// moves the request to SUBMITTED and submit_batch() processes it inline on this
// thread, so no thread, device or DSContext singleton is involved.
//
// fallback_file_cache uses submit_async() and a real worker pool instead. A
// worker that keeps an input handle after its batch drains locks the archive
// against replacement and can serve a stale handle to a later batch; the case
// asserts both that no handle survives a drain and that the archive stays usable.

namespace {

constexpr int64_t kTileSize = 65536; // GDeflate::kDefaultTileSize
constexpr uint32_t kCapPlusOne = 512u * 1024u * 1024u + 1u; // DSTEX_MAX_TOTAL_BYTES + 1

godot::PackedByteArray make_stream_header(uint32_t p_tiles, uint32_t p_last_tile_size) {
    godot::PackedByteArray header;
    header.resize(8);
    header.encode_u8(0, 4); // GDeflate::kGDeflateId
    header.encode_u8(1, 4 ^ 0xff); // magic
    header.encode_u16(2, static_cast<uint16_t>(p_tiles));
    header.encode_u32(4, 1u | (p_last_tile_size << 2)); // tileSizeIdx = 1, lastTileSize
    return header;
}

bool write_bytes(const char *p_path, const godot::PackedByteArray &p_payload) {
    godot::Ref<godot::FileAccess> out =
            godot::FileAccess::open(godot::String(p_path), godot::FileAccess::WRITE);
    if (out.is_null() || !out->is_open()) {
        return false;
    }
    out->store_buffer(p_payload);
    const bool ok = out->get_error() == godot::OK;
    out->close();
    return ok;
}

void remove_file(const char *p_path) {
    godot::Ref<godot::DirAccess> dir = godot::DirAccess::open("user://");
    if (dir.is_valid()) {
        (void)dir->remove(godot::String(p_path));
    }
}

godot::Ref<godot::DSRequest> make_gdeflate_request(const char *p_path, uint32_t p_read_size,
        uint32_t p_uncompressed_size) {
    godot::Ref<godot::DSRequest> req;
    req.instantiate();
    req->set_file_path(godot::String(p_path));
    req->set_offset(0);
    req->set_size(static_cast<int64_t>(p_read_size));
    req->set_uncompressed_size(static_cast<int64_t>(p_uncompressed_size));
    req->set_compression_format(godot::DSRequest::COMPRESSION_GDEFLATE);
    return req;
}

godot::Error remove_file_result(const char *p_path) {
    godot::Ref<godot::DirAccess> dir = godot::DirAccess::open("user://");
    if (dir.is_null()) {
        return godot::ERR_CANT_OPEN;
    }
    return dir->remove(godot::String(p_path));
}

godot::Ref<godot::DSRequest> make_raw_request(const char *p_path, int64_t p_offset, int64_t p_size) {
    godot::Ref<godot::DSRequest> req;
    req.instantiate();
    req->set_file_path(godot::String(p_path));
    req->set_offset(static_cast<uint64_t>(p_offset));
    req->set_size(p_size);
    req->set_compression_format(godot::DSRequest::COMPRESSION_NONE);
    return req;
}

bool wait_for_fallback_drain(godot::FallbackBackend &p_backend, int64_t p_timeout_ms) {
    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() +
            static_cast<uint64_t>(p_timeout_ms);
    while (!p_backend.is_batch_complete()) {
        if (godot::Time::get_singleton()->get_ticks_msec() >= deadline) {
            return false;
        }
        godot::OS::get_singleton()->delay_msec(2);
    }
    return true;
}

} // namespace

// The on-disk codec enum and the request codec enum are distinct. Keep the
// mapping explicit so a new container codec cannot silently become NONE.
GDEX_TEST_T(zstd_mapping, compression_format_maps_to_request_format, TAG_UNIT) {
    using godot::DSCompressionFormat;
    using godot::DSRequest;
    using godot::dsgd_texture_pipeline::ds_compression_to_request_format;
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds_compression_to_request_format(DSCompressionFormat::NONE)),
            static_cast<int64_t>(DSRequest::COMPRESSION_NONE));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds_compression_to_request_format(DSCompressionFormat::GDEFLATE)),
            static_cast<int64_t>(DSRequest::COMPRESSION_GDEFLATE));
    GDEX_EXPECT_EQ(static_cast<int64_t>(ds_compression_to_request_format(DSCompressionFormat::ZSTD)),
            static_cast<int64_t>(DSRequest::COMPRESSION_ZSTD));
}

// Declared size above the 512 MiB container cap. The header itself claims the
// cap (8192 tiles of 65536 bytes), so only the cap predicate can reject it.
GDEX_TEST_T(fallback_gdeflate_guard, hostile_uncompressed_size_rejected_before_resize,
        TAG_UNIT) {
    const char *kPath = "user://gdextest_fallback_cap.bin";
    const godot::PackedByteArray payload = make_stream_header(8192, 0);
    GDEX_ASSERT_TRUE(write_bytes(kPath, payload));
    ctx.add_teardown([kPath]() { remove_file(kPath); });

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req =
            make_gdeflate_request(kPath, static_cast<uint32_t>(payload.size()), kCapPlusOne);
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
    // The closure assert: nothing may be sized from a value that was not bounded
    // first. At HEAD this is 536870913 (the 512 MiB allocation).
    GDEX_EXPECT_EQ(req->get_destination_buffer_ref().size(), static_cast<int64_t>(0));
    GDEX_EXPECT_TRUE(req->get_error_message().find("512 MiB") != -1);
}

// Under the cap, so only the stream predicate can reject it: a header that
// declares one 64 KiB tile but ships no tile table at all.
GDEX_TEST_T(fallback_gdeflate_guard, truncated_tile_table_rejected_before_resize,
        TAG_UNIT) {
    const char *kPath = "user://gdextest_fallback_truncated.bin";
    const godot::PackedByteArray payload = make_stream_header(1, 0);
    GDEX_ASSERT_TRUE(write_bytes(kPath, payload));
    ctx.add_teardown([kPath]() { remove_file(kPath); });

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_gdeflate_request(
            kPath, static_cast<uint32_t>(payload.size()), static_cast<uint32_t>(kTileSize));
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
    GDEX_EXPECT_EQ(req->get_destination_buffer_ref().size(), static_cast<int64_t>(0));
    GDEX_EXPECT_TRUE(req->get_error_message().find("Invalid GDeflate stream") != -1);
}

// Stream and request disagree about the output size (64 KiB header, 128 KiB
// declared). The codec rejects this too, but only after the destination exists.
GDEX_TEST_T(fallback_gdeflate_guard, stream_size_mismatch_rejected_before_resize,
        TAG_UNIT) {
    const char *kPath = "user://gdextest_fallback_mismatch.bin";
    const godot::PackedByteArray payload = make_stream_header(1, 0);
    GDEX_ASSERT_TRUE(write_bytes(kPath, payload));
    ctx.add_teardown([kPath]() { remove_file(kPath); });

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_gdeflate_request(
            kPath, static_cast<uint32_t>(payload.size()), static_cast<uint32_t>(kTileSize * 2));
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
    GDEX_EXPECT_EQ(req->get_destination_buffer_ref().size(), static_cast<int64_t>(0));
    GDEX_EXPECT_TRUE(req->get_error_message().find("Invalid GDeflate stream") != -1);
}

// Anti-over-tightening: a stream the shipped encoder produces must still
// decompress through the fallback. Guards against a predicate that rejects
// everything and makes the three cases above pass for the wrong reason.
GDEX_TEST_T(fallback_gdeflate_guard, legal_stream_still_decompresses, TAG_UNIT) {
    godot::PackedByteArray original;
    original.resize(kTileSize);
    for (int64_t i = 0; i < original.size(); i++) {
        original[i] = static_cast<uint8_t>((i * 17 + 5) % 256);
    }

    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    const godot::PackedByteArray compressed = compressor->compress(original, 6);
    GDEX_ASSERT_TRUE(compressed.size() > 0);

    const char *kPath = "user://gdextest_fallback_legal.bin";
    GDEX_ASSERT_TRUE(write_bytes(kPath, compressed));
    ctx.add_teardown([kPath]() { remove_file(kPath); });

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_gdeflate_request(
            kPath, static_cast<uint32_t>(compressed.size()), static_cast<uint32_t>(kTileSize));
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
    GDEX_EXPECT_EQ(req->get_destination_buffer_ref().size(), kTileSize);
    GDEX_EXPECT_TRUE(req->get_destination_buffer_ref() == original);
}

#if defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
namespace {

godot::Ref<godot::DSRequest> make_zstd_request(const char *p_path, int64_t p_size,
        int64_t p_uncompressed_size) {
    godot::Ref<godot::DSRequest> req;
    req.instantiate();
    req->set_file_path(godot::String(p_path));
    req->set_offset(0);
    req->set_size(p_size);
    req->set_uncompressed_size(p_uncompressed_size);
    req->set_compression_format(godot::DSRequest::COMPRESSION_ZSTD);
    return req;
}

godot::PackedByteArray make_zstd_compressible_payload(int64_t p_size) {
    godot::PackedByteArray original;
    original.resize(p_size);
    for (int64_t i = 0; i < p_size; i++) {
        original[i] = static_cast<uint8_t>((i / 97) % 11);
    }
    return original;
}

} // namespace

// Zstd is decoded by the software fallback with the same synchronous entry
// points as GDeflate. This is the anti-over-tightening control leg.
GDEX_TEST_T(fallback_zstd, legal_frame_decompresses, TAG_UNIT) {
    const int64_t kSize = kTileSize;
    const godot::PackedByteArray original = make_zstd_compressible_payload(kSize);
    godot::PackedByteArray compressed;
    GDEX_ASSERT_EQ(static_cast<int64_t>(godot::zstd_codec::compress(original.ptr(),
                    static_cast<size_t>(kSize), 3, compressed)),
            static_cast<int64_t>(godot::OK));

    const char *kPath = "user://gdextest_fallback_zstd_legal.bin";
    GDEX_ASSERT_TRUE(write_bytes(kPath, compressed));
    ctx.add_teardown([kPath]() { remove_file(kPath); });

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_zstd_request(kPath, compressed.size(), kSize);
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
    GDEX_EXPECT_EQ(req->get_destination_buffer_ref().size(), kSize);
    GDEX_EXPECT_TRUE(req->get_destination_buffer_ref() == original);
}

// Declared output above the container cap must be rejected before resize.
GDEX_TEST_T(fallback_zstd, hostile_size_rejected_before_resize, TAG_UNIT) {
    const char *kPath = "user://gdextest_fallback_zstd_cap.bin";
    const godot::PackedByteArray payload = make_zstd_compressible_payload(256);
    GDEX_ASSERT_TRUE(write_bytes(kPath, payload));
    ctx.add_teardown([kPath]() { remove_file(kPath); });

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_zstd_request(kPath, payload.size(), static_cast<int64_t>(kCapPlusOne));
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
    GDEX_EXPECT_EQ(req->get_destination_buffer_ref().size(), static_cast<int64_t>(0));
    GDEX_EXPECT_TRUE(req->get_error_message().find("512 MiB") != -1);
}

// A payload that is not a Zstd frame must fail before any allocation.
GDEX_TEST_T(fallback_zstd, corrupt_frame_rejected_before_resize, TAG_UNIT) {
    const char *kPath = "user://gdextest_fallback_zstd_corrupt.bin";
    godot::PackedByteArray payload;
    payload.resize(32);
    for (int64_t i = 0; i < payload.size(); i++) {
        payload[i] = 0xff;
    }
    GDEX_ASSERT_TRUE(write_bytes(kPath, payload));
    ctx.add_teardown([kPath]() { remove_file(kPath); });

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_zstd_request(kPath, payload.size(), kTileSize);
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
    GDEX_EXPECT_EQ(req->get_destination_buffer_ref().size(), static_cast<int64_t>(0));
    GDEX_EXPECT_TRUE(req->get_error_message().find("bad frame magic") != -1);
}
#endif

// A cached input handle must not outlive the batch that opened it. The control
// leg proves the delete probe succeeds with no cache outstanding; the batch leg
// populates the cache, then asserts the count settles to zero, the file is
// replaceable while the backend is alive, and a later batch reads the
// replacement bytes.
GDEX_TEST_T(fallback_file_cache, input_handle_released_when_batch_drains, TAG_INTEGRATION) {
    const char *kPath = "user://gdextest_fallback_cache.bin";
    godot::PackedByteArray first;
    first.resize(4096);
    for (int64_t i = 0; i < first.size(); i++) {
        first[i] = static_cast<uint8_t>((i * 31 + 7) % 251);
    }
    godot::PackedByteArray second = first;
    for (int64_t i = 0; i < second.size(); i++) {
        second[i] = static_cast<uint8_t>(255 - first[i]);
    }

    ctx.add_teardown([kPath]() { remove_file(kPath); });

    // Control: the probe works before any handle is cached.
    GDEX_ASSERT_TRUE(write_bytes(kPath, first));
    GDEX_EXPECT_EQ(static_cast<int64_t>(remove_file_result(kPath)),
            static_cast<int64_t>(godot::OK));
    GDEX_ASSERT_TRUE(write_bytes(kPath, first));

    godot::FallbackBackend backend;
    GDEX_ASSERT_TRUE(backend.initialize());
    GDEX_EXPECT_EQ(static_cast<int64_t>(backend._get_cached_file_handle_count_for_testing()),
            static_cast<int64_t>(0));

    // Exercise the cache: two requests for the same path in one async batch.
    godot::Ref<godot::DSRequest> r1 = make_raw_request(kPath, 0, 4096);
    godot::Ref<godot::DSRequest> r2 = make_raw_request(kPath, 0, 4096);
    GDEX_ASSERT_TRUE(backend.enqueue_request(r1));
    GDEX_ASSERT_TRUE(backend.enqueue_request(r2));
    GDEX_ASSERT_TRUE(backend.submit_async());
    GDEX_ASSERT_TRUE(wait_for_fallback_drain(backend, 5000));
    GDEX_EXPECT_EQ(static_cast<int64_t>(r1->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
    GDEX_EXPECT_TRUE(r1->get_destination_buffer_ref() == first);
    GDEX_EXPECT_EQ(static_cast<int64_t>(r2->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
    GDEX_EXPECT_TRUE(r2->get_destination_buffer_ref() == first);
    GDEX_EXPECT_TRUE(backend._get_cached_file_handle_inserts_for_testing() > 0);

    // The clear runs outside batch_mutex, so allow a scheduling window after
    // completion before asserting that an idle worker holds nothing.
    const uint64_t settle_deadline = godot::Time::get_singleton()->get_ticks_msec() + 2000;
    while (backend._get_cached_file_handle_count_for_testing() != 0 &&
            godot::Time::get_singleton()->get_ticks_msec() < settle_deadline) {
        godot::OS::get_singleton()->delay_msec(2);
    }
    GDEX_EXPECT_EQ(static_cast<int64_t>(backend._get_cached_file_handle_count_for_testing()),
            static_cast<int64_t>(0));

    // The archive must be replaceable while the backend stays alive.
    GDEX_EXPECT_EQ(static_cast<int64_t>(remove_file_result(kPath)),
            static_cast<int64_t>(godot::OK));
    GDEX_ASSERT_TRUE(write_bytes(kPath, second));

    // A later batch must open the path as it is on disk now, not reuse the
    // handle the previous batch held.
    godot::Ref<godot::DSRequest> r3 = make_raw_request(kPath, 0, 4096);
    GDEX_ASSERT_TRUE(backend.enqueue_request(r3));
    GDEX_ASSERT_TRUE(backend.submit_async());
    GDEX_ASSERT_TRUE(wait_for_fallback_drain(backend, 5000));
    GDEX_EXPECT_EQ(static_cast<int64_t>(r3->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
    GDEX_EXPECT_TRUE(r3->get_destination_buffer_ref() == second);
    GDEX_EXPECT_TRUE(r3->get_destination_buffer_ref() != first);
}

// FallbackBackend must feed DSProfiler the same completed-batch fields the
// Win32Backend feeds it, so the benchmark's "DS Batch (MiB/s)" column is not
// blank for Mode 3. The batch is async because that is the path the paced
// gameplay streaming benchmark exercises.
GDEX_TEST_T(fallback_profiler, batch_metrics_reported_on_async_completion, TAG_INTEGRATION) {
    const char *kPath = "user://gdextest_fallback_profiler.bin";
    godot::PackedByteArray payload;
    payload.resize(4096);
    for (int64_t i = 0; i < payload.size(); i++) {
        payload[i] = static_cast<uint8_t>((i * 13 + 29) % 251);
    }
    ctx.add_teardown([kPath]() { remove_file(kPath); });
    GDEX_ASSERT_TRUE(write_bytes(kPath, payload));

    godot::DSProfiler *profiler = godot::DSProfiler::get_singleton();
    GDEX_ASSERT_TRUE(profiler != nullptr);
    // get_last_result() builds a fresh Ref on every call, so the history length
    // (not object identity) is the reliable "a new sample was published" signal.
    const int64_t history_before = profiler->get_result_history().size();

    godot::FallbackBackend backend;
    GDEX_ASSERT_TRUE(backend.initialize());
    godot::Ref<godot::DSRequest> r1 = make_raw_request(kPath, 0, 4096);
    godot::Ref<godot::DSRequest> r2 = make_raw_request(kPath, 0, 4096);
    GDEX_ASSERT_TRUE(backend.enqueue_request(r1));
    GDEX_ASSERT_TRUE(backend.enqueue_request(r2));
    GDEX_ASSERT_TRUE(backend.submit_async());
    GDEX_ASSERT_TRUE(wait_for_fallback_drain(backend, 5000));
    GDEX_EXPECT_EQ(static_cast<int64_t>(r1->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
    GDEX_EXPECT_EQ(static_cast<int64_t>(r2->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));

    // Allow the reporting worker to publish its sample after the drain flips.
    const uint64_t deadline = godot::Time::get_singleton()->get_ticks_msec() + 2000;
    while (profiler->get_result_history().size() == history_before &&
            godot::Time::get_singleton()->get_ticks_msec() < deadline) {
        godot::OS::get_singleton()->delay_msec(2);
    }
    GDEX_ASSERT_TRUE(profiler->get_result_history().size() > history_before);
    const godot::Ref<godot::DSProfilerResult> after = profiler->get_last_result();
    GDEX_ASSERT_TRUE(after.is_valid());
    GDEX_EXPECT_EQ(after->get_compressed_bytes_read(), static_cast<int64_t>(8192));
    GDEX_EXPECT_EQ(after->get_uncompressed_bytes_produced(), static_cast<int64_t>(8192));
    GDEX_EXPECT_EQ(after->get_request_count(), 2);
    GDEX_EXPECT_TRUE(after->get_physical_read_duration_usec() > 0);
    GDEX_EXPECT_TRUE(after->get_start_time_usec() > 0);
    GDEX_EXPECT_TRUE(after->get_end_time_usec() >= after->get_start_time_usec());
    GDEX_EXPECT_EQ(after->get_error_state(), 0);
}

// A staged request is claimed into SUBMITTED and parked in pending_requests.
// Workers only drain request_queue, so shutdown must fail it before clearing
// the staging container; otherwise a holder of the Ref never converges.
GDEX_TEST_T(fallback_shutdown, staged_request_failed_on_shutdown, TAG_UNIT) {
    const char *kPath = "user://gdextest_fallback_shutdown.bin";
    ctx.add_teardown([kPath]() { remove_file(kPath); });
    GDEX_ASSERT_TRUE(write_bytes(kPath, make_stream_header(0, 0)));

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_raw_request(kPath, 0, 8);
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_SUBMITTED));

    backend.shutdown();

    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()),
            static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
    GDEX_EXPECT_TRUE(req->get_error_message().find("shut down") != -1);
    GDEX_EXPECT_TRUE(backend.is_batch_complete());
}

// Control of the same shape: a request that was actually submitted reaches a
// terminal state, and shutdown must not overwrite that result. This catches an
// unguarded fail-everything loop as well as proving the healthy leg exists.
GDEX_TEST_T(fallback_shutdown, submitted_request_result_survives_shutdown, TAG_UNIT) {
    const char *kPath = "user://gdextest_fallback_shutdown_control.bin";
    ctx.add_teardown([kPath]() { remove_file(kPath); });
    GDEX_ASSERT_TRUE(write_bytes(kPath, make_stream_header(0, 0)));

    godot::FallbackBackend backend;
    godot::Ref<godot::DSRequest> req = make_raw_request(kPath, 0, 8);
    GDEX_ASSERT_TRUE(backend.enqueue_request(req));
    backend.submit_batch();

    const int64_t terminal = static_cast<int64_t>(req->get_status());
    GDEX_ASSERT_TRUE(terminal == static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED) ||
            terminal == static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
    backend.shutdown();
    GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()), terminal);
}

namespace {

struct BenchItem {
    godot::String paths[3];
    int64_t payload_sizes[3] = { 0, 0, 0 };
    int64_t original_size = 0;
};

} // namespace

// Focused release-mode codec throughput benchmark. Uses hand-built fixtures so
// it does not depend on the exporter (Step 5) or the game harness. Skips when
// the fixtures are absent, so it is safe in any checkout.
GDEX_TEST_T(codec_bench_release, fallback_decode_throughput, TAG_INTEGRATION | TAG_SLOW) {
    const godot::String manifest_path = "<redacted-absolute-fixture-path>/release_fixtures/manifest.jsonl";
    godot::Ref<godot::FileAccess> manifest = godot::FileAccess::open(manifest_path, godot::FileAccess::READ);
    if (manifest.is_null()) {
        GDEX_SKIP("release benchmark fixtures are not present");
        return;
    }

    std::vector<BenchItem> items;
    while (!manifest->eof_reached()) {
        const godot::String line = manifest->get_line();
        if (line.strip_edges().is_empty()) {
            continue;
        }
        godot::Ref<godot::JSON> parser;
        parser.instantiate();
        if (parser->parse(line) != godot::OK) {
            continue;
        }
        const godot::Dictionary row = parser->get_data();
        BenchItem item;
        item.paths[0] = static_cast<godot::String>(row["raw"]);
        item.paths[1] = static_cast<godot::String>(row["gdef"]);
        item.paths[2] = static_cast<godot::String>(row["zstd"]);
        item.original_size = static_cast<int64_t>(row["size"]);
        item.payload_sizes[0] = godot::FileAccess::get_size(item.paths[0]);
        item.payload_sizes[1] = godot::FileAccess::get_size(item.paths[1]);
        item.payload_sizes[2] = godot::FileAccess::get_size(item.paths[2]);
        if (item.original_size <= 0 || item.payload_sizes[0] <= 0 ||
                item.payload_sizes[1] <= 0 || item.payload_sizes[2] <= 0) {
            continue;
        }
        items.push_back(item);
    }
    manifest->close();
    if (items.empty()) {
        GDEX_SKIP("release benchmark fixtures are empty");
        return;
    }

    const godot::DSRequest::CompressionFormat formats[3] = {
        godot::DSRequest::COMPRESSION_NONE,
        godot::DSRequest::COMPRESSION_GDEFLATE,
        godot::DSRequest::COMPRESSION_ZSTD,
    };
    const char *names[3] = { "raw", "gdeflate_l3", "zstd_l3" };

    for (int codec = 0; codec < 3; ++codec) {
        int64_t total_payload = 0;
        int64_t total_original = 0;
        for (const BenchItem &item : items) {
            total_payload += item.payload_sizes[codec];
            total_original += item.original_size;
        }

        double best_sync_ms = 1e18;
        for (int rep = 0; rep < 3; ++rep) {
            godot::FallbackBackend backend;
            const auto start = std::chrono::steady_clock::now();
            bool ok = true;
            for (const BenchItem &item : items) {
                godot::Ref<godot::DSRequest> req;
                req.instantiate();
                req->set_file_path(item.paths[codec]);
                req->set_size(item.payload_sizes[codec]);
                req->set_uncompressed_size(item.original_size);
                req->set_compression_format(formats[codec]);
                if (!backend.enqueue_request(req)) {
                    ok = false;
                    break;
                }
                backend.submit_batch();
                if (req->get_status() != godot::DSRequest::STATUS_COMPLETED) {
                    ok = false;
                    break;
                }
            }
            const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count();
            if (ok) {
                best_sync_ms = std::min(best_sync_ms, ms);
            }
        }

        double best_async_ms = 1e18;
        for (int rep = 0; rep < 3; ++rep) {
            godot::FallbackBackend backend;
            if (!backend.initialize()) {
                break;
            }
            std::vector<godot::Ref<godot::DSRequest>> requests;
            for (const BenchItem &item : items) {
                godot::Ref<godot::DSRequest> req;
                req.instantiate();
                req->set_file_path(item.paths[codec]);
                req->set_size(item.payload_sizes[codec]);
                req->set_uncompressed_size(item.original_size);
                req->set_compression_format(formats[codec]);
                if (!backend.enqueue_request(req)) {
                    break;
                }
                requests.push_back(req);
            }
            if (static_cast<int>(requests.size()) != static_cast<int>(items.size())) {
                break;
            }
            const auto start = std::chrono::steady_clock::now();
            const bool submitted = backend.submit_async();
            const bool drained = submitted && wait_for_fallback_drain(backend, 10000);
            const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count();
            bool ok = drained;
            for (const godot::Ref<godot::DSRequest> &req : requests) {
                ok = ok && req->get_status() == godot::DSRequest::STATUS_COMPLETED;
            }
            if (ok) {
                best_async_ms = std::min(best_async_ms, ms);
            }
        }

        godot::UtilityFunctions::print("[CODEC_BENCH_RELEASE] ", names[codec],
                " count=", static_cast<int64_t>(items.size()),
                " payload=", total_payload, " original=", total_original,
                " sync_ms=", best_sync_ms,
                " sync_MBps=", (best_sync_ms > 0 ? static_cast<double>(total_original) / best_sync_ms / 1024.0 : 0.0),
                " async_ms=", best_async_ms,
                " async_MBps=", (best_async_ms > 0 ? static_cast<double>(total_original) / best_async_ms / 1024.0 : 0.0));
    }
}

// Single-thread export encode benchmark. Fixture-gated so it is safe in any
// checkout. Measures raw encode cost for GDeflate and Zstd, no thread pool.
GDEX_TEST_T(encoding_bench, single_thread_gdeflate_vs_zstd, TAG_INTEGRATION | TAG_SLOW) {
    const godot::String manifest_path = "<redacted-absolute-fixture-path>/release_fixtures/manifest.jsonl";
    godot::Ref<godot::FileAccess> manifest = godot::FileAccess::open(manifest_path, godot::FileAccess::READ);
    if (manifest.is_null()) {
        GDEX_SKIP("encode benchmark fixtures are not present");
        return;
    }
    std::vector<godot::PackedByteArray> footprints;
    while (!manifest->eof_reached()) {
        const godot::String line = manifest->get_line();
        if (line.strip_edges().is_empty()) {
            continue;
        }
        godot::Ref<godot::JSON> parser;
        parser.instantiate();
        if (parser->parse(line) != godot::OK) {
            continue;
        }
        const godot::Dictionary row = parser->get_data();
        footprints.push_back(godot::FileAccess::get_file_as_bytes(static_cast<godot::String>(row["raw"])));
    }
    manifest->close();
    if (footprints.empty()) {
        GDEX_SKIP("encode benchmark fixtures are empty");
        return;
    }

    int64_t total_original = 0;
    for (const godot::PackedByteArray &footprint : footprints) {
        total_original += footprint.size();
    }

    godot::Ref<godot::GDeflateCompressor> gdeflate;
    gdeflate.instantiate();
    godot::String report;
    for (int codec = 0; codec < 2; ++codec) {
        const char *name = codec == 0 ? "gdeflate_l3" : "zstd_l3";
        double best_us = 1e18;
        int64_t total_encoded = 0;
        for (int rep = 0; rep < 3; ++rep) {
            const auto start = std::chrono::steady_clock::now();
            int64_t encoded_bytes = 0;
            bool ok = true;
            for (const godot::PackedByteArray &footprint : footprints) {
                if (codec == 0) {
                    const godot::PackedByteArray out = gdeflate->compress(footprint, 3);
                    if (out.is_empty()) {
                        ok = false;
                        break;
                    }
                    encoded_bytes += out.size();
                } else {
#if defined(DSGD_ENABLE_ZSTD_COMPRESSOR)
                    godot::PackedByteArray out;
                    const godot::Error err = godot::zstd_codec::compress(footprint.ptr(),
                            static_cast<size_t>(footprint.size()), 3, out);
                    if (err != godot::OK || out.is_empty()) {
                        ok = false;
                        break;
                    }
                    encoded_bytes += out.size();
#else
                    ok = false;
                    break;
#endif
                }
            }
            const double us = std::chrono::duration<double, std::micro>(
                    std::chrono::steady_clock::now() - start).count();
            if (ok) {
                best_us = std::min(best_us, us);
                total_encoded = encoded_bytes;
            }
        }
        const double mib_s = best_us > 0 ? static_cast<double>(total_original) / best_us : 0.0;
        const godot::String line = godot::String("[ENCODE_BENCH] ") + name +
                " count=" + godot::String::num_int64(footprints.size()) +
                " original=" + godot::String::num_int64(total_original) +
                " encoded=" + godot::String::num_int64(total_encoded) +
                " best_us=" + godot::String::num_int64(static_cast<int64_t>(best_us)) +
                " MiB_s=" + godot::String::num_real(mib_s);
        godot::UtilityFunctions::print(line);
        report += line + godot::String("\n");
    }
    godot::Ref<godot::FileAccess> result = godot::FileAccess::open(
            "<redacted-absolute-fixture-path>/encode_results.txt",
            godot::FileAccess::WRITE);
    if (result.is_valid()) {
        result->store_string(report);
        result->close();
    }
}
