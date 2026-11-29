// tests/layered_format_tests.cpp
//
// Phase 1 format coverage for DSTex v3 layered containers and DSPkg v5
// layered textures. Pure format tests, no D3D12 required. Every case uses a
// disposable user:// scratch directory and removes its files in a teardown.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "formats/dspkg_format.h"
#include "formats/dstex_format.h"
#include "integration/ds_texture_cache.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/texture2d_array.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/typed_array.hpp>

#include <cstdint>
#include <cstring>

namespace {

constexpr int kWidth = 64;
constexpr int kHeight = 64;
constexpr int kMips = 2;
constexpr int kLayerCount = 4;
constexpr uint64_t kLayerNaturalBytes = 64ULL * 64ULL * 4ULL + 32ULL * 32ULL * 4ULL;

godot::String scratch_dir() {
	return "user://layered_format_tests";
}

godot::String scratch_file(const char *p_name) {
	return scratch_dir().path_join(p_name);
}

void prepare_scratch() {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const godot::String abs = ps != nullptr ? ps->globalize_path(scratch_dir()) : scratch_dir();
	godot::DirAccess::make_dir_recursive_absolute(abs);
}

void clear_scratch() {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const godot::String abs = ps != nullptr ? ps->globalize_path(scratch_dir()) : scratch_dir();
	// remove_absolute() cannot delete a non-empty directory; clear its files
	// first so teardown actually leaves no scratch behind.
	godot::Ref<godot::DirAccess> dir = godot::DirAccess::open(abs);
	if (dir.is_valid()) {
		godot::PackedStringArray names = dir->get_files();
		for (int i = 0; i < names.size(); ++i) {
			dir->remove(names[i]);
		}
	}
	godot::DirAccess::remove_absolute(abs);
}

godot::PackedByteArray make_layer(uint32_t p_seed) {
	godot::PackedByteArray data;
	data.resize(static_cast<int64_t>(kLayerNaturalBytes));
	uint8_t *writer = data.ptrw();
	uint32_t state = p_seed * 2654435761u + 1u;
	for (int64_t i = 0; i < data.size(); ++i) {
		state = state * 1664525u + 1013904223u;
		writer[i] = static_cast<uint8_t>(state >> 24);
	}
	return data;
}

godot::TypedArray<godot::PackedByteArray> make_layers(int p_count) {
	godot::TypedArray<godot::PackedByteArray> layers;
	for (int i = 0; i < p_count; ++i) {
		layers.push_back(make_layer(static_cast<uint32_t>(i + 1)));
	}
	return layers;
}

int64_t natural_chain_bytes(int p_width, int p_height, int p_format, int p_mips) {
	int64_t total = 0;
	int w = p_width;
	int h = p_height;
	for (int mip = 0; mip < p_mips; ++mip) {
		const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(
				static_cast<uint32_t>(w), static_cast<uint32_t>(h), p_format);
		if (layout.source_size == 0) {
			return -1;
		}
		total += static_cast<int64_t>(layout.source_size);
		w = w > 1 ? w / 2 : 1;
		h = h > 1 ? h / 2 : 1;
	}
	return total;
}

godot::TypedArray<godot::PackedByteArray> make_layers_of_size(int p_count, int64_t p_size) {
	godot::TypedArray<godot::PackedByteArray> layers;
	for (int i = 0; i < p_count; ++i) {
		godot::PackedByteArray data;
		data.resize(p_size);
		uint8_t *writer = data.ptrw();
		for (int64_t b = 0; b < p_size; ++b) {
			writer[b] = static_cast<uint8_t>((b + i * 31) & 0xFF);
		}
		layers.push_back(data);
	}
	return layers;
}

godot::Error write_valid_layered(const godot::String &p_path, int p_layers = kLayerCount, int p_compression = 1) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	return dstex->write_layered_to_file(p_path, make_layers(p_layers), kWidth, kHeight,
			godot::Image::FORMAT_RGBA8, kMips, p_compression);
}

