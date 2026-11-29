// tests/layered_gpu_verification_tests.cpp
//
// Final windowed D3D12 verification for the LightmapGI/.ctexarray plan:
// a layered v3 .dstex is uploaded by DirectStorage GPU GDeflate into a freshly
// created TEXTURE_TYPE_2D_ARRAY RenderingDevice texture and read back byte for
// byte on every layer. Run windowed with --rendering-driver d3d12
// --gpu-validation; headless/non-D3D12 hosts skip the hardware case.

#include "gdextest/assert.h"
#include "gdextest/engine.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "core/ds_request.h"
#include "formats/dstex_format.h"
#include "integration/ds_texture_cache.h"
#include "integration/ds_texture_pipeline_common.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/lightmap_gi.hpp>
#include <godot_cpp/classes/lightmap_gi_data.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/texture2d_array_rd.hpp>
#include <godot_cpp/classes/texture_layered.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/typed_array.hpp>

#include <cstdint>
#include <cstring>

namespace {

constexpr int kWidth = 64;
constexpr int kHeight = 64;
constexpr int kLayers = 4;
constexpr int64_t kLayerBytes = kWidth * kHeight * 4;

godot::PackedByteArray layer_pattern(int p_layer) {
	godot::PackedByteArray data;
	data.resize(kLayerBytes);
	uint8_t *bytes = data.ptrw();
	for (int64_t i = 0; i < kLayerBytes; ++i) {
		bytes[i] = static_cast<uint8_t>((i * 37 + p_layer * 91) & 0xFF);
	}
	return data;
}

godot::String fixture_path() {
	return godot::String("user://layered_gpu_verification.dstex");
}

godot::String chunked_fixture_path() {
	return godot::String("user://layered_gpu_chunked_verification.dstex");
}

} // namespace

