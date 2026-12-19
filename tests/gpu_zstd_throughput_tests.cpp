// tests/gpu_zstd_throughput_tests.cpp
//
// Windowed D3D12 throughput comparison for raw DirectStorage requests:
// NONE, GDEFLATE and ZSTD, all using the same 2048x2048 RGBA8 source and the
// same ~256 KiB chunk geometry. Each measured batch writes one full image into
// a fresh RenderingDevice texture and waits for the completion fence.
//
// The suite runs twice: once with the runtime's default GPU path, then with
// GPU decompression disabled so both built-in codecs use the CPU fallback. The
// same-tier CPU leg is the apples-to-apples codec comparison; the GPU leg
// reports the actual tier, which can differ per codec on the same adapter.
//
// Run with:
//   .vscode/run_d3d12_windowed.ps1 -Filter 'gpu_zstd_throughput.*'
//
// Headless and non-D3D12 hosts skip. The number is wall throughput from the
// synchronous flush through completion, so it includes request staging and the
// file read. Use a warm file cache for a decompression-oriented comparison.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "gdextest/strings.h"

#include "core/ds_context.h"
#include "core/ds_request.h"
#include "formats/dstex_format.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr int kWidth = 2048;
constexpr int kHeight = 2048;
constexpr uint64_t kImageBytes = static_cast<uint64_t>(kWidth) * static_cast<uint64_t>(kHeight) * 4ULL;
constexpr int kWarmupBatches = 2;
constexpr int kMeasuredBatches = 8;
constexpr int kChunkSizeKb = 256;

struct ThroughputPayload {
	godot::String path;
	godot::DSRequest::CompressionFormat codec = godot::DSRequest::COMPRESSION_NONE;
	godot::PackedInt64Array chunk_offsets;
	godot::PackedInt32Array chunk_compressed;
	godot::PackedInt32Array chunk_uncompressed;
	godot::PackedInt32Array chunk_counts;
	godot::PackedInt32Array row_pitches;
};

godot::PackedByteArray make_compressible_image() {
	godot::PackedByteArray pixels;
	pixels.resize(static_cast<int64_t>(kImageBytes));
	// A smooth two-axis gradient with low-frequency variation. It compresses
	// well enough that GDeflate and Zstd both shrink every chunk, but it is not
	// the long-constant-run best case that made the first probe unrepresentative.
	const uint32_t width_span = static_cast<uint32_t>(kWidth - 1);
	const uint32_t height_span = static_cast<uint32_t>(kHeight - 1);
	for (uint32_t y = 0; y < static_cast<uint32_t>(kHeight); ++y) {
		for (uint32_t x = 0; x < static_cast<uint32_t>(kWidth); ++x) {
			const int64_t idx = (static_cast<int64_t>(y) * kWidth + x) * 4;
			const uint8_t v = static_cast<uint8_t>(((x * 255U) / width_span + (y * 255U) / height_span) / 2U);
			pixels.ptrw()[idx + 0] = v;
			pixels.ptrw()[idx + 1] = static_cast<uint8_t>(v ^ ((x >> 4) & 0x03U));
			pixels.ptrw()[idx + 2] = static_cast<uint8_t>((v + ((y >> 4) & 0x03U)) & 0xFFU);
			pixels.ptrw()[idx + 3] = 255;
		}
	}
	return pixels;
}

bool load_payload(godot::DSTex *p_dstex, const godot::String &p_path,
		godot::DSRequest::CompressionFormat p_codec, ThroughputPayload &r_payload) {
	godot::Dictionary header = p_dstex->read_header(p_path);
	if (header.is_empty()) {
		return false;
	}
	if (static_cast<int64_t>(header["compression_format"]) != static_cast<int64_t>(p_codec)) {
		return false;
	}
	r_payload.path = p_path;
	r_payload.codec = p_codec;
	r_payload.chunk_offsets = header["chunk_offsets"];
	r_payload.chunk_compressed = header["chunk_compressed_sizes"];
	r_payload.chunk_uncompressed = header["chunk_uncompressed_sizes"];
	r_payload.chunk_counts = header["mip_chunk_counts"];
	r_payload.row_pitches = header["mip_row_pitches"];
	if (r_payload.chunk_counts.size() != 1 || r_payload.chunk_counts[0] <= 1) {
		return false;
	}
	const int64_t chunk_count = r_payload.chunk_counts[0];
	return r_payload.chunk_offsets.size() == chunk_count &&
			r_payload.chunk_compressed.size() == chunk_count &&
			r_payload.chunk_uncompressed.size() == chunk_count &&
			r_payload.row_pitches.size() == 1 && r_payload.row_pitches[0] > 0;
}