// Mutates one byte in an on-disk header and returns the mutated path.
godot::String mutated_copy(const godot::String &p_src, const char *p_name,
		int64_t p_offset, uint8_t p_value) {
	godot::Ref<godot::FileAccess> src = godot::FileAccess::open(p_src, godot::FileAccess::READ);
	godot::PackedByteArray bytes = src->get_buffer(src->get_length());
	src->close();
	bytes.ptrw()[p_offset] = p_value;
	const godot::String out = scratch_file(p_name);
	godot::Ref<godot::FileAccess> dst = godot::FileAccess::open(out, godot::FileAccess::WRITE);
	dst->store_buffer(bytes);
	dst->close();
	return out;
}

} // namespace

GDEX_TEST_T(layered_format, dstex_v3_round_trip, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	const godot::String path = scratch_file("layered.dstex");
	GDEX_EXPECT_EQ(static_cast<int64_t>(write_valid_layered(path)), static_cast<int64_t>(godot::OK));

	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	const godot::Dictionary header = dstex->read_header(path);
	GDEX_EXPECT_FALSE(header.is_empty());
	if (header.is_empty()) {
		return;
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("version", 0)), int64_t(3));
	GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("depth_or_layers", 0)), int64_t(kLayerCount));
	GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("subresource_count", 0)), int64_t(kLayerCount * kMips));
	GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("texture_type", 0)),
			int64_t(DSTEX_TEXTURE_TYPE_2D_ARRAY));
	GDEX_EXPECT_TRUE((static_cast<uint64_t>(header.get("capabilities", 0)) & DSTEX_CAP_LAYERED) != 0);
	const godot::PackedInt64Array offsets = header.get("mip_offsets", godot::PackedInt64Array());
	const godot::PackedInt32Array uncompressed = header.get("mip_uncompressed_sizes", godot::PackedInt32Array());
	GDEX_EXPECT_EQ(static_cast<int64_t>(offsets.size()), int64_t(kLayerCount * kMips));
	GDEX_EXPECT_EQ(static_cast<int64_t>(uncompressed.size()), int64_t(kLayerCount * kMips));
	for (int64_t i = 0; i < offsets.size(); ++i) {
		GDEX_EXPECT_EQ(static_cast<uint64_t>(offsets[i]) % 512ULL, uint64_t(0));
		const int64_t expected = (i % kMips == 0) ? 16384 : 8192;
		GDEX_EXPECT_EQ(static_cast<int64_t>(uncompressed[i]), expected);
	}
}

GDEX_TEST_T(layered_format, none_chunked_and_format_mapping, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	const godot::String path = scratch_file("layered_none.dstex");
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	// 1 KiB chunks force a chunk table with NONE payloads.
	GDEX_EXPECT_EQ(static_cast<int64_t>(dstex->write_layered_to_file(path,
			make_layers(2), kWidth, kHeight, godot::Image::FORMAT_RGBA8, kMips, 0, false, false, 1)),
			static_cast<int64_t>(godot::OK));
	const godot::Dictionary header = dstex->read_header(path);
	GDEX_EXPECT_FALSE(header.is_empty());
	if (!header.is_empty()) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("compression_format", -1)),
				static_cast<int64_t>(DSCompressionFormat::NONE));
		GDEX_EXPECT_TRUE(static_cast<bool>(header.get("chunked", false)));
		const godot::PackedInt32Array sizes = header.get("mip_sizes", godot::PackedInt32Array());
		const godot::PackedInt32Array uncompressed = header.get("mip_uncompressed_sizes", godot::PackedInt32Array());
		GDEX_EXPECT_EQ(sizes.size(), uncompressed.size());
	}

	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBE9995)),
			int64_t(godot::RenderingDevice::DATA_FORMAT_E5B9G9R9_UFLOAT_PACK32));
	GDEX_EXPECT_EQ(static_cast<int64_t>(godot::DSTex::rd_format_to_godot_format(
			godot::RenderingDevice::DATA_FORMAT_E5B9G9R9_UFLOAT_PACK32)),
			int64_t(godot::Image::FORMAT_RGBE9995));
	GDEX_EXPECT_TRUE(godot::DSTex::is_format_supported(godot::Image::FORMAT_RGBE9995));
	const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(64, 64, godot::Image::FORMAT_RGBE9995);
	GDEX_EXPECT_EQ(static_cast<uint64_t>(layout.source_size), uint64_t(64 * 64 * 4));
}

