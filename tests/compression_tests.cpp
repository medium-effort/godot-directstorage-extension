#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "compression/gdeflate_compressor.h"
#include "compression/gdeflate_decompressor.h"
#include "compression/gdeflate_parallel.h"
#include "compression/zstd_codec.h"
#include "core/ds_cpu_budget.h"
#include "GDeflate.h"
#include "gdextest/strings.h"
#include "zstd.h" // thirdparty/zstd, on the SCons CPPPATH
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/worker_thread_pool.hpp>
#include <godot_cpp/core/memory.hpp>

#include <algorithm>
#include <chrono>
#include <vector>

// C++ mirror of project/headless_tests/test_gdeflate.gd (authoritative).
// Pure-C++ GDEX_TEST cases; no engine singletons, no consumer_extension.
// Compressor/decompressor symbols compile INTO the test library via
// [gdextest.tests] sources (src/compression/*.cpp + thirdparty gdeflate +
// libdeflate + src/core/ds_error_handler.cpp) -- compile-in linkage decision.
//
// Real APIs under test (src/compression/gdeflate_compressor.h,
// src/compression/gdeflate_decompressor.h -- verified):
//   PackedByteArray GDeflateCompressor::compress(input, level = -1)
//   int GDeflateCompressor::compress_bound(input_size) const
//   void/int GDeflateCompressor::set/get_compression_level() (clamp 1..12, default 1)
//   PackedByteArray GDeflateDecompressor::decompress(compressed, original_size)
//   void/int GDeflateDecompressor::set/get_worker_count() (0 = follow live budget, else capped by it)

namespace {

constexpr int64_t kTileSize = 65536; // GDeflate::kDefaultTileSize, thirdparty/gdeflate/config.h

godot::PackedByteArray make_pattern(int64_t p_size) {
    godot::PackedByteArray data;
    data.resize(p_size);
    for (int64_t i = 0; i < p_size; i++) {
        data[i] = static_cast<uint8_t>((i * 17 + 5) % 256);
    }
    return data;
}

// GDeflateCompressor/GDeflateDecompressor derive from RefCounted (a Godot
// "Wrapped" type), so they MUST be managed via godot::Ref and instantiated
// via instantiate(). Never use raw pointers with memdelete(), which bypasses
// RefCounted reference counting and causes heap corruption/SIGSEGV.
bool check_round_trip(const godot::PackedByteArray &p_original, int p_level) {
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::PackedByteArray compressed = compressor->compress(p_original, p_level);
    if (p_original.size() == 0) {
        return compressed.size() == 0;
    }
    if (compressed.size() == 0) {
        return false;
    }
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    godot::PackedByteArray decompressed = decompressor->decompress(compressed, static_cast<int>(p_original.size()));
    return decompressed.size() == p_original.size() && decompressed == p_original;
}

godot::PackedByteArray make_zstd_payload(int64_t p_size) {
    godot::PackedByteArray data;
    data.resize(p_size);
    for (int64_t i = 0; i < p_size; ++i) {
        data[i] = static_cast<uint8_t>((i / 97) % 11);
    }
    return data;
}

godot::PackedByteArray make_zstd_frame(const godot::PackedByteArray &p_original, bool p_checksum) {
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    if (cctx == nullptr) {
        return godot::PackedByteArray();
    }
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 1);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, p_checksum ? 1 : 0);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_dictIDFlag, 0);

    godot::PackedByteArray frame;
    frame.resize(static_cast<int>(ZSTD_compressBound(static_cast<size_t>(p_original.size()))));
    const size_t written = ZSTD_compress2(cctx, frame.ptrw(), static_cast<size_t>(frame.size()),
            p_original.ptr(), static_cast<size_t>(p_original.size()));
    ZSTD_freeCCtx(cctx);
    if (ZSTD_isError(written)) {
        frame.clear();
        return frame;
    }
    frame.resize(static_cast<int>(written));
    return frame;
}

// Insert a Dictionary_ID field into a single-segment frame with a one-byte FCS.
// Size code 1/2/3 writes 1/2/4 bytes (RFC 8878 / zstd_compress.c:4722-4730).
godot::PackedByteArray add_dict_id(godot::PackedByteArray p_frame, int p_size_code) {
    const int dict_bytes = p_size_code == 3 ? 4 : p_size_code;
    godot::PackedByteArray out;
    out.resize(p_frame.size() + dict_bytes);
    for (int i = 0; i < 5; ++i) {
        out[i] = p_frame[i];
    }
    out[4] = static_cast<uint8_t>(out[4] | p_size_code);
    for (int i = 0; i < dict_bytes; ++i) {
        out[5 + i] = static_cast<uint8_t>(0x7F - i);
    }
    for (int i = 5; i < p_frame.size(); ++i) {
        out[i + dict_bytes] = p_frame[i];
    }
    return out;
}

} // namespace

// MUST-pass gate: byte-for-byte round-trip identity, same 1000-byte pattern
// as test_gdeflate.gd.
GDEX_TEST(gdeflate, roundtrip_1000_byte_gdscript_pattern) {
    godot::PackedByteArray original = make_pattern(1000);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    GDEX_EXPECT_EQ(compressor->get_compression_level(), 1);
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    godot::PackedByteArray decompressed =
            decompressor->decompress(compressed, static_cast<int>(original.size()));
    GDEX_EXPECT_EQ(decompressed.size(), original.size());
    GDEX_EXPECT_TRUE(decompressed == original);
}

GDEX_TEST(gdeflate, roundtrip_levels_1_6_12) {
    godot::PackedByteArray original = make_pattern(4096);
    const int levels[] = { 1, 6, 12 };
    for (int level : levels) {
        GDEX_EXPECT_TRUE(check_round_trip(original, level));
    }
}

GDEX_TEST(gdeflate, roundtrip_uses_member_level_by_default) {
    godot::PackedByteArray original = make_pattern(2048);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    compressor->set_compression_level(6);
    GDEX_EXPECT_EQ(compressor->get_compression_level(), 6);
    godot::PackedByteArray compressed = compressor->compress(original);
    GDEX_EXPECT_GT(compressed.size(), 0);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    godot::PackedByteArray decompressed =
            decompressor->decompress(compressed, static_cast<int>(original.size()));
    GDEX_EXPECT_TRUE(decompressed == original);
}

GDEX_TEST(gdeflate, roundtrip_highly_compressible_zeros_shrink) {
    godot::PackedByteArray original;
    original.resize(kTileSize);
    // Zero-filled: memset-equivalent loop (PackedByteArray::resize zero-inits,
    // loop makes the intent explicit).
    for (int64_t i = 0; i < original.size(); i++) {
        original[i] = 0;
    }
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    GDEX_EXPECT_LT(compressed.size(), original.size());
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    GDEX_EXPECT_TRUE(
            decompressor->decompress(compressed, static_cast<int>(original.size())) == original);
}

// SHOULD-pass: tile-boundary expectations around kDefaultTileSize (64 KiB).
// Round-trip identity must hold for exact-tile, off-by-one, and multi-tile
// inputs. Report any upstream mismatch verbatim; do not weaken these.
GDEX_TEST(gdeflate, roundtrip_tile_boundary_sizes) {
    const int64_t sizes[] = { kTileSize - 1, kTileSize, kTileSize + 1, 2 * kTileSize };
    for (int64_t size : sizes) {
        godot::PackedByteArray original = make_pattern(size);
        GDEX_EXPECT_TRUE(check_round_trip(original, 1));
    }
}

