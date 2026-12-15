// Archive round trip for chunked textures: DSPkg must stage a chunked v3 source
// with its chunk table in a v5 archive, and the archived chunks must decode back
// to the source pixels.
//
// This is the packaging half of the chunking feature: the loader already reads
// chunk tables from DSPkg entry info, but until now the builder rejected chunked
// sources outright.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "compression/gdeflate_decompressor.h"
#include "formats/dspkg_format.h"
#include "formats/dstex_format.h"
#include "integration/ds_preloader.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <algorithm>
#include <cstring>

namespace {

constexpr int kWidth = 64;
constexpr int kHeight = 64;
constexpr int kMips = 2;
constexpr uint64_t kArchiveId = 0x5EED1234ULL;

godot::PackedByteArray make_chain() {
	godot::PackedByteArray data;
	int w = kWidth;
	int h = kHeight;
	for (int i = 0; i < kMips; ++i) {
		godot::Ref<godot::Image> mip = godot::Image::create(w, h, false, godot::Image::FORMAT_RGBA8);
		mip->fill(godot::Color(0.2f * static_cast<float>(i + 1), 0.4f, 0.7f, 1.0f));
		godot::PackedByteArray bytes = mip->get_data();
		for (int64_t b = 0; b < bytes.size(); ++b) {
			bytes[b] = static_cast<uint8_t>((bytes[b] + b * 23 + i * 11) & 0xFF);
		}
		data.append_array(bytes);
		w = std::max(1, w / 2);
		h = std::max(1, h / 2);
	}
	return data;
}

void track_cleanup(::gdextest::TestContext &ctx, std::initializer_list<const char *> p_paths) {
	for (const char *p : p_paths) {
		const godot::String path(p);
		ctx.add_teardown([path]() {
			godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
			if (ps != nullptr) {
				godot::DirAccess::remove_absolute(ps->globalize_path(path));
			}
		});
	}
}

} // namespace

