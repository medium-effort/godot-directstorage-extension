// tests/zstd_gpu_queue_tests.cpp
//
// DirectStorage 1.4 GPU Zstd queue-family coverage that needs a live D3D12
// backend: the forced-downgrade seam proves that a 1.4 machine with the Zstd
// family disabled takes the same fail-closed path as a 1.3 runtime, and that
// capability reporting stays consistent with the disabled family.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "core/ds_request.h"
#include "integration/ds_preloader.h"
#include "formats/dstex_format.h"
#include "compression/zstd_codec.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

#ifdef _WIN32
#include "platform/win32/ds_win32_backend.h"
#endif

GDEX_TEST_T(zstd_gpu_queue, mixed_none_and_zstd_batch_completes_on_both_families, TAG_INTEGRATION) {
#ifdef _WIN32
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		(void)ctx;
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized()) {
		ds->initialize_ds();
	}
	if (!ds->is_d3d12_backend()) {
		(void)ctx;
		GDEX_SKIP("D3D12 DirectStorage backend unavailable on this host.");
	}
	if (ds->get_zstd_support_tier() < 2) {
		(void)ctx;
		GDEX_SKIP("GPU-capable Zstd tier unavailable on this adapter.");
	}

	const char *raw_path = "user://gdextest_zstd_mixed_raw.bin";
	const char *zstd_path = "user://gdextest_zstd_mixed_zstd.bin";
	godot::PackedByteArray original;
	original.resize(1024);
	for (int64_t i = 0; i < original.size(); ++i) {
		original[i] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);
	}
	godot::PackedByteArray compressed;
	GDEX_ASSERT_EQ(static_cast<int64_t>(godot::zstd_codec::compress(
						   reinterpret_cast<const uint8_t *>(original.ptr()),
						   static_cast<size_t>(original.size()), 1, compressed)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_TRUE(compressed.size() > 0);

	auto write_file = [](const char *p_path, const godot::PackedByteArray &p_bytes) -> bool {
		godot::Ref<godot::FileAccess> out = godot::FileAccess::open(godot::String(p_path), godot::FileAccess::WRITE);
		if (out.is_null() || !out->is_open()) {
			return false;
		}
		out->store_buffer(p_bytes);
		out->close();
		return true;
	};
	GDEX_ASSERT_TRUE(write_file(raw_path, original));
	GDEX_ASSERT_TRUE(write_file(zstd_path, compressed));
	ctx.add_teardown([raw_path, zstd_path]() {
		godot::DirAccess::remove_absolute(godot::String(raw_path));
		godot::DirAccess::remove_absolute(godot::String(zstd_path));
	});

	godot::Ref<godot::DSRequest> raw_req;
	raw_req.instantiate();
	raw_req->set_file_path(godot::String(raw_path));
	raw_req->set_offset(0);
	raw_req->set_size(static_cast<uint32_t>(original.size()));
	raw_req->set_uncompressed_size(static_cast<uint32_t>(original.size()));
	raw_req->set_compression_format(godot::DSRequest::COMPRESSION_NONE);
	raw_req->set_destination_type(godot::DSRequest::DESTINATION_MEMORY);
	raw_req->set_priority(godot::DSRequest::PRIORITY_HIGH);

	godot::Ref<godot::DSRequest> zstd_req;
	zstd_req.instantiate();
	zstd_req->set_file_path(godot::String(zstd_path));
	zstd_req->set_offset(0);
	zstd_req->set_size(static_cast<uint32_t>(compressed.size()));
	zstd_req->set_uncompressed_size(static_cast<uint32_t>(original.size()));
	zstd_req->set_compression_format(godot::DSRequest::COMPRESSION_ZSTD);
	zstd_req->set_destination_type(godot::DSRequest::DESTINATION_MEMORY);
	zstd_req->set_priority(godot::DSRequest::PRIORITY_HIGH);

	GDEX_ASSERT_TRUE(ds->enqueue_request(raw_req, false));
	GDEX_ASSERT_TRUE(ds->enqueue_request(zstd_req, false));
	ds->flush_batch();
	GDEX_EXPECT_EQ(static_cast<int64_t>(raw_req->get_status()),
			static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
	GDEX_EXPECT_EQ(static_cast<int64_t>(zstd_req->get_status()),
			static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
	GDEX_EXPECT_TRUE(raw_req->get_destination_buffer() == original);
	GDEX_EXPECT_TRUE(zstd_req->get_destination_buffer() == original);
#else
	(void)ctx;
	GDEX_SKIP("Win32Backend sources are excluded from the test build on non-Windows.");
#endif
}

GDEX_TEST_T(zstd_gpu_queue, forced_downgrade_disables_family_and_rejects_raw_zstd, TAG_INTEGRATION) {
#ifdef _WIN32
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The forced-downgrade seam is compiled out of release builds.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		(void)ctx;
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized()) {
		ds->initialize_ds();
	}
	if (!ds->is_d3d12_backend()) {
		(void)ctx;
		GDEX_SKIP("D3D12 DirectStorage backend unavailable on this host.");
	}

	ds->shutdown_ds();
	godot::Win32Backend::_debug_set_zstd_family_forced_disabled_for_testing(true);
	ctx.add_teardown([ds]() {
		godot::Win32Backend::_debug_set_zstd_family_forced_disabled_for_testing(false);
		ds->shutdown_ds();
		ds->initialize_ds();
	});

	GDEX_ASSERT_TRUE(ds->initialize_ds());
	GDEX_ASSERT_TRUE(ds->is_d3d12_backend());
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->get_zstd_support_tier()), static_cast<int64_t>(0));

	const godot::Dictionary cap = ds->get_capability_report();
	GDEX_EXPECT_EQ(static_cast<int64_t>(cap.get("zstd_support_tier", -1)), static_cast<int64_t>(0));
	GDEX_EXPECT_FALSE(static_cast<bool>(cap.get("zstd_gpu_available", true)));

	godot::DSPreloader::Payload payload;
	payload.engine_path = "res://zstd_downgrade_probe.dstex";
	payload.width = 64;
	payload.height = 64;
	payload.mip_count = 1;
	payload.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	payload.is_v2 = true;
	payload.compression_format = static_cast<uint8_t>(godot::DSCompressionFormat::ZSTD);
	payload.mip_offsets.resize(1);
	payload.mip_sizes.resize(1);
	payload.mip_uncompressed_sizes.resize(1);
	payload.mip_offsets[0] = 0;
	payload.mip_sizes[0] = 512;
	payload.mip_uncompressed_sizes[0] = 16384;
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_gpu_prewarm_eligible(payload));

	godot::Ref<godot::DSRequest> req;
	req.instantiate();
	GDEX_ASSERT_TRUE(req.is_valid());
	req->set_file_path("user://zstd_downgrade_probe.bin");
	req->set_offset(0);
	req->set_size(64);
	req->set_uncompressed_size(64);
	req->set_compression_format(godot::DSRequest::COMPRESSION_ZSTD);
	GDEX_EXPECT_FALSE(ds->enqueue_request(req, false));
	GDEX_EXPECT_EQ(static_cast<int64_t>(req->get_status()), static_cast<int64_t>(godot::DSRequest::STATUS_FAILED));
	GDEX_EXPECT_TRUE(req->get_error_message().find("COMPRESSION_ZSTD requires DirectStorage 1.4") != -1);