GDEX_TEST_T(layered_format, adversarial_header_checks, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	const godot::String valid = scratch_file("valid.dstex");
	GDEX_EXPECT_EQ(static_cast<int64_t>(write_valid_layered(valid)), static_cast<int64_t>(godot::OK));

	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	// header.reserved (capabilities) is at byte 40; depth_or_layers at byte 56.
	// Clearing bit 17 while keeping depth 4 must fail closed.
	const godot::String no_cap = mutated_copy(valid, "no_cap.dstex", 40, 0x00);
	GDEX_EXPECT_TRUE(dstex->read_header(no_cap).is_empty());
	// Cap set but depth_or_layers = 1 must fail closed.
	const godot::String bad_depth = mutated_copy(valid, "bad_depth.dstex", 56, 0x01);
	GDEX_EXPECT_TRUE(dstex->read_header(bad_depth).is_empty());
	// Cap set but depth_or_layers beyond the layer cap must fail closed.
	godot::Ref<godot::FileAccess> src = godot::FileAccess::open(valid, godot::FileAccess::READ);
	godot::PackedByteArray bytes = src->get_buffer(src->get_length());
	src->close();
	bytes.ptrw()[56] = 0x00;
	bytes.ptrw()[57] = 0x20; // 8192 layers
	const godot::String huge = scratch_file("huge.dstex");
	godot::Ref<godot::FileAccess> out = godot::FileAccess::open(huge, godot::FileAccess::WRITE);
	out->store_buffer(bytes);
	out->close();
	GDEX_EXPECT_TRUE(dstex->read_header(huge).is_empty());

	// Mismatched layer sizes are rejected before any bytes are written.
	godot::TypedArray<godot::PackedByteArray> mismatched = make_layers(2);
	godot::PackedByteArray short_layer = mismatched[1];
	short_layer.resize(short_layer.size() - 16);
	mismatched[1] = short_layer;
	GDEX_EXPECT_NE(static_cast<int64_t>(dstex->write_layered_to_file(
			scratch_file("mismatch.dstex"), mismatched, kWidth, kHeight,
			godot::Image::FORMAT_RGBA8, kMips)), static_cast<int64_t>(godot::OK));
}

GDEX_TEST_T(layered_format, dspkg_v5_round_trip, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	const godot::String dstex_path = scratch_file("archive_source.dstex");
	GDEX_EXPECT_EQ(static_cast<int64_t>(write_valid_layered(dstex_path, 2)), static_cast<int64_t>(godot::OK));
	const godot::String archive_path = scratch_file("layered.dspkg");
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->create(archive_path)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->add_texture("res://lightmap_atlas.dstex", dstex_path)),
			static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->finalize()), static_cast<int64_t>(godot::OK));

	godot::Ref<godot::DSPkg> reader;
	reader.instantiate();
	GDEX_EXPECT_EQ(static_cast<int64_t>(reader->open(archive_path)), static_cast<int64_t>(godot::OK));
	const godot::Dictionary info = reader->get_entry_info("res://lightmap_atlas.dstex");
	GDEX_EXPECT_FALSE(info.is_empty());
	if (info.is_empty()) {
		return;
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("depth_or_layers", 0)), int64_t(2));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("texture_type", 0)),
			int64_t(DSTEX_TEXTURE_TYPE_2D_ARRAY));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("subresource_count", 0)), int64_t(2 * kMips));
	// The loader multiplies mip_count by depth_or_layers: mip_count must be
	// PER-LAYER, never the subresource total (the C1 contract bug).
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("mip_count", 0)), int64_t(kMips));
	GDEX_EXPECT_TRUE((static_cast<uint64_t>(info.get("capabilities", 0)) & DSPKG_CAP_LAYERED_TEXTURE) != 0);
	const godot::PackedInt64Array offsets = info.get("mip_offsets", godot::PackedInt64Array());
	GDEX_EXPECT_EQ(static_cast<int64_t>(offsets.size()), int64_t(2 * kMips));
	godot::Vector<godot::DSPkgMipEntry> mip_entries;
	GDEX_EXPECT_TRUE(reader->get_mip_entries_for_path("res://lightmap_atlas.dstex", mip_entries));
	GDEX_EXPECT_EQ(static_cast<int64_t>(mip_entries.size()), int64_t(2 * kMips));
}