GDEX_TEST_T(chunked_dspkg, chunked_texture_archive_round_trip, TAG_INTEGRATION) {
	const char *src_path = "user://gdextest_chunked_src.dstex";
	const char *archive_path = "user://gdextest_chunked_archive.dspkg";
	track_cleanup(ctx, { src_path, archive_path });

	const godot::PackedByteArray source = make_chain();
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_EQ(dstex->write_to_file(godot::String(src_path), source, kWidth, kHeight,
						   godot::Image::FORMAT_RGBA8, kMips, 1, false, false, 0, 0, 0, 1),
			godot::OK);
	const godot::Dictionary src_header = dstex->read_header(godot::String(src_path));
	GDEX_ASSERT_TRUE(!src_header.is_empty());
	GDEX_ASSERT_TRUE(static_cast<bool>(src_header["chunked"]));
	const godot::PackedInt32Array src_counts = src_header["mip_chunk_counts"];
	const godot::PackedInt32Array src_compressed = src_header["chunk_compressed_sizes"];
	const godot::PackedInt32Array src_uncompressed = src_header["chunk_uncompressed_sizes"];

	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_ASSERT_EQ(builder->create(godot::String(archive_path), kArchiveId), godot::OK);
	GDEX_ASSERT_EQ(builder->add_texture(godot::String("res://chunked_texture.dstex"),
						   godot::String(src_path), godot::Dictionary()),
			godot::OK);
	GDEX_ASSERT_EQ(builder->finalize(), godot::OK);

	godot::Ref<godot::DSPkg> reader;
	reader.instantiate();
	GDEX_ASSERT_EQ(reader->open(godot::String(archive_path), kArchiveId), godot::OK);
	const godot::Dictionary info = reader->get_entry_info(godot::String("res://chunked_texture.dstex"));
	GDEX_ASSERT_TRUE(!info.is_empty());
	GDEX_EXPECT_EQ(static_cast<int64_t>(info["format_version"]), static_cast<int64_t>(5));
	GDEX_EXPECT_TRUE(static_cast<bool>(info["chunked"]));
	GDEX_EXPECT_EQ(static_cast<int64_t>(info["mip_count"]), static_cast<int64_t>(kMips));

	const godot::PackedInt32Array counts = info["mip_chunk_counts"];
	const godot::PackedInt64Array offsets = info["chunk_offsets"];
	const godot::PackedInt32Array compressed = info["chunk_compressed_sizes"];
	const godot::PackedInt32Array uncompressed = info["chunk_uncompressed_sizes"];
	GDEX_EXPECT_TRUE(counts == src_counts);
	GDEX_EXPECT_TRUE(compressed == src_compressed);
	GDEX_EXPECT_TRUE(uncompressed == src_uncompressed);
	GDEX_ASSERT_EQ(offsets.size(), compressed.size());

	// Decode the archived chunks and compare with the source chain.
	godot::Ref<godot::FileAccess> archive = godot::FileAccess::open(godot::String(archive_path), godot::FileAccess::READ);
	GDEX_ASSERT_TRUE(archive.is_valid());
	godot::Ref<godot::GDeflateDecompressor> decompressor;
	decompressor.instantiate();
	const godot::PackedInt32Array pitches = info["mip_row_pitches"];
	int64_t cursor = 0;
	int64_t source_offset = 0;
	int w = kWidth;
	int h = kHeight;
	for (int mip = 0; mip < kMips; ++mip) {
		const godot::DSTexMipLayout layout = godot::DSTex::get_mip_layout(w, h, godot::Image::FORMAT_RGBA8);
		godot::PackedByteArray footprint;
		footprint.resize(static_cast<int64_t>(layout.footprint_size));
		uint64_t rows_written = 0;
		GDEX_ASSERT_TRUE(pitches[mip] == static_cast<int32_t>(layout.row_pitch));
		for (int32_t c = 0; c < counts[mip]; ++c, ++cursor) {
			archive->seek(static_cast<uint64_t>(offsets[cursor]));
			godot::PackedByteArray chunk = archive->get_buffer(static_cast<int64_t>(compressed[cursor]));
			GDEX_ASSERT_EQ(chunk.size(), static_cast<int64_t>(compressed[cursor]));
			godot::PackedByteArray decoded = decompressor->decompress(chunk, static_cast<uint32_t>(uncompressed[cursor]));
			GDEX_ASSERT_EQ(decoded.size(), static_cast<int64_t>(uncompressed[cursor]));
			GDEX_ASSERT_TRUE(rows_written + static_cast<uint64_t>(uncompressed[cursor]) / layout.row_pitch <= layout.row_count);
			memcpy(footprint.ptrw() + rows_written * layout.row_pitch, decoded.ptr(), decoded.size());
			rows_written += static_cast<uint64_t>(uncompressed[cursor]) / layout.row_pitch;
		}
		GDEX_ASSERT_EQ(rows_written, layout.row_count);
		godot::PackedByteArray natural = godot::DSTex::unpad_footprint_mip(footprint, w, h, godot::Image::FORMAT_RGBA8);
		GDEX_ASSERT_EQ(natural.size(), static_cast<int64_t>(layout.source_size));
		GDEX_EXPECT_TRUE(memcmp(natural.ptr(), source.ptr() + source_offset, static_cast<size_t>(natural.size())) == 0);
		source_offset += natural.size();
		w = std::max(1, w / 2);
		h = std::max(1, h / 2);
	}
	archive->close();
	GDEX_EXPECT_EQ(source_offset, source.size());
}