GDEX_TEST_ASYNC_T(layered_gpu, gdeflate_upload_readback_every_layer,
		TAG_ASYNC | TAG_INTEGRATION | TAG_SLOW) {
#if !defined(_WIN32)
	(void)ctx;
	GDEX_SKIP("D3D12 layered GPU verification requires Windows.");
	co_return;
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr || !ds->initialize_ds() || !ds->is_d3d12_backend() ||
			!ds->is_gpu_decompression_enabled()) {
		GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver).");
		co_return;
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	godot::RenderingDevice *rd = rs != nullptr ? rs->get_rendering_device() : nullptr;
	if (rd == nullptr || !rs->is_on_render_thread()) {
		GDEX_SKIP("Layered GPU verification needs a D3D12 RenderingDevice on the render thread.");
		co_return;
	}

	godot::TypedArray<godot::PackedByteArray> layers;
	for (int i = 0; i < kLayers; ++i) {
		layers.push_back(layer_pattern(i));
	}
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	const godot::String path = fixture_path();
	GDEX_ASSERT_EQ(static_cast<int64_t>(writer->write_layered_to_file(
			path, layers, kWidth, kHeight, godot::Image::FORMAT_RGBA8, 1, 1)),
			static_cast<int64_t>(godot::OK));
	ctx.add_teardown([]() {
		// Win32 caches open handles on the fixture; shut the backend down before
		// deleting it, and globalize user:// so remove_absolute() targets a real
		// filesystem path.
		godot::DSContext *teardown_ds = godot::DSContext::get_singleton();
		if (teardown_ds != nullptr) {
			teardown_ds->shutdown_ds();
		}
		godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
		const godot::String abs = ps != nullptr ? ps->globalize_path(fixture_path()) : fixture_path();
		godot::DirAccess::remove_absolute(abs);
	});

	const godot::Dictionary header = writer->read_header(path);
	GDEX_ASSERT_FALSE(header.is_empty());
	GDEX_ASSERT_EQ(static_cast<int64_t>(header.get("depth_or_layers", 0)), int64_t(kLayers));
	GDEX_ASSERT_EQ(static_cast<int64_t>(header.get("subresource_count", 0)), int64_t(kLayers));

	godot::Ref<godot::RDTextureFormat> fmt =
			godot::dsgd_texture_pipeline::build_gpu_destination_texture_format(
					kWidth, kHeight, static_cast<uint32_t>(godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM), 1, kLayers);
	godot::Ref<godot::RDTextureView> view;
	view.instantiate();
	const godot::RID tex_rid = ds->create_destination_texture(fmt, view);
	GDEX_ASSERT_TRUE(tex_rid.is_valid());
	const uint64_t native_format = rd->get_driver_resource(
			godot::RenderingDevice::DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, tex_rid, 0);
	GDEX_ASSERT_NE(native_format, uint64_t(0));

	godot::PackedInt64Array mip_offsets = header.get("mip_offsets", godot::PackedInt64Array());
	godot::PackedInt32Array mip_sizes = header.get("mip_sizes", godot::PackedInt32Array());
	godot::PackedInt32Array mip_uncompressed = header.get("mip_uncompressed_sizes", godot::PackedInt32Array());
	godot::PackedInt32Array mip_pitches = header.get("mip_row_pitches", godot::PackedInt32Array());
	godot::PackedInt32Array mip_chunk_counts = header.get("mip_chunk_counts", godot::PackedInt32Array());
	godot::PackedInt64Array chunk_offsets = header.get("chunk_offsets", godot::PackedInt64Array());
	godot::PackedInt32Array chunk_compressed = header.get("chunk_compressed_sizes", godot::PackedInt32Array());
	godot::PackedInt32Array chunk_uncompressed = header.get("chunk_uncompressed_sizes", godot::PackedInt32Array());

	godot::dsgd_texture_pipeline::GpuUploadPlanInput plan;
	plan.file_path = &path;
	plan.width = kWidth;
	plan.height = kHeight;
	plan.pixel_format = static_cast<uint32_t>(godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
	plan.mip_count = 1;
	plan.array_layers = kLayers;
	// Derive the codec from the fixture instead of assuming GDeflate: an
	// incompressible layered fixture is stored as NONE.
	plan.compression_format = static_cast<uint8_t>(
			static_cast<int>(header.get("compression_format",
					static_cast<int>(godot::DSCompressionFormat::GDEFLATE))));
	plan.mip_offsets = &mip_offsets;
	plan.mip_sizes = &mip_sizes;
	plan.mip_uncompressed_sizes = &mip_uncompressed;
	plan.mip_row_pitches = &mip_pitches;
	plan.mip_chunk_counts = &mip_chunk_counts;
	plan.chunk_offsets = &chunk_offsets;
	plan.chunk_compressed_sizes = &chunk_compressed;
	plan.chunk_uncompressed_sizes = &chunk_uncompressed;

	godot::Vector<godot::Ref<godot::DSRequest>> uploads;
	GDEX_ASSERT_TRUE(godot::dsgd_texture_pipeline::build_gpu_upload_requests(
			plan, tex_rid, native_format, uploads));
	GDEX_ASSERT_EQ(uploads.size(), 1); // one whole-array request, 4 subresources
	GDEX_EXPECT_EQ(uploads[0]->get_first_subresource(), 0u);
	GDEX_EXPECT_EQ(uploads[0]->get_subresource_count(), static_cast<uint32_t>(kLayers));

	bool submitted = true;
	for (int i = 0; i < uploads.size(); ++i) {
		if (!ds->enqueue_request(uploads[i], false)) {
			submitted = false;
		}
	}
	GDEX_ASSERT_TRUE(submitted);
	ds->flush_batch();
	GDEX_EXPECT_TRUE(ds->wait_for_completion(5000));
	ds->collect_completed_results();
	for (int i = 0; i < uploads.size(); ++i) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(uploads[i]->get_status()),
				static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
	}

	// One frame for the GPU validation layer / render graph to settle before
	// readback, then compare every layer against its authored pattern.
	co_await ctx.await_frames(2);
	for (int layer = 0; layer < kLayers; ++layer) {
		const godot::PackedByteArray actual = rd->texture_get_data(tex_rid, static_cast<uint32_t>(layer));
		GDEX_ASSERT_EQ(actual.size(), kLayerBytes);
		const godot::PackedByteArray expected = layer_pattern(layer);
		GDEX_EXPECT_EQ(std::memcmp(actual.ptr(), expected.ptr(), static_cast<size_t>(kLayerBytes)), 0);
	}
	godot::DSTextureCache::release_owned_rid(tex_rid);
#endif
}