GDEX_TEST_T(layered_format, format_and_layer_matrix, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	const int formats[] = {
		godot::Image::FORMAT_RGBA8,
		godot::Image::FORMAT_BPTC_RGBA,
		godot::Image::FORMAT_BPTC_RGBF,
		godot::Image::FORMAT_RGBE9995,
	};
	const int layer_counts[] = { 2, 4, 8 };
	const int mip_counts[] = { 1, 2 };
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	for (int fmt : formats) {
		for (int mips : mip_counts) {
			const int64_t natural = natural_chain_bytes(kWidth, kHeight, fmt, mips);
			GDEX_EXPECT_GT(natural, int64_t(0));
			if (natural <= 0) {
				continue;
			}
			for (int layers : layer_counts) {
				const godot::String path = scratch_file("matrix.dstex");
				const godot::Error err = dstex->write_layered_to_file(path,
						make_layers_of_size(layers, natural), kWidth, kHeight, fmt, mips, 1);
				GDEX_EXPECT_EQ(static_cast<int64_t>(err), static_cast<int64_t>(godot::OK));
				if (err != godot::OK) {
					continue;
				}
				const godot::Dictionary header = dstex->read_header(path);
				GDEX_EXPECT_FALSE(header.is_empty());
				if (header.is_empty()) {
					continue;
				}
				GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("depth_or_layers", 0)), int64_t(layers));
				GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("subresource_count", 0)), int64_t(layers * mips));
				const godot::PackedInt32Array sizes = header.get("mip_sizes", godot::PackedInt32Array());
				GDEX_EXPECT_EQ(static_cast<int64_t>(sizes.size()), int64_t(layers * mips));
			}
		}
	}
}

GDEX_TEST_T(layered_format, dspkg_2d_stays_byte_compatible, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	const godot::String path = scratch_file("plain.dstex");
	GDEX_EXPECT_EQ(static_cast<int64_t>(dstex->write_to_file(path, make_layer(1),
			kWidth, kHeight, godot::Image::FORMAT_RGBA8, kMips)),
			static_cast<int64_t>(godot::OK));
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->create(scratch_file("plain.dspkg"))), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->add_texture("res://plain.dstex", path)),
			static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->finalize()), static_cast<int64_t>(godot::OK));
	godot::Ref<godot::DSPkg> reader;
	reader.instantiate();
	GDEX_EXPECT_EQ(static_cast<int64_t>(reader->open(scratch_file("plain.dspkg"))), static_cast<int64_t>(godot::OK));
	const godot::Dictionary info = reader->get_entry_info("res://plain.dstex");
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("depth_or_layers", 0)), int64_t(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("texture_type", -1)), int64_t(DSTEX_TEXTURE_TYPE_2D));
	GDEX_EXPECT_TRUE((static_cast<uint64_t>(info.get("capabilities", 0)) & DSPKG_CAP_LAYERED_TEXTURE) == 0);
	// H1: standard multi-mip entries must report their real subresource count.
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("mip_count", 0)), int64_t(kMips));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("subresource_count", 0)), int64_t(kMips));
}