GDEX_TEST_T(chunked_dspkg, prewarm_sequence_round_trip, TAG_INTEGRATION) {
	const char *src_path = "user://gdextest_sequence_src.dstex";
	const char *archive_path = "user://gdextest_sequence_archive.dspkg";
	track_cleanup(ctx, { src_path, archive_path });

	const godot::PackedByteArray source = make_chain();
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_EQ(dstex->write_to_file(godot::String(src_path), source, kWidth, kHeight,
						   godot::Image::FORMAT_RGBA8, kMips, 1, false, false, 0, 0, 0, 1),
			godot::OK);

	godot::PackedStringArray deps;
	deps.push_back("res://sequence_a.dstex");
	deps.push_back("res://sequence_b.dstex");

	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_ASSERT_EQ(builder->create(godot::String(archive_path), kArchiveId), godot::OK);
	GDEX_ASSERT_EQ(builder->add_texture(godot::String("res://sequence_a.dstex"),
						   godot::String(src_path), godot::Dictionary()),
			godot::OK);
	GDEX_ASSERT_EQ(builder->add_texture(godot::String("res://sequence_b.dstex"),
						   godot::String(src_path), godot::Dictionary()),
			godot::OK);
	GDEX_ASSERT_EQ(builder->set_scene_dependencies("res://sequence_scene.tscn", deps), godot::OK);

	godot::PackedStringArray ordered;
	ordered.push_back("res://sequence_b.dstex");
	ordered.push_back("res://sequence_a.dstex");
	GDEX_ASSERT_EQ(builder->set_prewarm_sequence("res://sequence_scene.tscn", ordered, 1), godot::OK);
	// A boot count past the entry count is clamped by the builder.
	godot::PackedStringArray clamped;
	clamped.push_back("res://sequence_a.dstex");
	GDEX_ASSERT_EQ(builder->set_prewarm_sequence("res://clamped_scene.tscn", clamped, 99), godot::OK);
	// An unknown path is dropped; an empty sequence erases the scene.
	godot::PackedStringArray unknown;
	unknown.push_back("res://not_in_archive.dstex");
	GDEX_ASSERT_EQ(builder->set_prewarm_sequence("res://unknown_scene.tscn", unknown, 0), godot::OK);
	GDEX_ASSERT_EQ(builder->finalize(), godot::OK);

	godot::Ref<godot::DSPkg> reader;
	reader.instantiate();
	GDEX_ASSERT_EQ(reader->open(godot::String(archive_path), kArchiveId), godot::OK);
	GDEX_ASSERT_TRUE(reader->has_scene_dependencies());
	GDEX_EXPECT_TRUE(reader->get_scene_dependencies("res://sequence_scene.tscn") == deps);
	GDEX_ASSERT_TRUE(reader->has_prewarm_sequences());
	GDEX_ASSERT_TRUE(reader->has_prewarm_sequence("res://sequence_scene.tscn"));
	GDEX_EXPECT_FALSE(reader->has_prewarm_sequence("res://unknown_scene.tscn"));

	const godot::Dictionary sequence = reader->get_prewarm_sequence("res://sequence_scene.tscn");
	GDEX_ASSERT_TRUE(!sequence.is_empty());
	GDEX_EXPECT_TRUE((godot::PackedStringArray)sequence["paths"] == ordered);
	GDEX_EXPECT_EQ(static_cast<int64_t>(sequence["boot_count"]), static_cast<int64_t>(1));

	const godot::Dictionary clamped_sequence = reader->get_prewarm_sequence("res://clamped_scene.tscn");
	GDEX_ASSERT_TRUE(!clamped_sequence.is_empty());
	GDEX_EXPECT_EQ(static_cast<int64_t>(clamped_sequence["boot_count"]), static_cast<int64_t>(1));

	GDEX_EXPECT_TRUE(reader->get_prewarm_sequence("res://missing_scene.tscn").is_empty());
}