GDEX_TEST(gdeflate, compress_bound_covers_output) {
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    GDEX_EXPECT_EQ(compressor->compress_bound(0), 0);
    GDEX_EXPECT_EQ(compressor->compress_bound(-5), 0);
    const int64_t sizes[] = { 1, 1000, 4096, kTileSize };
    for (int64_t size : sizes) {
        godot::PackedByteArray original = make_pattern(size);
        godot::PackedByteArray compressed = compressor->compress(original, 1);
        GDEX_EXPECT_GT(compressed.size(), 0);
        GDEX_EXPECT_GE(compressor->compress_bound(static_cast<int>(size)), compressed.size());
    }
}

GDEX_TEST(gdeflate, compression_level_clamps_1_to_12) {
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    GDEX_EXPECT_EQ(compressor->get_compression_level(), 1);
    compressor->set_compression_level(0);
    GDEX_EXPECT_EQ(compressor->get_compression_level(), 1);
    compressor->set_compression_level(-3);
    GDEX_EXPECT_EQ(compressor->get_compression_level(), 1);
    compressor->set_compression_level(99);
    GDEX_EXPECT_EQ(compressor->get_compression_level(), 12);
    compressor->set_compression_level(6);
    GDEX_EXPECT_EQ(compressor->get_compression_level(), 6);
}

GDEX_TEST(gdeflate, worker_count_clamps_to_cpu_budget) {
    const int ceiling = godot::ds_get_max_cpu_threads();
    GDEX_ASSERT_TRUE(ceiling >= 1);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    // Default 0 follows the live resolved budget; assert the clamped range.
    GDEX_EXPECT_GE(decompressor->get_worker_count(), 1);
    GDEX_EXPECT_LE(decompressor->get_worker_count(), ceiling);
    decompressor->set_worker_count(0);
    GDEX_EXPECT_EQ(decompressor->get_worker_count(), ceiling);
    decompressor->set_worker_count(99);
    GDEX_EXPECT_EQ(decompressor->get_worker_count(), ceiling);
    decompressor->set_worker_count(2);
    GDEX_EXPECT_EQ(decompressor->get_worker_count(), 2 <= ceiling ? 2 : ceiling);
}

GDEX_TEST(gdeflate, worker_count_follows_live_budget) {
    ctx.add_teardown([]() { godot::ds_reset_max_cpu_threads_override(); });
    const int ceiling = godot::ds_get_max_cpu_threads();
    GDEX_ASSERT_TRUE(ceiling >= 1);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    GDEX_EXPECT_EQ(decompressor->get_worker_count(), ceiling);

    (void)godot::ds_set_max_cpu_threads(1);
    GDEX_EXPECT_EQ(decompressor->get_worker_count(), 1);
    // An explicit per-instance cap is still bounded by the live budget.
    decompressor->set_worker_count(4);
    GDEX_EXPECT_EQ(decompressor->get_worker_count(), 1);

    (void)godot::ds_set_max_cpu_threads(32);
    // std::min returns a reference to its operands. Bind the result to a named
    // int so the expectation macro cannot hold a dangling reference to a
    // destroyed temporary on Clang.
    const int expected_workers = std::min(4, godot::ds_get_max_cpu_threads());
    GDEX_EXPECT_EQ(decompressor->get_worker_count(), expected_workers);
}

GDEX_TEST(gdeflate, empty_input_yields_empty) {
    godot::PackedByteArray empty;
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    GDEX_EXPECT_EQ(compressor->compress(empty, 1).size(), 0);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    GDEX_EXPECT_EQ(decompressor->decompress(empty, 100).size(), 0);
    godot::PackedByteArray original = make_pattern(64);
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    GDEX_EXPECT_EQ(decompressor->decompress(compressed, 0).size(), 0);
}

GDEX_TEST(gdeflate, wrong_original_size_yields_empty) {
    godot::PackedByteArray original = make_pattern(1000);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    GDEX_EXPECT_EQ(
            decompressor->decompress(compressed, static_cast<int>(original.size()) + 1).size(), 0);
    GDEX_EXPECT_EQ(
            decompressor->decompress(compressed, static_cast<int>(original.size()) - 1).size(), 0);
}

// Corrupt the trailing payload byte; header/tile table stay valid.
// GDeflate tiles are raw DEFLATE with no per-stream checksum, so a single
// flipped payload byte is not guaranteed to be detected: validate_stream()
// only checks header/tile-table metadata, and GDeflate::Decompress() may still
// report success. The invariant this suite actually owns is NO CRASH and a
// well-formed result size (either the empty failure sentinel or the full
// requested size) - never a partial/oversized buffer. Payload integrity
// detection is not a property of the current decompressor.
GDEX_TEST(gdeflate, corrupt_payload_no_crash_wellformed_size) {
    godot::PackedByteArray original = make_pattern(4096);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    godot::PackedByteArray corrupted = compressed;
    corrupted[corrupted.size() - 1] = static_cast<uint8_t>(corrupted[corrupted.size() - 1] ^ 0xFF);
    const int64_t result_size =
            decompressor->decompress(corrupted, static_cast<int>(original.size())).size();
    GDEX_EXPECT_TRUE(result_size == 0 || result_size == original.size());
}

GDEX_TEST(gdeflate, truncated_stream_yields_empty_no_crash) {
    godot::PackedByteArray original = make_pattern(4096);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 16);
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    godot::PackedByteArray truncated = compressed;
    truncated.resize(compressed.size() / 2);
    GDEX_EXPECT_EQ(
            decompressor->decompress(truncated, static_cast<int>(original.size())).size(), 0);
}

// A container's declared size is what sizes the destination; the stream header is
// the only thing that says how many bytes it can produce. A stream that declares
// fewer bytes than the destination must be rejected, never decoded into a
// partially written buffer that is then reported as success.
GDEX_TEST(gdeflate, short_stream_rejected_for_larger_destination) {
    // One tile of payload: the stream header declares exactly kTileSize bytes.
    godot::PackedByteArray original = make_pattern(kTileSize);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    if (compressed.size() == 0) {
        return;
    }

    // The destination a request hands the codec when its container entry claims
    // two tiles of output for a one-tile payload.
    godot::PackedByteArray destination;
    destination.resize(kTileSize * 2);
    for (int64_t i = 0; i < destination.size(); i++) {
        destination[i] = 0xCD;
    }
    const godot::PackedByteArray canary = destination;

    const bool ok = GDeflate::Decompress(destination.ptrw(),
            static_cast<size_t>(destination.size()), compressed.ptr(),
            static_cast<size_t>(compressed.size()), 1);

    // Discriminator: a stream that cannot fill the destination is rejected.
    GDEX_EXPECT_FALSE(ok);
    // Rejection is up front: nothing was decoded into the destination either.
    GDEX_EXPECT_TRUE(destination == canary);

    // Control: the same stream is accepted into a destination it does fill, so
    // this case cannot pass by rejecting everything.
    godot::PackedByteArray exact;
    exact.resize(original.size());
    GDEX_EXPECT_TRUE(GDeflate::Decompress(exact.ptrw(), static_cast<size_t>(exact.size()),
            compressed.ptr(), static_cast<size_t>(compressed.size()), 1));
    GDEX_EXPECT_TRUE(exact == original);
}

namespace {

struct PoolDecompressJob {
    godot::PackedByteArray *compressed = nullptr;
    godot::PackedByteArray *destination = nullptr;
    bool ok = false;
};

void run_pool_decompress(void *p_user) {
    PoolDecompressJob *job = static_cast<PoolDecompressJob *>(p_user);
    job->ok = GDeflate::Decompress(job->destination->ptrw(),
            static_cast<size_t>(job->destination->size()), job->compressed->ptr(),
            static_cast<size_t>(job->compressed->size()), 4, &godot::ds_gdeflate_parallel_for);
}

} // namespace