#endif
#else
	(void)ctx;
	GDEX_SKIP("Win32Backend sources are excluded from the test build on non-Windows.");
#endif
}

GDEX_TEST_T(zstd_gpu_queue, stamped_row_range_skips_source_validation_read, TAG_UNIT) {
#ifdef _WIN32
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	(void)ctx;
	GDEX_SKIP("The Zstd source-gate seam is compiled out of release builds.");
#else
	const godot::String missing("user://gdextest_zstd_stamp_missing.bin");
	godot::DirAccess::remove_absolute(missing);

	godot::Ref<godot::DSRequest> req;
	req.instantiate();
	GDEX_ASSERT_TRUE(req.is_valid());
	req->set_file_path(missing);
	req->set_offset(0x100);
	req->set_size(0x200);
	req->set_uncompressed_size(0x1000);
	req->set_compression_format(godot::DSRequest::COMPRESSION_ZSTD);
	req->set_destination_type(godot::DSRequest::DESTINATION_GPU_TEXTURE);
	req->set_first_subresource(0);
	req->set_subresource_count(1);
	req->set_texture_region(0, 64);
	GDEX_EXPECT_TRUE(req->has_texture_row_region());

	// Unstamped: the gate falls back to opening the file, which fails because
	// the path is missing.
	godot::String error;
	GDEX_EXPECT_FALSE(godot::Win32Backend::_debug_zstd_request_source_gate_for_testing(
			req, 0x200, 0x1000, error));
	GDEX_EXPECT_STR_CONTAINS(error, "Failed to open");

	// Exact stamp: the gate accepts without any read of the missing path.
	req->set_zstd_stream_prevalidated(missing, 0x100, 0x200, 0x1000);
	GDEX_EXPECT_TRUE(req->is_zstd_stream_prevalidated(missing, 0x100, 0x200, 0x1000));
	error = godot::String();
	GDEX_EXPECT_TRUE(godot::Win32Backend::_debug_zstd_request_source_gate_for_testing(
			req, 0x200, 0x1000, error));
	GDEX_EXPECT_STR_EMPTY(error);

	// Any identity mismatch must not trust the stale stamp: it must fail on the
	// missing path just like an unstamped request.
	GDEX_EXPECT_FALSE(req->is_zstd_stream_prevalidated(missing, 0x101, 0x200, 0x1000));
	GDEX_EXPECT_FALSE(req->is_zstd_stream_prevalidated(missing, 0x100, 0x201, 0x1000));
	GDEX_EXPECT_FALSE(req->is_zstd_stream_prevalidated(missing, 0x100, 0x200, 0x1001));
	error = godot::String();
	GDEX_EXPECT_FALSE(godot::Win32Backend::_debug_zstd_request_source_gate_for_testing(
			req, 0x200, 0x1001, error));
	GDEX_EXPECT_STR_CONTAINS(error, "Failed to open");

	// Whole-texture range stamps also honour the exact (path, offset, first, count).
	req->set_zstd_streams_prevalidated(missing, 0x100, 2, 5);
	GDEX_EXPECT_TRUE(req->is_zstd_streams_prevalidated(missing, 0x100, 2, 5));
	GDEX_EXPECT_FALSE(req->is_zstd_streams_prevalidated(missing, 0x100, 3, 5));
	GDEX_EXPECT_FALSE(req->is_zstd_streams_prevalidated(missing, 0x100, 2, 4));
	GDEX_EXPECT_FALSE(req->is_zstd_streams_prevalidated(missing, 0x101, 2, 5));
#endif
#else
	(void)ctx;
	GDEX_SKIP("Win32Backend sources are excluded from the test build on non-Windows.");
#endif
}
