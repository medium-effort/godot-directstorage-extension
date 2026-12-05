// Unit coverage for DSTools::estimate_imported_texture_bytes.
//
// The estimator must reproduce the exact number Godot's texture inspector
// shows for an imported .ctex, while reading only the binary header. Fixtures
// are tiny synthetic .ctex files written under res://.godot, so these cases
// need no Godot import pass, GPU device or backend.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "tools/ds_tools.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/project_settings.hpp>

namespace {

using namespace godot;

const char *const kFixtureDir = "res://.godot/dstools_tests";
const char *const kSourceName = "hero.png";

String source_path() {
	return String(kFixtureDir).path_join(kSourceName);
}

String ctex_path() {
	return String(kFixtureDir).path_join("hero.ctex");
}

void ensure_dir() {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const String global_dir = settings ? settings->globalize_path(kFixtureDir) : String(kFixtureDir);
	(void)DirAccess::make_dir_recursive_absolute(global_dir);
}

void write_file(const String &p_path, const PackedByteArray &p_bytes) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	if (file.is_null()) {
		return;
	}
	file->store_buffer(p_bytes);
	file->close();
}

void write_text(const String &p_path, const String &p_text) {
	write_file(p_path, p_text.to_utf8_buffer());
}

// 36-byte GST2 file header + 16-byte embedded image header, exactly the
// fields CompressedTexture2D::_load_data and load_image_from_file read.
PackedByteArray make_ctex(uint32_t p_width, uint32_t p_height, uint32_t p_extra_mips,
		uint32_t p_format, uint32_t p_version = 1, bool p_bad_magic = false) {
	PackedByteArray data;
	data.resize(52);
	data[0] = p_bad_magic ? 'X' : 'G';
	data[1] = 'S';
	data[2] = 'T';
	data[3] = '2';
	data.encode_u32(4, p_version);
	data.encode_u32(8, p_width);
	data.encode_u32(12, p_height);
	data.encode_u32(36, 0); // embedded data format
	data.encode_u16(40, static_cast<uint16_t>(p_width));
	data.encode_u16(42, static_cast<uint16_t>(p_height));
	data.encode_u32(44, p_extra_mips);
	data.encode_u32(48, p_format);
	return data;
}

void write_import_sidecar(const String &p_ctex) {
	const String text = String("[remap]\n\npath=\"") + p_ctex + String("\"\n\n[deps]\n\ndest_files=[\"") + p_ctex + String("\"]\n");
	write_text(source_path() + String(".import"), text);
}

void cleanup_fixture() {
	const String paths[] = { source_path() + String(".import"), ctex_path() };
	for (const String &path : paths) {
		if (FileAccess::file_exists(path)) {
			DirAccess::remove_absolute(path);
		}
	}
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const String global_dir = settings ? settings->globalize_path(kFixtureDir) : String(kFixtureDir);
	DirAccess::remove_absolute(global_dir);
}

} // namespace

GDEX_TEST_T(dstools, compressed_footprint_includes_full_mip_chain, TAG_UNIT) {
	ensure_dir();
	ctx.add_teardown([]() { cleanup_fixture(); }); // LIFO teardown; files die with the fixture.
	write_import_sidecar(ctex_path());
	// 64*64 DXT1 = 2048 bytes; six extra mips multiply by 1.3330078125.
	write_file(ctex_path(), make_ctex(64, 64, 6, static_cast<uint32_t>(Image::FORMAT_DXT1)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(2730), DSTools::estimate_imported_texture_bytes(source_path()));
}

GDEX_TEST_T(dstools, uncompressed_footprint_without_mips, TAG_UNIT) {
	ensure_dir();
	ctx.add_teardown([]() { cleanup_fixture(); });
	write_import_sidecar(ctex_path());
	write_file(ctex_path(), make_ctex(128, 128, 0, static_cast<uint32_t>(Image::FORMAT_RGBA8)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(65536), DSTools::estimate_imported_texture_bytes(source_path()));
}

GDEX_TEST_T(dstools, bad_header_and_missing_sidecar_return_zero, TAG_UNIT) {
	ensure_dir();
	ctx.add_teardown([]() { cleanup_fixture(); });

	write_import_sidecar(ctex_path());
	write_file(ctex_path(), make_ctex(64, 64, 0, static_cast<uint32_t>(Image::FORMAT_DXT1), 1, true));
	GDEX_EXPECT_EQ(static_cast<int64_t>(0), DSTools::estimate_imported_texture_bytes(source_path()));

	write_file(ctex_path(), make_ctex(64, 64, 0, static_cast<uint32_t>(Image::FORMAT_DXT1), 2));
	GDEX_EXPECT_EQ(static_cast<int64_t>(0), DSTools::estimate_imported_texture_bytes(source_path()));

	DirAccess::remove_absolute(source_path() + String(".import"));
	GDEX_EXPECT_EQ(static_cast<int64_t>(0), DSTools::estimate_imported_texture_bytes(source_path()));
}