// Tile work runs on whatever executor the caller supplies. A caller that is itself a
// worker-pool task is the shape that can stall an engine pool, so it gets a case:
// decompression driven from inside a pool task has to finish and produce the same
// bytes as the inline path.
GDEX_TEST(gdeflate, decompress_runs_inside_worker_thread_pool_task) {
    godot::WorkerThreadPool *pool = godot::WorkerThreadPool::get_singleton();
    if (pool == nullptr) {
        GDEX_SKIP("WorkerThreadPool singleton unavailable");
    }
    // Eight tiles so the codec actually fans out (numItems > 2 * numWorkers).
    godot::PackedByteArray original = make_pattern(kTileSize * 8);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    if (compressed.size() == 0) {
        return;
    }
    godot::PackedByteArray destination;
    destination.resize(original.size());
    PoolDecompressJob job{ &compressed, &destination, false };
    const int64_t task = pool->add_native_task(&run_pool_decompress, &job, false, "ds gdeflate test");
    GDEX_EXPECT_NE(task, static_cast<int64_t>(godot::WorkerThreadPool::INVALID_TASK_ID));
    if (task == static_cast<int64_t>(godot::WorkerThreadPool::INVALID_TASK_ID)) {
        return;
    }
    pool->wait_for_task_completion(task);
    GDEX_EXPECT_TRUE(job.ok);
    GDEX_EXPECT_TRUE(destination == original);
}

// Regression test for libdeflate_gdeflate_compress_bound() omitting the GDeflate
// stream-interleaving slack when HIDE_INTERFACE suppresses deflate_compress.c's
// #ifdef GDEFLATE bound. A 64 KiB tile whose dynamic Huffman cost sits just below
// the 65536-byte two-block uncompressed threshold (~524344 bits) picks
// DYNAMIC_HUFFMAN and writes past 65708 bytes of scratch space.
GDEX_TEST(gdeflate, borderline_incompressible_full_tile_round_trip) {
    godot::PackedByteArray tile;
    tile.resize(kTileSize);
    uint8_t *dst = tile.ptrw();
    uint32_t state = 0x9E3779B9u;
    for (int i = 0; i < kTileSize; ++i) {
        state = state * 1664525u + 1013904223u;
        const uint8_t v = static_cast<uint8_t>((state >> 24) & 0xFFu);
        // ~1.5% bias toward 0x80 puts dynamic Huffman cost right near 524,300 bits
        // on a 65536-byte tile (similar to high-entropy RGTC_RG normal maps).
        dst[i] = ((state & 0x3Fu) == 0u) ? 0x80u : v;
    }

    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();

    for (int level : { 1, 3, 5 }) {
        const godot::PackedByteArray compressed = compressor->compress(tile, level);
        GDEX_EXPECT_GT(compressed.size(), 0);
        if (compressed.size() == 0) {
            continue;
        }
        const godot::PackedByteArray decompressed = decompressor->decompress(compressed, kTileSize);
        GDEX_EXPECT_EQ(decompressed.size(), kTileSize);
        GDEX_EXPECT_TRUE(decompressed == tile);
    }
}

// Audit 3.2: the old 64-tiles-per-worker floor let a 4 MiB (64-tile) mip fan out
// to only 2 workers even on a many-core CPU. Assert the dispatched worker count
// scales with the shared budget, then prove the finer tiling still round-trips.
// Audit gap 4: ds_gdeflate_parallel_for posts all p_workers as pool tasks (no
// inline runner), so upstream's "1u + ceil(tiles/kMinTilesPerWorker)" dispatched
// one worker too many (2 for a single 64 KiB tile, budget+1 for large inputs).
GDEX_TEST(gdeflate, compress_worker_count_never_exceeds_tiles_or_budget) {
    const uint32_t budget = static_cast<uint32_t>(godot::ds_get_max_cpu_threads());
    // One tile: the fix must dispatch at most 1 worker (RED: old code used 2).
    {
        godot::PackedByteArray original = make_pattern(kTileSize);
        godot::Ref<godot::GDeflateCompressor> compressor;
        compressor.instantiate();
        godot::ds_reset_parallel_for_workers_for_testing();
        GDEX_EXPECT_GT(compressor->compress(original, 1).size(), 0);
        GDEX_EXPECT_LE(godot::ds_get_last_parallel_for_workers_for_testing(), 1u);
    }
    // Large input: workers must not exceed the resolved CPU budget.
    {
        godot::PackedByteArray original = make_pattern(kTileSize * 256);
        godot::Ref<godot::GDeflateCompressor> compressor;
        compressor.instantiate();
        godot::ds_reset_parallel_for_workers_for_testing();
        GDEX_EXPECT_GT(compressor->compress(original, 1).size(), 0);
        GDEX_EXPECT_LE(godot::ds_get_last_parallel_for_workers_for_testing(), budget);
    }
}

GDEX_TEST(gdeflate, compress_small_mip_fans_out_across_cpu_budget) {
    if (godot::ds_get_max_cpu_threads() < 4) {
        GDEX_SKIP("Shared CPU budget too small to prove multi-worker fan-out");
    }
    godot::PackedByteArray original = make_pattern(kTileSize * 64);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    godot::ds_reset_parallel_for_workers_for_testing();
    const godot::PackedByteArray compressed = compressor->compress(original, 1);
    GDEX_EXPECT_GT(compressed.size(), 0);
    if (compressed.size() == 0) {
        return;
    }
    GDEX_EXPECT_GT(godot::ds_get_last_parallel_for_workers_for_testing(), 2u);

    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    const godot::PackedByteArray decompressed =
            decompressor->decompress(compressed, static_cast<int>(original.size()));
    GDEX_EXPECT_EQ(decompressed.size(), original.size());
    GDEX_EXPECT_TRUE(decompressed == original);
}

// Audit 3.2: the MSVC /arch:AVX2 compressor must produce byte-identical streams,
// otherwise switching dispatch would silently change archive contents.
GDEX_TEST(gdeflate, avx2_compressor_matches_baseline_bytes) {
    if (!GDeflate::is_avx2_compressor_available()) {
        GDEX_SKIP("AVX2 compressor unavailable on this host");
    }
    const GDeflate::CompressorDispatch prior = GDeflate::get_compressor_dispatch();
    godot::PackedByteArray original = make_pattern(kTileSize * 4);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();

    for (int level : { 1, 3, 5 }) {
        GDeflate::set_compressor_dispatch(GDeflate::CompressorDispatch::Baseline);
        const godot::PackedByteArray baseline = compressor->compress(original, level);
        GDeflate::set_compressor_dispatch(GDeflate::CompressorDispatch::Avx2);
        const godot::PackedByteArray avx2 = compressor->compress(original, level);
        GDeflate::set_compressor_dispatch(prior);

        GDEX_EXPECT_GT(baseline.size(), 0);
        GDEX_EXPECT_EQ(avx2.size(), baseline.size());
        GDEX_EXPECT_TRUE(avx2 == baseline);
        if (avx2.size() == 0) {
            continue;
        }
        godot::Ref<godot::GDeflateDecompressor> decompressor;
        decompressor.instantiate();
        const godot::PackedByteArray decompressed =
                decompressor->decompress(avx2, static_cast<int>(original.size()));
        GDEX_EXPECT_EQ(decompressed.size(), original.size());
        GDEX_EXPECT_TRUE(decompressed == original);
    }
}