GDEX_TEST_ASYNC_T(layered_gpu, chunked_layered_upload_readback_every_layer,
		TAG_ASYNC | TAG_INTEGRATION | TAG_SLOW) {
#if !defined(_WIN32)
	(void)ctx;
	GDEX_SKIP("D3D12 layered GPU verification requires Windows.");
	co_return;
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr || !ds->initialize_ds() || !ds->is_d3d12_backend() ||
			!ds->is_gpu_decompression_enabled()) {
		GDEX_SKIP("D3D12 GPU decompression unavailable (headless or non-D3D12 driver).");
		co_return;
	}
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	godot::RenderingDevice *rd = rs != nullptr ? rs->get_rendering_device() : nullptr;
	if (rd == nullptr || !rs->is_on_render_thread()) {
		GDEX_SKIP("Layered GPU verification needs a D3D12 RenderingDevice on the render thread.");
		co_return;
	}

	godot::TypedArray<godot::PackedByteArray> layers;
	for (int i = 0; i < kLayers; ++i) {
		layers.push_back(layer_pattern(i));
	}
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	const godot::String path = chunked_fixture_path();
	// 1 KiB chunks force a multi-chunk table for every 16 KiB layer.
	GDEX_ASSERT_EQ(static_cast<int64_t>(writer->write_layered_to_file(
			path, layers, kWidth, kHeight, godot::Image::FORMAT_RGBA8, 1, 1,
			false, false, 1)), static_cast<int64_t>(godot::OK));
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	ctx.add_teardown([ps, ds]() {
		if (ds != nullptr) {
			ds->shutdown_ds();
		}
		godot::DirAccess::remove_absolute(ps != nullptr
				? ps->globalize_path(chunked_fixture_path()) : chunked_fixture_path());
	});

	const godot::Dictionary header = writer->read_header(path);
	GDEX_ASSERT_FALSE(header.is_empty());
	GDEX_ASSERT_TRUE(static_cast<bool>(header.get("chunked", false)));

	godot::Ref<godot::RDTextureFormat> fmt =
			godot::dsgd_texture_pipeline::build_gpu_destination_texture_format(
					kWidth, kHeight, static_cast<uint32_t>(godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM), 1, kLayers);
	godot::Ref<godot::RDTextureView> view;
	view.instantiate();
	const godot::RID tex_rid = ds->create_destination_texture(fmt, view);
	GDEX_ASSERT_TRUE(tex_rid.is_valid());
	const uint64_t native_format = rd->get_driver_resource(
			godot::RenderingDevice::DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, tex_rid, 0);
	GDEX_ASSERT_NE(native_format, uint64_t(0));

	godot::PackedInt64Array mip_offsets = header.get("mip_offsets", godot::PackedInt64Array());
	godot::PackedInt32Array mip_sizes = header.get("mip_sizes", godot::PackedInt32Array());
	godot::PackedInt32Array mip_uncompressed = header.get("mip_uncompressed_sizes", godot::PackedInt32Array());
	godot::PackedInt32Array mip_pitches = header.get("mip_row_pitches", godot::PackedInt32Array());
	godot::PackedInt32Array mip_chunk_counts = header.get("mip_chunk_counts", godot::PackedInt32Array());
	godot::PackedInt64Array chunk_offsets = header.get("chunk_offsets", godot::PackedInt64Array());
	godot::PackedInt32Array chunk_compressed = header.get("chunk_compressed_sizes", godot::PackedInt32Array());
	godot::PackedInt32Array chunk_uncompressed = header.get("chunk_uncompressed_sizes", godot::PackedInt32Array());

	godot::dsgd_texture_pipeline::GpuUploadPlanInput plan;
	plan.file_path = &path;
	plan.width = kWidth;
	plan.height = kHeight;
	plan.pixel_format = static_cast<uint32_t>(godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
	plan.mip_count = 1;
	plan.array_layers = kLayers;
	plan.chunked = true;
	plan.compression_format = static_cast<uint8_t>(
			static_cast<int>(header.get("compression_format",
					static_cast<int>(godot::DSCompressionFormat::GDEFLATE))));
	plan.mip_offsets = &mip_offsets;
	plan.mip_sizes = &mip_sizes;
	plan.mip_uncompressed_sizes = &mip_uncompressed;
	plan.mip_row_pitches = &mip_pitches;
	plan.mip_chunk_counts = &mip_chunk_counts;
	plan.chunk_offsets = &chunk_offsets;
	plan.chunk_compressed_sizes = &chunk_compressed;
	plan.chunk_uncompressed_sizes = &chunk_uncompressed;

	godot::Vector<godot::Ref<godot::DSRequest>> uploads;
	GDEX_ASSERT_TRUE(godot::dsgd_texture_pipeline::build_gpu_upload_requests(
			plan, tex_rid, native_format, uploads));
	// One row-band request per chunk per layer, not a single whole-array one.
	GDEX_EXPECT_GT(uploads.size(), kLayers);
	bool submitted = true;
	for (int i = 0; i < uploads.size(); ++i) {
		if (!ds->enqueue_request(uploads[i], false)) {
			submitted = false;
		}
	}
	GDEX_ASSERT_TRUE(submitted);
	ds->flush_batch();
	GDEX_EXPECT_TRUE(ds->wait_for_completion(5000));
	ds->collect_completed_results();
	for (int i = 0; i < uploads.size(); ++i) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(uploads[i]->get_status()),
				static_cast<int64_t>(godot::DSRequest::STATUS_COMPLETED));
	}

	co_await ctx.await_frames(2);
	for (int layer = 0; layer < kLayers; ++layer) {
		const godot::PackedByteArray actual = rd->texture_get_data(tex_rid, static_cast<uint32_t>(layer));
		GDEX_ASSERT_EQ(actual.size(), kLayerBytes);
		const godot::PackedByteArray expected = layer_pattern(layer);
		GDEX_EXPECT_EQ(std::memcmp(actual.ptr(), expected.ptr(), static_cast<size_t>(kLayerBytes)), 0);
	}
	godot::DSTextureCache::release_owned_rid(tex_rid);