uint64_t compressed_bytes(const ThroughputPayload &p_payload) {
	uint64_t total = 0;
	for (int64_t i = 0; i < p_payload.chunk_compressed.size(); ++i) {
		total += static_cast<uint64_t>(p_payload.chunk_compressed[i]);
	}
	return total;
}

godot::RID create_destination_texture(godot::DSContext *p_ds) {
	godot::Ref<godot::RDTextureFormat> format;
	format.instantiate();
	format->set_width(kWidth);
	format->set_height(kHeight);
	format->set_format(godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
	format->set_mipmaps(1);
	format->set_texture_type(godot::RenderingDevice::TEXTURE_TYPE_2D);
	format->set_usage_bits(godot::RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT |
			godot::RenderingDevice::TEXTURE_USAGE_CAN_UPDATE_BIT |
			godot::RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT);
	godot::Ref<godot::RDTextureView> view;
	view.instantiate();
	return p_ds->create_destination_texture(format, view);
}

bool build_requests(godot::DSContext *p_ds, const ThroughputPayload &p_payload,
		const godot::RID &p_texture, uint64_t p_native_format,
		godot::Vector<godot::Ref<godot::DSRequest>> &r_requests, uint64_t &r_uncompressed) {
	(void)p_ds;
	const uint32_t pitch = static_cast<uint32_t>(p_payload.row_pitches[0]);
	uint32_t row = 0;
	const int64_t chunk_count = p_payload.chunk_counts[0];
	for (int64_t i = 0; i < chunk_count; ++i) {
		const uint32_t uncompressed = static_cast<uint32_t>(p_payload.chunk_uncompressed[i]);
		if (pitch == 0 || uncompressed == 0 || uncompressed % pitch != 0) {
			return false;
		}
		const uint32_t rows = uncompressed / pitch;
		if (rows == 0 || row + rows > static_cast<uint32_t>(kHeight)) {
			return false;
		}
		godot::Ref<godot::DSRequest> request;
		request.instantiate();
		request->set_file_path(p_payload.path);
		request->set_offset(static_cast<uint64_t>(p_payload.chunk_offsets[i]));
		request->set_size(static_cast<int64_t>(p_payload.chunk_compressed[i]));
		request->set_uncompressed_size(static_cast<int64_t>(uncompressed));
		request->set_compression_format(p_payload.codec);
		request->set_destination_type(godot::DSRequest::DESTINATION_GPU_TEXTURE);
		request->set_destination_resource(p_texture);
		request->set_first_subresource(0);
		request->set_subresource_count(1);
		request->set_texture_format(static_cast<uint32_t>(p_native_format));
		request->set_texture_region(row, row + rows);
		r_requests.push_back(request);
		r_uncompressed += uncompressed;
		row += rows;
	}
	return row == static_cast<uint32_t>(kHeight);
}

bool run_batch(godot::DSContext *p_ds, godot::RenderingDevice *p_rd,
		const ThroughputPayload &p_payload, bool p_async, double &r_mib_per_second,
		std::string &r_error) {
	godot::RID texture = create_destination_texture(p_ds);
	if (!texture.is_valid()) {
		r_error = "destination texture creation failed";
		return false;
	}
	const uint64_t native_format = p_rd->get_driver_resource(
			godot::RenderingDevice::DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, texture, 0);
	if (native_format == 0) {
		p_rd->free_rid(texture);
		r_error = "destination texture has no native format";
		return false;
	}

	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	uint64_t uncompressed_total = 0;
	if (!build_requests(p_ds, p_payload, texture, native_format, requests, uncompressed_total)) {
		p_rd->free_rid(texture);
		r_error = "chunk table does not describe one 2048-row image";
		return false;
	}
	for (int i = 0; i < requests.size(); ++i) {
		if (!p_ds->enqueue_request(requests[i], false)) {
			p_ds->wait_for_completion(5000);
			p_ds->collect_completed_results();
			p_rd->free_rid(texture);
			r_error = "enqueue failed: " + ::gdextest::to_std_string(requests[i]->get_error_message());
			return false;
		}
	}

	std::chrono::steady_clock::time_point start;
	if (p_async) {
		godot::Error flush_error = p_ds->flush_batch_async();
		if (flush_error == godot::ERR_BUSY) {
			p_ds->wait_for_completion(5000);
			p_ds->collect_completed_results();
			flush_error = p_ds->flush_batch_async();
		}
		if (flush_error != godot::OK) {
			p_rd->free_rid(texture);
			r_error = "flush_batch_async failed: " + std::to_string(static_cast<int>(flush_error));
			return false;
		}
		// Timed from after the submit call, so this leg reports fence time
		// rather than the caller's staging and submit CPU cost.
		start = std::chrono::steady_clock::now();
	} else {
		start = std::chrono::steady_clock::now();
		p_ds->flush_batch();
	}
	const bool completed = p_ds->wait_for_completion(5000);
	p_ds->collect_completed_results();
	const auto end = std::chrono::steady_clock::now();
	const double elapsed_us = static_cast<double>(
			std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());

	std::string failure;
	for (int i = 0; i < requests.size(); ++i) {
		if (requests[i]->get_status() != godot::DSRequest::STATUS_COMPLETED) {
			failure = "request failed: " + ::gdextest::to_std_string(requests[i]->get_error_message());
			break;
		}
	}
	p_rd->free_rid(texture);
	if (!completed) {
		r_error = "completion fence timed out";
		return false;
	}
	if (!failure.empty()) {
		r_error = failure;
		return false;
	}
	if (elapsed_us <= 0.0 || uncompressed_total != kImageBytes) {
		r_error = "invalid timing or image byte count";
		return false;
	}
	r_mib_per_second = (static_cast<double>(uncompressed_total) / (1024.0 * 1024.0)) /
			(elapsed_us / 1000000.0);
	return true;
}

bool build_memory_requests(const ThroughputPayload &p_payload,
		godot::Vector<godot::Ref<godot::DSRequest>> &r_requests, uint64_t &r_uncompressed) {
	const int64_t chunk_count = p_payload.chunk_counts[0];
	for (int64_t i = 0; i < chunk_count; ++i) {
		godot::Ref<godot::DSRequest> request;
		request.instantiate();
		request->set_file_path(p_payload.path);
		request->set_offset(static_cast<uint64_t>(p_payload.chunk_offsets[i]));
		request->set_size(static_cast<int64_t>(p_payload.chunk_compressed[i]));
		const uint32_t uncompressed = static_cast<uint32_t>(p_payload.chunk_uncompressed[i]);
		request->set_uncompressed_size(static_cast<int64_t>(uncompressed));
		request->set_compression_format(p_payload.codec);
		request->set_destination_type(godot::DSRequest::DESTINATION_MEMORY);
		if (!request->ensure_destination_buffer_capacity(uncompressed)) {
			return false;
		}
		r_requests.push_back(request);
		r_uncompressed += uncompressed;
	}
	return true;
}

bool run_memory_batch(godot::DSContext *p_ds, const ThroughputPayload &p_payload,
		double &r_mib_per_second, std::string &r_error) {
	godot::Vector<godot::Ref<godot::DSRequest>> requests;
	uint64_t uncompressed_total = 0;
	if (!build_memory_requests(p_payload, requests, uncompressed_total)) {
		r_error = "memory request build failed";
		return false;
	}
	for (int i = 0; i < requests.size(); ++i) {
		if (!p_ds->enqueue_request(requests[i], false)) {
			r_error = "memory enqueue failed: " +
					::gdextest::to_std_string(requests[i]->get_error_message());
			return false;
		}
	}
	const auto start = std::chrono::steady_clock::now();
	p_ds->flush_batch();
	p_ds->wait_for_completion(5000);
	p_ds->collect_completed_results();
	const auto end = std::chrono::steady_clock::now();
	const double elapsed_us = static_cast<double>(
			std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
	std::string failure;
	for (int i = 0; i < requests.size(); ++i) {
		if (requests[i]->get_status() != godot::DSRequest::STATUS_COMPLETED) {
			failure = "memory request failed: " +
					::gdextest::to_std_string(requests[i]->get_error_message());
			break;
		}
	}
	if (!failure.empty()) {
		r_error = failure;
		return false;
	}
	if (elapsed_us <= 0.0 || uncompressed_total != kImageBytes) {
		r_error = "invalid software timing or image byte count";
		return false;
	}
	r_mib_per_second = (static_cast<double>(uncompressed_total) / (1024.0 * 1024.0)) /
			(elapsed_us / 1000000.0);
	return true;
}

double median_of(std::vector<double> values) {
	std::sort(values.begin(), values.end());
	return values[values.size() / 2];
}

const char *zstd_tier_label(int p_tier) {
	switch (p_tier) {
		case 3:
			return "GPU_OPTIMIZED";
		case 2:
			return "GPU_FALLBACK";
		case 1:
			return "CPU_FALLBACK";
		default:
			return "NONE";
	}
}

bool compare_codec(godot::DSContext *p_ds, godot::RenderingDevice *p_rd,
		const ThroughputPayload &p_payload, const char *p_label,
		const char *p_zstd_tier, std::string &r_error) {
	std::vector<double> sync_samples;
	std::vector<double> fence_samples;
	sync_samples.reserve(kMeasuredBatches);
	fence_samples.reserve(kMeasuredBatches);
	for (int i = 0; i < kWarmupBatches; ++i) {
		double unused = 0.0;
		if (!run_batch(p_ds, p_rd, p_payload, false, unused, r_error)) {
			r_error = std::string(p_label) + " sync warm-up failed: " + r_error;
			return false;
		}
		if (!run_batch(p_ds, p_rd, p_payload, true, unused, r_error)) {
			r_error = std::string(p_label) + " fence warm-up failed: " + r_error;
			return false;
		}
	}
	for (int i = 0; i < kMeasuredBatches; ++i) {
		double sync_throughput = 0.0;
		if (!run_batch(p_ds, p_rd, p_payload, false, sync_throughput, r_error)) {
			r_error = std::string(p_label) + " sync measured batch failed: " + r_error;
			return false;
		}
		sync_samples.push_back(sync_throughput);
		double fence_throughput = 0.0;
		if (!run_batch(p_ds, p_rd, p_payload, true, fence_throughput, r_error)) {
			r_error = std::string(p_label) + " fence measured batch failed: " + r_error;
			return false;
		}
		fence_samples.push_back(fence_throughput);
	}
	const double sync_min = *std::min_element(sync_samples.begin(), sync_samples.end());
	const double sync_max = *std::max_element(sync_samples.begin(), sync_samples.end());
	const double sync_median = median_of(sync_samples);
	const double fence_min = *std::min_element(fence_samples.begin(), fence_samples.end());
	const double fence_max = *std::max_element(fence_samples.begin(), fence_samples.end());
	const double fence_median = median_of(fence_samples);
	const int64_t chunks = p_payload.chunk_counts[0];
	const uint64_t bytes_per_request = kImageBytes / static_cast<uint64_t>(chunks);
	std::printf("[zstd_throughput] codec=%s zstd_tier=%s chunks=%lld bytes=%llu "
			"compressed=%llu ratio=%.3f requests=%lld bytes_per_request=%llu "
			"sync_wall_MiBps min=%.2f median=%.2f max=%.2f "
			"fence_MiBps min=%.2f median=%.2f max=%.2f\n",
			p_label, p_zstd_tier, static_cast<long long>(chunks),
			static_cast<unsigned long long>(kImageBytes),
			static_cast<unsigned long long>(compressed_bytes(p_payload)),
			static_cast<double>(compressed_bytes(p_payload)) / static_cast<double>(kImageBytes),
			static_cast<long long>(chunks),
			static_cast<unsigned long long>(bytes_per_request),
			sync_min, sync_median, sync_max,
			fence_min, fence_median, fence_max);
	std::fflush(stdout);
	return true;
}

bool compare_software_codec(godot::DSContext *p_ds, const ThroughputPayload &p_payload,
		const char *p_label, std::string &r_error) {
	std::vector<double> samples;
	samples.reserve(kMeasuredBatches);
	for (int i = 0; i < kWarmupBatches; ++i) {
		double unused = 0.0;
		if (!run_memory_batch(p_ds, p_payload, unused, r_error)) {
			r_error = std::string(p_label) + " software warm-up failed: " + r_error;
			return false;
		}
	}
	for (int i = 0; i < kMeasuredBatches; ++i) {
		double throughput = 0.0;
		if (!run_memory_batch(p_ds, p_payload, throughput, r_error)) {
			r_error = std::string(p_label) + " software measured batch failed: " + r_error;
			return false;
		}
		samples.push_back(throughput);
	}
	const double min_mib = *std::min_element(samples.begin(), samples.end());
	const double max_mib = *std::max_element(samples.begin(), samples.end());
	const double median_mib = median_of(samples);
	const int64_t chunks = p_payload.chunk_counts[0];
	const uint64_t bytes_per_request = kImageBytes / static_cast<uint64_t>(chunks);
	const godot::String backend = p_ds->get_active_backend_name();
	std::printf("[zstd_throughput] mode=SOFTWARE_FALLBACK codec=%s backend=%s chunks=%lld "
			"bytes=%llu compressed=%llu ratio=%.3f requests=%lld bytes_per_request=%llu "
			"cpu_wall_MiBps min=%.2f median=%.2f max=%.2f\n",
			p_label, backend.utf8().get_data(), static_cast<long long>(chunks),
			static_cast<unsigned long long>(kImageBytes),
			static_cast<unsigned long long>(compressed_bytes(p_payload)),
			static_cast<double>(compressed_bytes(p_payload)) / static_cast<double>(kImageBytes),
			static_cast<long long>(chunks),
			static_cast<unsigned long long>(bytes_per_request),
			min_mib, median_mib, max_mib);
	std::fflush(stdout);
	return true;
}

} // namespace

GDEX_TEST_T(gpu_zstd_throughput, compare_none_gdeflate_zstd, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->initialize_ds()) {
		GDEX_SKIP("DirectStorage backend unavailable.");
	}
	if (!ds->is_d3d12_backend() || !ds->is_gpu_decompression_enabled()) {
		GDEX_SKIP("D3D12 GPU decompression unavailable.");
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	godot::RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
	if (rd == nullptr || rs->get_current_rendering_driver_name().to_lower() != "d3d12" ||
			!rs->is_on_render_thread()) {
		GDEX_SKIP("A live D3D12 RenderingDevice on the render thread is required.");
	}

	const godot::String none_path = "user://gdextest_zstd_throughput_none.dstex";
	const godot::String gdeflate_path = "user://gdextest_zstd_throughput_gdeflate.dstex";
	const godot::String zstd_path = "user://gdextest_zstd_throughput_zstd.dstex";
	godot::DirAccess::remove_absolute(none_path);
	godot::DirAccess::remove_absolute(gdeflate_path);
	godot::DirAccess::remove_absolute(zstd_path);
	ctx.add_teardown([none_path, gdeflate_path, zstd_path]() {
		godot::DirAccess::remove_absolute(none_path);
		godot::DirAccess::remove_absolute(gdeflate_path);
		godot::DirAccess::remove_absolute(zstd_path);
	});

	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_TRUE(dstex.is_valid());
	const godot::PackedByteArray pixels = make_compressible_image();

	GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
						   none_path, pixels, kWidth, kHeight, godot::Image::FORMAT_RGBA8, 1, 0,
						   false, false, 0, 0, 0, kChunkSizeKb)),
			static_cast<int64_t>(godot::OK));
	GDEX_ASSERT_EQ(static_cast<int64_t>(dstex->write_to_file(
						   gdeflate_path, pixels, kWidth, kHeight, godot::Image::FORMAT_RGBA8, 1, 1,
						   false, false, 0, 0, 0, kChunkSizeKb)),
			static_cast<int64_t>(godot::OK));

	godot::PackedByteArray zstd_bytes = dstex->repack_with_compression_to_buffer(
			gdeflate_path, static_cast<int>(godot::DSCompressionFormat::ZSTD), 3, -1);
	GDEX_ASSERT_TRUE(zstd_bytes.size() > 0);
	godot::Ref<godot::FileAccess> zstd_file = godot::FileAccess::open(zstd_path, godot::FileAccess::WRITE);
	GDEX_ASSERT_TRUE(zstd_file.is_valid() && zstd_file->is_open());
	zstd_file->store_buffer(zstd_bytes);
	zstd_file->close();

	ThroughputPayload none_payload;
	ThroughputPayload gdeflate_payload;
	ThroughputPayload zstd_payload;
	GDEX_ASSERT_TRUE(load_payload(dstex.ptr(), none_path,
			godot::DSRequest::COMPRESSION_NONE, none_payload));
	GDEX_ASSERT_TRUE(load_payload(dstex.ptr(), gdeflate_path,
			godot::DSRequest::COMPRESSION_GDEFLATE, gdeflate_payload));
	GDEX_ASSERT_TRUE(load_payload(dstex.ptr(), zstd_path,
			godot::DSRequest::COMPRESSION_ZSTD, zstd_payload));

	auto current_gdeflate_tier = [&]() -> const char * {
		if (!ds->is_gpu_decompression_enabled()) {
			return "CPU_FALLBACK";
		}
		const int tier = ds->get_gpu_decompression_support_tier();
		if (tier == 2) {
			return "GPU_OPTIMIZED";
		}
		if (tier == 1) {
			return "GPU_FALLBACK";
		}
		return "NONE";
	};
	const char *gdeflate_tier = current_gdeflate_tier();
	const char *zstd_tier = zstd_tier_label(ds->get_zstd_support_tier());
	const godot::String adapter_name =
			godot::String(ds->get_gpu_adapter_info().get("adapter_name", "unknown"));
	std::printf("[zstd_throughput] adapter=%s gdeflate_tier=%s zstd_tier=%s\n",
			adapter_name.utf8().get_data(), gdeflate_tier, zstd_tier);
	std::printf("[zstd_throughput] note: NONE is the I/O control leg; DirectStorage uses "
			"BypassIO/unbuffered I/O on supported volumes, so an in-process OS-cache drop is not "
			"a reliable cold-cache control. Use a separate process after dropping the system file "
			"cache for a true cold leg.\n");
	std::fflush(stdout);

	auto measure_mode = [&](const char *p_mode, const char *p_gdeflate_tier,
			const char *p_zstd_tier, std::string &r_error) -> bool {
		std::printf("[zstd_throughput] mode=%s gdeflate_tier=%s zstd_tier=%s\n",
				p_mode, p_gdeflate_tier, p_zstd_tier);
		std::fflush(stdout);
		if (!compare_codec(ds, rd, none_payload, "NONE", p_zstd_tier, r_error)) {
			r_error = std::string(p_mode) + " " + r_error;
			return false;
		}
		if (!compare_codec(ds, rd, gdeflate_payload, "GDEFLATE", p_zstd_tier, r_error)) {
			r_error = std::string(p_mode) + " " + r_error;
			return false;
		}
		double zstd_probe_mib = 0.0;
		std::string probe_error;
		if (!run_batch(ds, rd, zstd_payload, false, zstd_probe_mib, probe_error)) {
			if (probe_error.find("requires DirectStorage 1.4") != std::string::npos) {
				r_error = "Zstd queue unavailable";
			} else {
				r_error = std::string(p_mode) + " ZSTD probe failed: " + probe_error;
			}
			return false;
		}
		if (!compare_codec(ds, rd, zstd_payload, "ZSTD", p_zstd_tier, r_error)) {
			r_error = std::string(p_mode) + " " + r_error;
			return false;
		}
		return true;
	};

	std::string mode_error;
	if (!measure_mode("GPU", gdeflate_tier, zstd_tier, mode_error)) {
		if (mode_error.find("Zstd queue unavailable") != std::string::npos) {
			GDEX_SKIP("DirectStorage 1.4 with an active Zstd queue is required for the ZSTD leg.");
		}
		GDEX_FAIL(mode_error);
		GDEX_ABORT_TEST("GPU throughput path failed");
	}

	auto restore_gpu_mode = std::make_shared<bool>(false);
	ctx.add_teardown([ds, restore_gpu_mode]() {
		if (*restore_gpu_mode) {
			ds->set_disable_gpu_decompression(false);
			ds->set_disable_gpu_decompression_metacommand(false);
			ds->set_force_software_fallback(false);
			ds->shutdown_ds();
			ds->initialize_ds();
		}
	});
	*restore_gpu_mode = true;

	// Keep GPU decompression enabled but force the reference implementation
	// instead of the driver's optimized metacommand. When the adapter supports
	// the optimized path for GDeflate, this is the same-tier GPU_FALLBACK leg.
	ds->set_disable_gpu_decompression_metacommand(true);
	ds->shutdown_ds();
	if (!ds->initialize_ds()) {
		GDEX_FAIL("DirectStorage reinitialization with the optimized metacommand disabled failed.");
		GDEX_ABORT_TEST("GPU_REFERENCE initialization failed");
	}
	const char *reference_gdeflate_tier = current_gdeflate_tier();
	const char *reference_zstd_tier = zstd_tier_label(ds->get_zstd_support_tier());
	if (!measure_mode("GPU_REFERENCE", reference_gdeflate_tier, reference_zstd_tier, mode_error)) {
		GDEX_FAIL(mode_error);
		GDEX_ABORT_TEST("GPU_REFERENCE throughput path failed");
	}

	// Force both built-in codecs onto DirectStorage's CPU fallback.
	ds->set_disable_gpu_decompression(true);
	ds->shutdown_ds();
	if (!ds->initialize_ds()) {
		GDEX_FAIL("DirectStorage reinitialization with GPU decompression disabled failed.");
		GDEX_ABORT_TEST("CPU_FALLBACK initialization failed");
	}
	if (ds->is_gpu_decompression_enabled()) {
		GDEX_SKIP("Could not force DirectStorage CPU fallback on this runtime.");
	}
	const char *cpu_zstd_tier = zstd_tier_label(ds->get_zstd_support_tier());
	if (!measure_mode("CPU_FALLBACK", "CPU_FALLBACK", cpu_zstd_tier, mode_error)) {
		GDEX_FAIL(mode_error);
		GDEX_ABORT_TEST("CPU_FALLBACK throughput path failed");
	}

	// Software backend: synchronous CPU decode into memory requests, no GPU
	// texture destination. This is the same decoder path the loader uses when
	// it falls back before a texture upload.
	ds->set_force_software_fallback(true);
	ds->shutdown_ds();
	if (!ds->initialize_ds()) {
		GDEX_FAIL("DirectStorage reinitialization with force_software_fallback failed.");
		GDEX_ABORT_TEST("SOFTWARE_FALLBACK initialization failed");
	}
	if (ds->get_active_backend_name() != "SoftwareFallback") {
		GDEX_FAIL("force_software_fallback did not select the software backend.");
		GDEX_ABORT_TEST("SOFTWARE_FALLBACK backend selection failed");
	}
	const godot::String software_backend = ds->get_active_backend_name();
	std::printf("[zstd_throughput] mode=SOFTWARE_FALLBACK backend=%s\n",
			software_backend.utf8().get_data());
	std::fflush(stdout);
	if (!compare_software_codec(ds, none_payload, "NONE", mode_error) ||
			!compare_software_codec(ds, gdeflate_payload, "GDEFLATE", mode_error) ||
			!compare_software_codec(ds, zstd_payload, "ZSTD", mode_error)) {
		GDEX_FAIL(mode_error);
		GDEX_ABORT_TEST("SOFTWARE_FALLBACK throughput path failed");
	}
}