// The #0275 bound fix must hold in the AVX2 copy too: a borderline-incompressible
// full tile selects dynamic Huffman and needs the stream-interleaving slack.
GDEX_TEST(gdeflate, avx2_borderline_tile_round_trip) {
    if (!GDeflate::is_avx2_compressor_available()) {
        GDEX_SKIP("AVX2 compressor unavailable on this host");
    }
    godot::PackedByteArray tile;
    tile.resize(kTileSize);
    uint8_t *dst = tile.ptrw();
    uint32_t state = 0x9E3779B9u;
    for (int i = 0; i < kTileSize; ++i) {
        state = state * 1664525u + 1013904223u;
        const uint8_t v = static_cast<uint8_t>((state >> 24) & 0xFFu);
        dst[i] = ((state & 0x3Fu) == 0u) ? 0x80u : v;
    }

    const GDeflate::CompressorDispatch prior = GDeflate::get_compressor_dispatch();
    GDeflate::set_compressor_dispatch(GDeflate::CompressorDispatch::Avx2);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    const godot::PackedByteArray compressed = compressor->compress(tile, 3);
    GDeflate::set_compressor_dispatch(prior);

    GDEX_EXPECT_GT(compressed.size(), 0);
    if (compressed.size() == 0) {
        return;
    }
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    const godot::PackedByteArray decompressed = decompressor->decompress(compressed, kTileSize);
    GDEX_EXPECT_EQ(decompressed.size(), kTileSize);
    GDEX_EXPECT_TRUE(decompressed == tile);
}

namespace {

struct ConcurrentPoolCompressState {
    const godot::PackedByteArray *input = nullptr;
    std::vector<uint8_t> ok;
};

void concurrent_pool_compress_worker(void *p_user, uint32_t p_index) {
    ConcurrentPoolCompressState *state = static_cast<ConcurrentPoolCompressState *>(p_user);
    godot::Ref<godot::GDeflateCompressor> compressor;
    compressor.instantiate();
    const godot::PackedByteArray compressed = compressor->compress(*state->input, 3);
    if (compressed.size() == 0) {
        return;
    }
    godot::Ref<godot::GDeflateDecompressor> decompressor;
    decompressor.instantiate();
    const godot::PackedByteArray decompressed =
            decompressor->decompress(compressed, static_cast<int>(state->input->size()));
    if (decompressed.size() == state->input->size() && decompressed == *state->input) {
        state->ok[p_index] = 1;
    }
}

} // namespace

// Regression for nested WorkerThreadPool starvation deadlock: when every pool
// worker runs multi-tile GDeflate compression concurrently (as DSTex::write_to_file
// does from WorkerThreadPool.add_group_task), dsgd_parallel_for must run inline
// instead of posting a nested group task and blocking on its completion.
GDEX_TEST(gdeflate, concurrent_worker_pool_multi_tile_does_not_deadlock) {
    godot::WorkerThreadPool *pool = godot::WorkerThreadPool::get_singleton();
    GDEX_ASSERT_TRUE(pool != nullptr);

    const godot::PackedByteArray original = make_pattern(kTileSize * 16);
    const int task_count = std::max(16, godot::ds_gdeflate_get_pool_capacity() * 2);

    ConcurrentPoolCompressState state;
    state.input = &original;
    state.ok.assign(static_cast<size_t>(task_count), 0);

    const int64_t group = pool->add_native_group_task(&concurrent_pool_compress_worker, &state,
            task_count, -1, true, "GDEXConcurrentGDeflate");
    GDEX_ASSERT_NE(group, static_cast<int64_t>(godot::WorkerThreadPool::INVALID_TASK_ID));
    pool->wait_for_group_task_completion(group);

    for (int i = 0; i < task_count; ++i) {
        GDEX_EXPECT_EQ(static_cast<int>(state.ok[static_cast<size_t>(i)]), 1);
    }
}

// Frame_Header_Descriptor: bits 1..0 are Dictionary_ID_flag, bit 2 is the
// content checksum. The validator must reject the former and accept the latter.
GDEX_TEST(zstd_frame, descriptor_dict_flag_rejected_and_checksum_accepted) {
    const int64_t kSize = 200;
    const godot::PackedByteArray original = make_zstd_payload(kSize);
    const godot::PackedByteArray plain = make_zstd_frame(original, false);
    GDEX_ASSERT_TRUE(plain.size() > 5);
    GDEX_ASSERT_EQ(static_cast<int>(plain[4]), 0x20);

    godot::String error;

    // A1: healthy control, accepted before and after the fix.
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           plain.ptr(), plain.size(), kSize, &error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(error);

    // A2: one-byte dictionary ID is currently missed by the wrong mask.
    const godot::PackedByteArray dict_one = add_dict_id(plain, 1);
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           dict_one.ptr(), dict_one.size(), kSize, &error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "dictionary");

    // A3: a valid content checksum is currently refused as a dictionary frame.
    const godot::PackedByteArray checksum = make_zstd_frame(original, true);
    GDEX_ASSERT_TRUE(checksum.size() > 5);
    GDEX_EXPECT_EQ(static_cast<int>(checksum[4] & 0x04), 4);
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           checksum.ptr(), checksum.size(), kSize, &error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(error);

    // A4: the adjacent reserved-bit check is unchanged.
    godot::PackedByteArray reserved = plain;
    reserved[4] = static_cast<uint8_t>(reserved[4] | 0x08);
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           reserved.ptr(), reserved.size(), kSize, &error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "reserved frame-header bits");

    // A5: the dictionary widths that already worked stay rejected.
    for (int size_code : { 2, 3 }) {
        const godot::PackedByteArray dict_wide = add_dict_id(plain, size_code);
        error = godot::String();
        GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                               dict_wide.ptr(), dict_wide.size(), kSize, &error)),
                static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
        GDEX_EXPECT_STR_CONTAINS(error, "dictionary");
    }

    // A6: accepting the checksum bit must reach the decoder and produce bytes.
    godot::zstd_codec::DecodeContext *context = godot::zstd_codec::create_decode_context();
    GDEX_ASSERT_TRUE(context != nullptr);
    godot::PackedByteArray decoded;
    decoded.resize(kSize);
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::decompress(context,
                           checksum.ptr(), checksum.size(), decoded.ptrw(), decoded.size(),
                           kSize, &error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_TRUE(decoded == original);
    godot::zstd_codec::free_decode_context(context);
}

GDEX_TEST_T(zstd_frame, file_frame_validation_matches_contract, TAG_INTEGRATION) {
    const int64_t kSize = 512;
    const godot::PackedByteArray original = make_zstd_payload(kSize);
    const godot::PackedByteArray frame = make_zstd_frame(original, true);
    GDEX_ASSERT_TRUE(frame.size() > 5);
    const godot::String path("user://gdextest_zstd_file_validate.bin");
    ctx.add_teardown([path]() { godot::DirAccess::remove_absolute(path); });

    auto write_blob = [&](const godot::PackedByteArray &p_blob) -> bool {
        godot::Ref<godot::FileAccess> out = godot::FileAccess::open(path, godot::FileAccess::WRITE);
        if (out.is_null() || !out->is_open()) {
            return false;
        }
        out->store_buffer(p_blob);
        const bool ok = out->get_error() == godot::OK;
        out->close();
        return ok;
    };
    auto validate_blob = [&](const godot::PackedByteArray &p_blob, uint64_t p_offset,
                                 uint64_t p_compressed_size, uint64_t p_expected_size,
                                 godot::String &r_error) -> godot::Error {
        if (!write_blob(p_blob)) {
            return godot::ERR_FILE_CANT_WRITE;
        }
        godot::Ref<godot::FileAccess> in = godot::FileAccess::open(path, godot::FileAccess::READ);
        if (in.is_null() || !in->is_open()) {
            return godot::ERR_FILE_CANT_OPEN;
        }
        r_error = godot::String();
        return godot::zstd_codec::validate_file_frame(
                in, p_offset, p_compressed_size, p_expected_size, &r_error);
    };
    const int64_t kPrefix = 16;
    godot::PackedByteArray blob;
    blob.resize(kPrefix + frame.size());
    memset(blob.ptrw(), 0, static_cast<size_t>(kPrefix));
    memcpy(blob.ptrw() + kPrefix, frame.ptr(), static_cast<size_t>(frame.size()));

    godot::String error;
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_blob(blob, kPrefix, frame.size(), kSize, error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(error);

    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_blob(
                           blob, kPrefix, frame.size(), kSize + 1, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "content size");

    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_blob(
                           blob, kPrefix, frame.size() - 1, kSize, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));

    // A trailing byte inside the declared range violates the single-frame contract.
    godot::PackedByteArray trailing = blob;
    trailing.push_back(0);
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_blob(
                           trailing, kPrefix, frame.size() + 1, kSize, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "trailing bytes");

    // A dictionary-descriptor frame is rejected before the block walk.
    const godot::PackedByteArray plain = make_zstd_frame(original, false);
    const godot::PackedByteArray dict_frame = add_dict_id(plain, 1);
    godot::PackedByteArray dict_blob;
    dict_blob.resize(kPrefix + dict_frame.size());
    memset(dict_blob.ptrw(), 0, static_cast<size_t>(kPrefix));
    memcpy(dict_blob.ptrw() + kPrefix, dict_frame.ptr(), static_cast<size_t>(dict_frame.size()));
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_blob(
                           dict_blob, kPrefix, dict_frame.size(), kSize, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "dictionary");
}