GDEX_TEST_T(layered_format, dspkg_v5_layered_capability_guard, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	const godot::String src = scratch_file("cap_src.dstex");
	GDEX_EXPECT_EQ(static_cast<int64_t>(write_valid_layered(src, 2)), static_cast<int64_t>(godot::OK));
	const godot::String archive = scratch_file("cap.dspkg");
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->create(archive)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->add_texture("res://cap_atlas.dstex", src)),
			static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->finalize()), static_cast<int64_t>(godot::OK));

	// DSPKG_CAP_LAYERED_TEXTURE is bit 8, i.e. byte 69 bit 0 of the v5 header.
	godot::Ref<godot::FileAccess> input = godot::FileAccess::open(archive, godot::FileAccess::READ);
	godot::PackedByteArray bytes = input->get_buffer(input->get_length());
	input->close();
	GDEX_EXPECT_GT(static_cast<int64_t>(bytes.size()), int64_t(69));
	bytes.ptrw()[69] &= static_cast<uint8_t>(~uint8_t(1));
	const godot::String no_cap = scratch_file("cap_missing.dspkg");
	godot::Ref<godot::FileAccess> output = godot::FileAccess::open(no_cap, godot::FileAccess::WRITE);
	output->store_buffer(bytes);
	output->close();

	godot::Ref<godot::DSPkg> reader;
	reader.instantiate();
	// Layered TLV with the capability cleared must fail closed.
	GDEX_EXPECT_NE(static_cast<int64_t>(reader->open(no_cap)), static_cast<int64_t>(godot::OK));
}

GDEX_TEST_T(layered_format, cache_keeps_base_texture_accessor, TAG_INTEGRATION) {
	(void)ctx;
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	cache->set_max_entries(8);
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});

	godot::Ref<godot::Texture2DArray> array_texture;
	array_texture.instantiate();
	godot::TypedArray<godot::Ref<godot::Image>> images;
	for (int i = 0; i < 2; ++i) {
		images.push_back(godot::Image::create(4, 4, false, godot::Image::FORMAT_RGBA8));
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(array_texture->create_from_images(images)),
			static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_TRUE(cache->store_texture("res://layered_cache_contract", array_texture,
			godot::DSTextureCache::CACHE_MODE_REUSE));

	// C2: the loader's REUSE path uses the base accessor because get_cached()
	// casts to Texture2D and cannot see a Texture2DArray.
	GDEX_EXPECT_TRUE(cache->get_cached_texture("res://layered_cache_contract",
			godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
	GDEX_EXPECT_FALSE(cache->get_cached("res://layered_cache_contract",
			godot::DSTextureCache::CACHE_MODE_REUSE).is_valid());
}

GDEX_TEST_T(layered_format, single_slice_array_contract, TAG_UNIT) {
	(void)ctx;
	prepare_scratch();
	ctx.add_teardown([]() { clear_scratch(); });

	// LightmapGI emits 2d_array_texture even when one atlas page suffices.
	const godot::String src = scratch_file("one_slice.dstex");
	GDEX_EXPECT_EQ(static_cast<int64_t>(write_valid_layered(src, 1)), static_cast<int64_t>(godot::OK));
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	const godot::Dictionary header = dstex->read_header(src);
	GDEX_EXPECT_FALSE(header.is_empty());
	GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("depth_or_layers", 0)), int64_t(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("texture_type", 0)),
			int64_t(DSTEX_TEXTURE_TYPE_2D_ARRAY));
	GDEX_EXPECT_EQ(static_cast<int64_t>(header.get("subresource_count", 0)), int64_t(kMips));

	const godot::String archive = scratch_file("one_slice.dspkg");
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->create(archive)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->add_texture("res://one_slice_atlas.dstex", src)),
			static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(builder->finalize()), static_cast<int64_t>(godot::OK));
	godot::Ref<godot::DSPkg> reader;
	reader.instantiate();
	GDEX_EXPECT_EQ(static_cast<int64_t>(reader->open(archive)), static_cast<int64_t>(godot::OK));
	const godot::Dictionary info = reader->get_entry_info("res://one_slice_atlas.dstex");
	GDEX_EXPECT_FALSE(info.is_empty());
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("depth_or_layers", 0)), int64_t(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("texture_type", 0)),
			int64_t(DSTEX_TEXTURE_TYPE_2D_ARRAY));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("mip_count", 0)), int64_t(kMips));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info.get("subresource_count", 0)), int64_t(kMips));
	GDEX_EXPECT_TRUE((static_cast<uint64_t>(info.get("capabilities", 0)) & DSPKG_CAP_LAYERED_TEXTURE) != 0);
}