#endif
}

GDEX_TEST_ASYNC_T(layered_gpu, lightmapgi_scene_accepts_layered_rd,
		TAG_ASYNC | TAG_INTEGRATION | TAG_SLOW) {
#if !defined(_WIN32)
	(void)ctx;
	GDEX_SKIP("D3D12 layered LightmapGI verification requires Windows.");
	co_return;
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr || !ds->initialize_ds() || !ds->is_d3d12_backend()) {
		GDEX_SKIP("D3D12 unavailable (headless or non-D3D12 driver).");
		co_return;
	}
	godot::SceneTree *tree = gdextest::engine_tree(ctx);
	if (tree == nullptr || tree->get_root() == nullptr) {
		GDEX_SKIP("No live SceneTree for the LightmapGI scene check.");
		co_return;
	}

	godot::Ref<godot::RDTextureFormat> fmt =
			godot::dsgd_texture_pipeline::build_gpu_destination_texture_format(
					8, 8, static_cast<uint32_t>(godot::RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM), 1, 2);
	godot::Ref<godot::RDTextureView> view;
	view.instantiate();
	const godot::RID tex_rid = ds->create_destination_texture(fmt, view);
	GDEX_ASSERT_TRUE(tex_rid.is_valid());

	godot::Ref<godot::Texture2DArrayRD> tex_rd;
	tex_rd.instantiate();
	tex_rd->set_texture_rd_rid(tex_rid);
	godot::Ref<godot::LightmapGIData> data;
	data.instantiate();
	godot::TypedArray<godot::Ref<godot::TextureLayered>> textures;
	textures.push_back(tex_rd);
	data->set_lightmap_textures(textures);

	godot::LightmapGI *node = memnew(godot::LightmapGI);
	node->set_light_data(data);
	tree->get_root()->add_child(node);
	co_await ctx.await_frames(3);

	godot::Ref<godot::LightmapGIData> stored = node->get_light_data();
	GDEX_ASSERT_TRUE(stored.is_valid());
	GDEX_EXPECT_EQ(stored->get_lightmap_textures().size(), 1);
	GDEX_EXPECT_TRUE(stored->get_lightmap_textures()[0] == tex_rd);

	// Drop the scene references before releasing the device RID.
	tree->get_root()->remove_child(node);
	node->queue_free();
	godot::TypedArray<godot::Ref<godot::TextureLayered>> empty;
	data->set_lightmap_textures(empty);
	tex_rd.unref();
	godot::DSTextureCache::release_owned_rid(tex_rid);
#endif
}