// Phase A: validate_file_frame() must give identical accept/reject outcomes on
// the buffered fast path (compressed size <= 512 KiB) and on the block-header
// walk fallback (> 512 KiB). Each corrupt case is built against a small frame
// and an incompressible >512 KiB frame so both paths are really exercised.
GDEX_TEST_T(zstd_frame, file_frame_validation_buffered_matches_walk, TAG_INTEGRATION) {
    const godot::String path("user://gdextest_zstd_file_validate_buffered.bin");
    ctx.add_teardown([path]() { godot::DirAccess::remove_absolute(path); });

    auto write_blob = [&](const godot::PackedByteArray &p_blob) -> bool {
        godot::Ref<godot::FileAccess> out = godot::FileAccess::open(path, godot::FileAccess::WRITE);
        if (out.is_null() || !out->is_open()) {
            return false;
        }
        out->store_buffer(p_blob);
        const bool ok = out->get_error() == godot::OK;
        out->close();
        return ok;
    };
    auto validate_blob = [&](const godot::PackedByteArray &p_blob, uint64_t p_compressed_size,
                             uint64_t p_expected_size) -> godot::Error {
        if (!write_blob(p_blob)) {
            return godot::ERR_FILE_CANT_WRITE;
        }
        godot::Ref<godot::FileAccess> in = godot::FileAccess::open(path, godot::FileAccess::READ);
        if (in.is_null() || !in->is_open()) {
            return godot::ERR_FILE_CANT_OPEN;
        }
        godot::String error;
        return godot::zstd_codec::validate_file_frame(in, 0, p_compressed_size, p_expected_size, &error);
    };
    auto frame_header_size = [](const godot::PackedByteArray &p_frame) -> int64_t {
        const uint8_t descriptor = static_cast<uint8_t>(p_frame[4]);
        const bool single_segment = (descriptor & 0x20) != 0;
        int64_t size = 5;
        if (!single_segment) {
            size += 1;
        }
        switch (descriptor >> 6) {
            case 0:
                if (single_segment) {
                    size += 1;
                }
                break;
            case 1:
                size += 2;
                break;
            case 2:
                size += 4;
                break;
            default:
                size += 8;
                break;
        }
        return size;
    };
    auto first_block_value = [&](const godot::PackedByteArray &p_frame) -> uint32_t {
        const int64_t hs = frame_header_size(p_frame);
        return static_cast<uint32_t>(p_frame[hs]) |
                (static_cast<uint32_t>(p_frame[hs + 1]) << 8) |
                (static_cast<uint32_t>(p_frame[hs + 2]) << 16);
    };
    auto patch_first_block = [&](godot::PackedByteArray p_frame, uint32_t p_value) {
        const int64_t hs = frame_header_size(p_frame);
        p_frame[hs] = static_cast<uint8_t>(p_value & 0xFFu);
        p_frame[hs + 1] = static_cast<uint8_t>((p_value >> 8) & 0xFFu);
        p_frame[hs + 2] = static_cast<uint8_t>((p_value >> 16) & 0xFFu);
        return p_frame;
    };
    auto make_incompressible = [](int64_t p_size) {
        godot::PackedByteArray data;
        data.resize(p_size);
        uint32_t state = 0x12345678u;
        for (int64_t i = 0; i < p_size; ++i) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            data[i] = static_cast<uint8_t>(state & 0xFFu);
        }
        return data;
    };
    // Manual frame: descriptor 0xA0 (4-byte FCS, single segment), an optional
    // raw block, then one RLE block whose size field is > 1 but whose payload
    // is the single regenerated byte (RFC 8878). Exercises RLE handling on
    // both validation paths with exact expected content sizes.
    auto make_rle_frame = [](uint64_t p_raw_prefix, uint32_t p_rle_size) {
        const uint32_t rle_size = std::min<uint32_t>(p_rle_size, 131072u);
        const uint64_t content_size = p_raw_prefix + rle_size;
        godot::PackedByteArray frame;
        const uint8_t magic[4] = { 0x28, 0xB5, 0x2F, 0xFD };
        frame.push_back(magic[0]);
        frame.push_back(magic[1]);
        frame.push_back(magic[2]);
        frame.push_back(magic[3]);
        frame.push_back(0xA0);
        for (int i = 0; i < 4; ++i) {
            frame.push_back(static_cast<uint8_t>((content_size >> (8 * i)) & 0xFFu));
        }
        auto append_block_header = [&](uint32_t p_value) {
            frame.push_back(static_cast<uint8_t>(p_value & 0xFFu));
            frame.push_back(static_cast<uint8_t>((p_value >> 8) & 0xFFu));
            frame.push_back(static_cast<uint8_t>((p_value >> 16) & 0xFFu));
        };
        uint64_t remaining = p_raw_prefix;
        while (remaining > 0) {
            const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(remaining, 131072ULL));
            append_block_header(chunk << 3);
            for (uint32_t i = 0; i < chunk; ++i) {
                frame.push_back(0);
            }
            remaining -= chunk;
        }
        append_block_header(1u | (1u << 1) | (rle_size << 3));
        frame.push_back(0xAB);
        return frame;
    };

    struct EqCase {
        const char *name;
        godot::PackedByteArray blob;
        uint64_t declared_compressed;
        uint64_t expected_size;
        bool want_ok;
    };
    auto run_cases = [&](const std::vector<EqCase> &p_cases, const char *p_phase) {
        for (const EqCase &c : p_cases) {
            const godot::Error result = validate_blob(c.blob, c.declared_compressed, c.expected_size);
            const bool ok = result == godot::OK;
            if (ok != c.want_ok) {
                GDEX_FAIL(std::string("validate_file_frame equivalence case failed: ") + p_phase + "/" + c.name +
                        " (result=" + std::to_string(static_cast<int64_t>(result)) + ")");
            }
        }
    };
    auto build_cases = [&](const godot::PackedByteArray &p_frame, uint64_t p_original_size) {
        const int64_t hs = frame_header_size(p_frame);
        const uint64_t frame_size = static_cast<uint64_t>(p_frame.size());
        const uint32_t orig_block = first_block_value(p_frame);
        std::vector<EqCase> cases;
        cases.push_back({ "valid", p_frame, frame_size, p_original_size, true });
        {
            godot::PackedByteArray blob = p_frame;
            blob.push_back(0);
            cases.push_back({ "trailing_garbage", blob, frame_size + 1, p_original_size, false });
        }
        {
            godot::PackedByteArray blob = p_frame;
            blob.append_array(p_frame);
            cases.push_back({ "concatenated_frame", blob, frame_size * 2, p_original_size, false });
        }
        {
            godot::PackedByteArray blob;
            blob.resize(static_cast<int64_t>(hs) + 2);
            memcpy(blob.ptrw(), p_frame.ptr(), static_cast<size_t>(hs) + 2);
            cases.push_back({ "truncated_block_header", blob, static_cast<uint64_t>(hs) + 2, p_original_size, false });
        }
        {
            const uint32_t overrun = (orig_block & 1u) | (2u << 1) |
                    static_cast<uint32_t>((frame_size - static_cast<uint64_t>(hs) + 4096) << 3);
            cases.push_back({ "block_overruns_range",
                    patch_first_block(p_frame, overrun), frame_size, p_original_size, false });
        }
        {
            const uint32_t reserved = (orig_block & ~6u) | (3u << 1);
            cases.push_back({ "reserved_block_type",
                    patch_first_block(p_frame, reserved), frame_size, p_original_size, false });
        }
        cases.push_back({ "wrong_content_size", p_frame, frame_size, p_original_size + 1, false });
        {
            godot::PackedByteArray blob = p_frame;
            blob[0] = static_cast<uint8_t>(blob[0] ^ 0xFFu);
            cases.push_back({ "bad_magic", blob, frame_size, p_original_size, false });
        }
        {
            // Both base frames carry a 4-byte content checksum; drop 2 bytes.
            godot::PackedByteArray blob = p_frame;
            blob.resize(p_frame.size() - 2);
            cases.push_back({ "truncated_checksum", blob, frame_size - 2, p_original_size, false });
        }
        {
            godot::PackedByteArray blob;
            blob.resize(std::min<int64_t>(16, p_frame.size()));
            memcpy(blob.ptrw(), p_frame.ptr(), static_cast<size_t>(blob.size()));
            cases.push_back({ "short_read", blob, frame_size, p_original_size, false });
        }
        return cases;
    };

    const godot::PackedByteArray small_original = make_zstd_payload(512);
    const godot::PackedByteArray small_frame = make_zstd_frame(small_original, true);
    GDEX_ASSERT_TRUE(small_frame.size() > 5);
    GDEX_ASSERT_TRUE(static_cast<uint64_t>(small_frame.size()) <= 512ULL * 1024ULL);
    run_cases(build_cases(small_frame, static_cast<uint64_t>(small_original.size())), "buffered");

    const godot::PackedByteArray large_original = make_incompressible(600 * 1024);
    const godot::PackedByteArray large_frame = make_zstd_frame(large_original, true);
    GDEX_ASSERT_TRUE(large_frame.size() > 5);
    GDEX_ASSERT_TRUE(static_cast<uint64_t>(large_frame.size()) > 512ULL * 1024ULL);
    run_cases(build_cases(large_frame, static_cast<uint64_t>(large_original.size())), "walk");

    const godot::PackedByteArray small_rle = make_rle_frame(0, 8);
    GDEX_ASSERT_TRUE(static_cast<uint64_t>(small_rle.size()) <= 512ULL * 1024ULL);
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_blob(small_rle, small_rle.size(), 8)),
            static_cast<int64_t>(godot::OK));

    const godot::PackedByteArray large_rle = make_rle_frame(600000, 8);
    GDEX_ASSERT_TRUE(static_cast<uint64_t>(large_rle.size()) > 512ULL * 1024ULL);
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_blob(large_rle, large_rle.size(), 600008)),
            static_cast<int64_t>(godot::OK));
}