GDEX_TEST_T(chunked_dspkg, prewarm_sequence_resolution_order, TAG_INTEGRATION) {
	const char *src_path = "user://gdextest_sequence_order_src.dstex";
	const char *archive_path = "res://gdextest_sequence_order.dspkg";
	const char *archive_name = "gdextest_sequence_order.dspkg";
	const char *scene_path = "res://sequence_order_scene.tscn";
	track_cleanup(ctx, { src_path, archive_path });

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	struct SavedSetting {
		godot::String key;
		bool had = false;
		godot::Variant prev;
	};
	std::vector<SavedSetting> saved;
	auto save_setting = [&](const char *key) {
		SavedSetting s;
		s.key = key;
		s.had = ps->has_setting(key);
		s.prev = s.had ? ps->get_setting(key) : godot::Variant();
		saved.push_back(s);
	};
	save_setting("dsgd_extension/force_archive_resolution");
	save_setting("dsgd_extension/archive_name");
	save_setting("dsgd_extension/prewarm_resolution");
	ctx.add_teardown([ps, saved]() {
		for (const SavedSetting &s : saved) {
			if (s.had) {
				ps->set_setting(s.key, s.prev);
			} else {
				ps->clear(s.key);
			}
		}
	});
	ps->set_setting("dsgd_extension/force_archive_resolution", true);
	ps->set_setting("dsgd_extension/archive_name", godot::String(archive_name));

	const godot::PackedByteArray source = make_chain();
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	GDEX_ASSERT_EQ(dstex->write_to_file(godot::String(src_path), source, kWidth, kHeight,
						   godot::Image::FORMAT_RGBA8, kMips, 1, false, false, 0, 0, 0, 1),
			godot::OK);

	const godot::String a("res://sequence_a.png");
	const godot::String b("res://sequence_b.png");
	const godot::String c("res://sequence_c.png");
	godot::PackedStringArray deps;
	deps.push_back(a);
	deps.push_back(b);
	deps.push_back(c);
	godot::PackedStringArray sequence_order;
	sequence_order.push_back(c);
	sequence_order.push_back(a);
	sequence_order.push_back(b);

	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	GDEX_ASSERT_EQ(builder->create(godot::String(archive_path), kArchiveId), godot::OK);
	GDEX_ASSERT_EQ(builder->add_texture(a, godot::String(src_path), godot::Dictionary()), godot::OK);
	GDEX_ASSERT_EQ(builder->add_texture(b, godot::String(src_path), godot::Dictionary()), godot::OK);
	GDEX_ASSERT_EQ(builder->add_texture(c, godot::String(src_path), godot::Dictionary()), godot::OK);
	GDEX_ASSERT_EQ(builder->set_scene_dependencies(godot::String(scene_path), deps), godot::OK);
	GDEX_ASSERT_EQ(builder->set_prewarm_sequence(godot::String(scene_path), sequence_order, 1), godot::OK);
	GDEX_ASSERT_EQ(builder->finalize(), godot::OK);

	auto collect = [&](const char *mode) {
		ps->set_setting("dsgd_extension/prewarm_resolution", godot::String(mode));
		godot::DSPreloader::clear_scene_deps_cache();
		return godot::DSPreloader::collect_scene_textures_native(godot::String(scene_path));
	};
	// The published source is what a release leg reports; assert it alongside
	// the order so a tier that silently fell through to crawl cannot pass.
	auto source_is = [&](const char *expected) {
		return godot::DSPreloader::get_last_prewarm_source() == godot::String(expected);
	};

	GDEX_EXPECT_TRUE(collect("sequence") == sequence_order);
	GDEX_EXPECT_TRUE(source_is("sequence"));
	GDEX_EXPECT_TRUE(collect("index") == deps);
	GDEX_EXPECT_TRUE(source_is("index"));
	GDEX_EXPECT_TRUE(collect("auto") == sequence_order);
	GDEX_EXPECT_TRUE(source_is("sequence"));
	GDEX_EXPECT_TRUE(collect("crawl").is_empty());
	GDEX_EXPECT_TRUE(source_is("crawl"));
	ps->set_setting("dsgd_extension/prewarm_resolution", "sequence");
	godot::DSPreloader::clear_scene_deps_cache();
	const godot::Dictionary sequence_info = godot::DSPreloader::get_scene_prewarm_boot_info(godot::String(scene_path));
	GDEX_EXPECT_EQ(static_cast<int64_t>(sequence_info.get("boot_count", -1)), static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(godot::PackedStringArray(sequence_info.get("paths", godot::PackedStringArray())) == sequence_order);
	GDEX_EXPECT_STR_EQ(godot::String(sequence_info.get("source", "")), godot::String("sequence"));
	ps->set_setting("dsgd_extension/prewarm_resolution", "index");
	godot::DSPreloader::clear_scene_deps_cache();
	const godot::Dictionary index_info = godot::DSPreloader::get_scene_prewarm_boot_info(godot::String(scene_path));
	GDEX_EXPECT_EQ(static_cast<int64_t>(index_info.get("boot_count", -1)), static_cast<int64_t>(0));
	GDEX_EXPECT_STR_EQ(godot::String(index_info.get("source", "")), godot::String("index"));
	ps->set_setting("dsgd_extension/prewarm_resolution", "auto");
}

GDEX_TEST_T(chunked_dspkg, prewarm_capture_recorder, TAG_UNIT) {
	(void)ctx;
	godot::DSPreloader::begin_prewarm_capture(2);
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_prewarm_capture_active());
	godot::DSPreloader::record_prewarm_capture_path("res://cap_a.png");
	godot::DSPreloader::advance_prewarm_capture_frame();
	GDEX_EXPECT_TRUE(godot::DSPreloader::is_prewarm_capture_active());
	godot::DSPreloader::record_prewarm_capture_path("res://cap_b.png");
	godot::DSPreloader::record_prewarm_capture_path("res://cap_a.png");
	godot::DSPreloader::advance_prewarm_capture_frame();
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_prewarm_capture_active());
	godot::DSPreloader::record_prewarm_capture_path("res://cap_c.png");
	const godot::Dictionary result = godot::DSPreloader::take_prewarm_capture_result();
	const godot::PackedStringArray paths = result.get("paths", godot::PackedStringArray());
	const godot::PackedInt32Array frames = result.get("first_frames", godot::PackedInt32Array());
	GDEX_EXPECT_EQ(static_cast<int64_t>(paths.size()), static_cast<int64_t>(2));
	GDEX_EXPECT_STR_EQ(godot::String(paths[0]), godot::String("res://cap_a.png"));
	GDEX_EXPECT_STR_EQ(godot::String(paths[1]), godot::String("res://cap_b.png"));
	GDEX_EXPECT_EQ(static_cast<int64_t>(frames[0]), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(frames[1]), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(result.get("frames", 0)), static_cast<int64_t>(2));
	GDEX_EXPECT_FALSE(godot::DSPreloader::is_prewarm_capture_active());
}