// Both Zstd validation paths must enforce the RFC 8878 block-size bound
// min(Window_Size, 128 KiB). Exact-limit controls guard against over-tightening.
GDEX_TEST_T(zstd_frame, block_size_limit_enforced_by_both_paths, TAG_INTEGRATION) {
    const godot::String path("user://gdextest_zstd_block_limit.bin");
    ctx.add_teardown([path]() { godot::DirAccess::remove_absolute(path); });

    struct BlockSpec {
        uint32_t type;
        uint32_t size;
        bool last;
    };
    auto make_frame = [](uint8_t p_descriptor, uint8_t p_window_descriptor,
            uint64_t p_content_size, const std::vector<BlockSpec> &p_blocks) {
        godot::PackedByteArray frame;
        const uint8_t magic[4] = { 0x28, 0xB5, 0x2F, 0xFD };
        for (int i = 0; i < 4; ++i) {
            frame.push_back(magic[i]);
        }
        frame.push_back(p_descriptor);
        if ((p_descriptor & 0x20) == 0) {
            frame.push_back(p_window_descriptor);
        }
        for (int i = 0; i < 4; ++i) {
            frame.push_back(static_cast<uint8_t>((p_content_size >> (8 * i)) & 0xFFu));
        }
        auto append_header = [&](uint32_t p_value) {
            frame.push_back(static_cast<uint8_t>(p_value & 0xFFu));
            frame.push_back(static_cast<uint8_t>((p_value >> 8) & 0xFFu));
            frame.push_back(static_cast<uint8_t>((p_value >> 16) & 0xFFu));
        };
        for (const BlockSpec &block : p_blocks) {
            append_header((block.size << 3) | ((block.type & 3u) << 1) | (block.last ? 1u : 0u));
            if (block.type == 1u) {
                frame.push_back(0xAB);
            } else {
                const int64_t old_size = frame.size();
                frame.resize(old_size + static_cast<int64_t>(block.size));
                memset(frame.ptrw() + old_size, 0, static_cast<size_t>(block.size));
            }
        }
        return frame;
    };
    auto write_blob = [&](const godot::PackedByteArray &p_blob) -> bool {
        godot::Ref<godot::FileAccess> out = godot::FileAccess::open(path, godot::FileAccess::WRITE);
        if (out.is_null() || !out->is_open()) {
            return false;
        }
        out->store_buffer(p_blob);
        const bool ok = out->get_error() == godot::OK;
        out->close();
        return ok;
    };
    auto validate_file = [&](const godot::PackedByteArray &p_blob, uint64_t p_expected_size,
                                 godot::String &r_error) -> godot::Error {
        if (!write_blob(p_blob)) {
            return godot::ERR_FILE_CANT_WRITE;
        }
        godot::Ref<godot::FileAccess> in = godot::FileAccess::open(path, godot::FileAccess::READ);
        if (in.is_null() || !in->is_open()) {
            return godot::ERR_FILE_CANT_OPEN;
        }
        r_error = godot::String();
        return godot::zstd_codec::validate_file_frame(in, 0, static_cast<uint64_t>(p_blob.size()),
                p_expected_size, &r_error);
    };

    const std::vector<BlockSpec> f3_blocks = {
        { 0, 131072, false }, { 0, 131072, false }, { 0, 131072, false }, { 0, 131072, false }, { 1, 131072, true }
    };
    std::vector<BlockSpec> f4_blocks = f3_blocks;
    f4_blocks.back().size = 131073;
    std::vector<BlockSpec> f6_blocks;
    for (int i = 0; i < 8; ++i) {
        f6_blocks.push_back({ 0, 65536, false });
    }
    f6_blocks.push_back({ 1, 65537, true });

    const godot::PackedByteArray f1 = make_frame(0xA0, 0, 131072, { { 1, 131072, true } });
    const godot::PackedByteArray f2 = make_frame(0xA0, 0, 131073, { { 1, 131073, true } });
    const godot::PackedByteArray f3 = make_frame(0xA0, 0, 655360, f3_blocks);
    const godot::PackedByteArray f4 = make_frame(0xA0, 0, 655361, f4_blocks);
    const godot::PackedByteArray f5 = make_frame(0x80, 0x00, 2048, { { 1, 2048, true } });
    const godot::PackedByteArray f6 = make_frame(0x80, 0x30, 589825, f6_blocks);

    godot::String error;
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           f1.ptr(), static_cast<size_t>(f1.size()), 131072, &error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(error);
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_file(f1, 131072, error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(error);

    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           f2.ptr(), static_cast<size_t>(f2.size()), 131073, &error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "block size");
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_file(f2, 131073, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "block size");

    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           f3.ptr(), static_cast<size_t>(f3.size()), 655360, &error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(error);
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_file(f3, 655360, error)),
            static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(error);

    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_file(f4, 655361, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "block size");
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           f4.ptr(), static_cast<size_t>(f4.size()), 655361, &error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "block size");

    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(godot::zstd_codec::validate_frame(
                           f5.ptr(), static_cast<size_t>(f5.size()), 2048, &error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_file(f5, 2048, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));

    error = godot::String();
    GDEX_EXPECT_EQ(static_cast<int64_t>(validate_file(f6, 589825, error)),
            static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(error, "block size");
}

// Bounded block-header walk and header-derived regenerated-size bounds on both
// validation paths: raw/RLE blocks carry exact regenerated sizes, compressed
// blocks carry compressed lengths (bounded by block_size_max) and are verified
// by the decoder. Healthy and non-canonical frames must stay accepted.
GDEX_TEST_T(zstd_frame, block_walk_bounded_and_regen_bounds, TAG_INTEGRATION) {
    const godot::String path("user://gdextest_zstd_walk_bounds.bin");
    ctx.add_teardown([path]() { godot::DirAccess::remove_absolute(path); });

    struct BlockSpec {
        uint32_t type;
        uint32_t size;
        bool last;
    };
    auto make_frame = [](uint64_t p_content_size, const std::vector<BlockSpec> &p_blocks) {
        godot::PackedByteArray frame;
        const uint8_t magic[4] = { 0x28, 0xB5, 0x2F, 0xFD };
        for (int i = 0; i < 4; ++i) {
            frame.push_back(magic[i]);
        }
        frame.push_back(0xA0);
        for (int i = 0; i < 4; ++i) {
            frame.push_back(static_cast<uint8_t>((p_content_size >> (8 * i)) & 0xFFu));
        }
        auto append_header = [&](uint32_t p_value) {
            frame.push_back(static_cast<uint8_t>(p_value & 0xFFu));
            frame.push_back(static_cast<uint8_t>((p_value >> 8) & 0xFFu));
            frame.push_back(static_cast<uint8_t>((p_value >> 16) & 0xFFu));
        };
        for (const BlockSpec &b : p_blocks) {
            append_header((b.size << 3) | ((b.type & 3u) << 1) | (b.last ? 1u : 0u));
            if (b.type == 1u) {
                frame.push_back(0xAB);
            } else {
                const int64_t old_size = frame.size();
                frame.resize(old_size + static_cast<int64_t>(b.size));
                memset(frame.ptrw() + old_size, 0, static_cast<size_t>(b.size));
            }
        }
        return frame;
    };
    auto write_blob = [&](const godot::PackedByteArray &p_blob) -> bool {
        godot::Ref<godot::FileAccess> out = godot::FileAccess::open(path, godot::FileAccess::WRITE);
        if (out.is_null() || !out->is_open()) {
            return false;
        }
        out->store_buffer(p_blob);
        const bool ok = out->get_error() == godot::OK;
        out->close();
        return ok;
    };
    struct Result {
        godot::Error error = godot::OK;
        godot::String message;
        int64_t walk_count = 0;
        double milliseconds = 0.0;
    };
    auto validate_memory = [&](const godot::PackedByteArray &p_blob, uint64_t p_expected) -> Result {
        Result r;
        godot::zstd_codec::debug_reset_validate_block_walk_count();
        const auto t0 = std::chrono::steady_clock::now();
        r.error = godot::zstd_codec::validate_frame(p_blob.ptr(),
                static_cast<size_t>(p_blob.size()), p_expected, &r.message);
        const auto t1 = std::chrono::steady_clock::now();
        r.walk_count = static_cast<int64_t>(
                godot::zstd_codec::debug_get_validate_block_walk_count());
        r.milliseconds = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return r;
    };
    auto validate_file = [&](const godot::PackedByteArray &p_blob, uint64_t p_expected) -> Result {
        Result r;
        if (!write_blob(p_blob)) {
            r.error = godot::ERR_FILE_CANT_WRITE;
            return r;
        }
        godot::Ref<godot::FileAccess> in = godot::FileAccess::open(path, godot::FileAccess::READ);
        if (in.is_null() || !in->is_open()) {
            r.error = godot::ERR_FILE_CANT_OPEN;
            return r;
        }
        godot::zstd_codec::debug_reset_validate_block_walk_count();
        const auto t0 = std::chrono::steady_clock::now();
        r.error = godot::zstd_codec::validate_file_frame(in, 0,
                static_cast<uint64_t>(p_blob.size()), p_expected, &r.message);
        const auto t1 = std::chrono::steady_clock::now();
        r.walk_count = static_cast<int64_t>(
                godot::zstd_codec::debug_get_validate_block_walk_count());
        r.milliseconds = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return r;
    };

    std::vector<BlockSpec> f1_blocks;
    for (int i = 0; i < 8; ++i) {
        f1_blocks.push_back({ 0, 131072, i == 7 });
    }
    const godot::PackedByteArray f1 = make_frame(1048576, f1_blocks);
    GDEX_ASSERT_TRUE(f1.size() > 512 * 1024);

    const godot::PackedByteArray f2 = make_frame(524288, {
            { 0, 131072, false }, { 0, 131072, false }, { 0, 131072, false },
            { 0, 131072, false }, { 1, 131072, true } });
    GDEX_ASSERT_TRUE(f2.size() > 512 * 1024);

    const godot::PackedByteArray f3 = make_frame(524289, {
            { 0, 131072, false }, { 0, 131072, false }, { 0, 131072, false },
            { 0, 131072, true } });
    GDEX_ASSERT_TRUE(f3.size() > 512 * 1024);

    std::vector<BlockSpec> f4_blocks;
    f4_blocks.reserve(131073);
    for (int i = 0; i < 131073; ++i) {
        f4_blocks.push_back({ 1, 4, i == 131072 });
    }
    const godot::PackedByteArray f4 = make_frame(524292, f4_blocks);
    GDEX_ASSERT_TRUE(f4.size() > 512 * 1024);

    std::vector<BlockSpec> f4b_blocks;
    f4b_blocks.reserve(65536);
    for (int i = 0; i < 65536; ++i) {
        f4b_blocks.push_back({ 1, 4, i == 65535 });
    }
    const godot::PackedByteArray f4b = make_frame(262144, f4b_blocks);
    GDEX_ASSERT_TRUE(f4b.size() <= 512 * 1024);

    godot::PackedByteArray zeros_small_original;
    zeros_small_original.resize(1024);
    memset(zeros_small_original.ptrw(), 0, 1024);
    const godot::PackedByteArray f5_small = make_zstd_frame(zeros_small_original, false);
    godot::PackedByteArray zeros_large_original;
    zeros_large_original.resize(4 * 1024 * 1024);
    memset(zeros_large_original.ptrw(), 0, 4 * 1024 * 1024);
    const godot::PackedByteArray f5_large = make_zstd_frame(zeros_large_original, false);
    GDEX_ASSERT_TRUE(f5_small.size() > 5);
    GDEX_ASSERT_TRUE(f5_large.size() > 5);

    const int64_t stream_size = 1024 * 1024;
    const int64_t flush_chunk = 4096;
    godot::PackedByteArray stream_source;
    stream_source.resize(stream_size);
    memset(stream_source.ptrw(), 0, static_cast<size_t>(stream_size));
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    GDEX_ASSERT_TRUE(cctx != nullptr);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 3);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 1);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0);
    ZSTD_CCtx_setPledgedSrcSize(cctx, static_cast<unsigned long long>(stream_size));
    godot::PackedByteArray f6;
    f6.resize(static_cast<int>(ZSTD_compressBound(static_cast<size_t>(stream_size)) + 8192));
    ZSTD_outBuffer ob = { f6.ptrw(), static_cast<size_t>(f6.size()), 0 };
    bool stream_ok = true;
    for (int64_t offset = 0; offset < stream_size && stream_ok; offset += flush_chunk) {
        const size_t chunk = static_cast<size_t>(std::min<int64_t>(flush_chunk, stream_size - offset));
        ZSTD_inBuffer in = { stream_source.ptr() + offset, chunk, 0 };
        while (in.pos < in.size) {
            const size_t r = ZSTD_compressStream2(cctx, &ob, &in, ZSTD_e_flush);
            if (ZSTD_isError(r)) {
                stream_ok = false;
                break;
            }
        }
    }
    if (stream_ok) {
        ZSTD_inBuffer empty = { nullptr, 0, 0 };
        size_t r = 1;
        while (r != 0) {
            r = ZSTD_compressStream2(cctx, &ob, &empty, ZSTD_e_end);
            if (ZSTD_isError(r)) {
                stream_ok = false;
                break;
            }
        }
    }
    ZSTD_freeCCtx(cctx);
    f6.resize(static_cast<int>(ob.pos));
    GDEX_ASSERT_TRUE(stream_ok);
    GDEX_ASSERT_TRUE(f6.size() > 5);

    const godot::PackedByteArray f7_rle = make_frame(600008, {
            { 0, 131072, false }, { 0, 131072, false }, { 0, 131072, false },
            { 0, 131072, false }, { 0, 75712, false }, { 1, 8, true } });
    GDEX_ASSERT_TRUE(f7_rle.size() > 512 * 1024);

    godot::PackedByteArray f7_gen_original;
    f7_gen_original.resize(600 * 1024);
    uint32_t state = 0x12345678u;
    for (int64_t i = 0; i < f7_gen_original.size(); ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        f7_gen_original[i] = static_cast<uint8_t>(state & 0xFFu);
    }
    const godot::PackedByteArray f7_gen = make_zstd_frame(f7_gen_original, false);
    GDEX_ASSERT_TRUE(f7_gen.size() > 512 * 1024);

    // A1: healthy raw walk control.
    const Result m1 = validate_memory(f1, 1048576);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m1.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(m1.message);
    GDEX_EXPECT_EQ(m1.walk_count, static_cast<int64_t>(8));
    const Result f1_res = validate_file(f1, 1048576);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f1_res.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(f1_res.message);
    GDEX_EXPECT_EQ(f1_res.walk_count, static_cast<int64_t>(8));
    GDEX_EXPECT_TRUE(f1_res.milliseconds < 100.0);

    // A2: over-sum raw+RLE frame rejected on both paths.
    const Result m2 = validate_memory(f2, 524288);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m2.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(m2.message, "declared uncompressed size");
    GDEX_EXPECT_EQ(m2.walk_count, static_cast<int64_t>(5));
    const Result f2_res = validate_file(f2, 524288);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f2_res.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(f2_res.message, "declared uncompressed size");
    GDEX_EXPECT_EQ(f2_res.walk_count, static_cast<int64_t>(5));

    // A3: under-sum raw frame rejected on both paths.
    const Result m3 = validate_memory(f3, 524289);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m3.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(m3.message, "declared uncompressed size");
    GDEX_EXPECT_EQ(m3.walk_count, static_cast<int64_t>(4));
    const Result f3_res = validate_file(f3, 524289);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f3_res.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(f3_res.message, "declared uncompressed size");
    GDEX_EXPECT_EQ(f3_res.walk_count, static_cast<int64_t>(4));

    // A4: tiny-block walk frame rejected within the block-header budget.
    const Result m4 = validate_memory(f4, 524292);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m4.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(m4.message, "too many blocks");
    GDEX_EXPECT_TRUE(m4.walk_count > 0);
    GDEX_EXPECT_TRUE(m4.walk_count <= 1024);
    const Result f4_res = validate_file(f4, 524292);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f4_res.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(f4_res.message, "too many blocks");
    GDEX_EXPECT_TRUE(f4_res.walk_count > 0);
    GDEX_EXPECT_TRUE(f4_res.walk_count <= 1024);

    // A4b: tiny-block buffered/memory parity.
    const Result m4b = validate_memory(f4b, 262144);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m4b.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(m4b.message, "too many blocks");
    GDEX_EXPECT_TRUE(m4b.walk_count > 0);
    GDEX_EXPECT_TRUE(m4b.walk_count <= 1024);
    const Result f4b_res = validate_file(f4b, 262144);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f4b_res.error), static_cast<int64_t>(godot::ERR_FILE_CORRUPT));
    GDEX_EXPECT_STR_CONTAINS(f4b_res.message, "too many blocks");
    GDEX_EXPECT_TRUE(f4b_res.walk_count > 0);
    GDEX_EXPECT_TRUE(f4b_res.walk_count <= 1024);

    // A5: valid compressed-block frames stay accepted on both paths.
    const Result m5_small = validate_memory(f5_small, 1024);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m5_small.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(m5_small.message);
    const Result f5_small_res = validate_file(f5_small, 1024);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f5_small_res.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(f5_small_res.message);
    const Result m5_large = validate_memory(f5_large, 4 * 1024 * 1024);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m5_large.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(m5_large.message);
    GDEX_EXPECT_TRUE(m5_large.walk_count > 0);
    GDEX_EXPECT_TRUE(m5_large.walk_count <= 1024);
    const Result f5_large_res = validate_file(f5_large, 4 * 1024 * 1024);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f5_large_res.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(f5_large_res.message);

    // A6: valid streaming-flush frame stays accepted under the budget floor.
    const Result m6 = validate_memory(f6, static_cast<uint64_t>(stream_size));
    GDEX_EXPECT_EQ(static_cast<int64_t>(m6.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(m6.message);
    GDEX_EXPECT_TRUE(m6.walk_count > 1);
    GDEX_EXPECT_TRUE(m6.walk_count <= 1024);
    const Result f6_res = validate_file(f6, static_cast<uint64_t>(stream_size));
    GDEX_EXPECT_EQ(static_cast<int64_t>(f6_res.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(f6_res.message);
    GDEX_EXPECT_TRUE(f6_res.walk_count > 1);
    GDEX_EXPECT_TRUE(f6_res.walk_count <= 1024);

    // A7: existing fixture shapes stay accepted.
    const Result m7_rle = validate_memory(f7_rle, 600008);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m7_rle.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(m7_rle.message);
    GDEX_EXPECT_EQ(m7_rle.walk_count, static_cast<int64_t>(6));
    const Result f7_rle_res = validate_file(f7_rle, 600008);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f7_rle_res.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(f7_rle_res.message);
    GDEX_EXPECT_EQ(f7_rle_res.walk_count, static_cast<int64_t>(6));
    const Result m7_gen = validate_memory(f7_gen, 600 * 1024);
    GDEX_EXPECT_EQ(static_cast<int64_t>(m7_gen.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(m7_gen.message);
    GDEX_EXPECT_EQ(m7_gen.walk_count, static_cast<int64_t>(5));
    const Result f7_gen_res = validate_file(f7_gen, 600 * 1024);
    GDEX_EXPECT_EQ(static_cast<int64_t>(f7_gen_res.error), static_cast<int64_t>(godot::OK));
    GDEX_EXPECT_STR_EMPTY(f7_gen_res.message);
    GDEX_EXPECT_EQ(f7_gen_res.walk_count, static_cast<int64_t>(5));
}
