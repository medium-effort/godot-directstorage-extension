// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_tools.h"

#include <godot_cpp/classes/config_file.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <cstdint>
#include <limits>

namespace {

using namespace godot;

// scene/resources/compressed_texture.cpp, CompressedTexture2D::_load_data:
// "GST2", version, width, height, data format, mipmap limit, 3 reserved words.
constexpr int64_t CSTEX_HEADER_WORDS_BYTES = 36;
// CompressedTexture2D::load_image_from_file: data format, u16 width, u16 height,
// extra mip count, Image::Format.
constexpr int64_t CSTEX_IMAGE_HEADER_BYTES = 16;
constexpr uint32_t CSTEX_FORMAT_VERSION = 1;

int pixel_size_for_format(Image::Format p_format) {
	switch (p_format) {
		case Image::FORMAT_L8:
		case Image::FORMAT_R8:
			return 1;
		case Image::FORMAT_LA8:
		case Image::FORMAT_RG8:
		case Image::FORMAT_RGBA4444:
		case Image::FORMAT_RGB565:
		case Image::FORMAT_RH:
			return 2;
		case Image::FORMAT_RGB8:
			return 3;
		case Image::FORMAT_RGBA8:
		case Image::FORMAT_RF:
		case Image::FORMAT_RGBE9995:
		case Image::FORMAT_RGH:
			return 4;
		case Image::FORMAT_RGBH:
			return 6;
		case Image::FORMAT_RGF:
		case Image::FORMAT_RGBAH:
			return 8;
		case Image::FORMAT_RGBF:
			return 12;
		case Image::FORMAT_RGBAF:
			return 16;
		case Image::FORMAT_DXT1:
		case Image::FORMAT_DXT3:
		case Image::FORMAT_DXT5:
		case Image::FORMAT_RGTC_R:
		case Image::FORMAT_RGTC_RG:
		case Image::FORMAT_BPTC_RGBA:
		case Image::FORMAT_BPTC_RGBF:
		case Image::FORMAT_BPTC_RGBFU:
		case Image::FORMAT_ETC:
		case Image::FORMAT_ETC2_R11:
		case Image::FORMAT_ETC2_R11S:
		case Image::FORMAT_ETC2_RG11:
		case Image::FORMAT_ETC2_RG11S:
		case Image::FORMAT_ETC2_RGB8:
		case Image::FORMAT_ETC2_RGBA8:
		case Image::FORMAT_ETC2_RGB8A1:
		case Image::FORMAT_ETC2_RA_AS_RG:
		case Image::FORMAT_DXT5_RA_AS_RG:
		case Image::FORMAT_ASTC_4x4:
		case Image::FORMAT_ASTC_4x4_HDR:
		case Image::FORMAT_ASTC_8x8:
		case Image::FORMAT_ASTC_8x8_HDR:
			return 1;
		case Image::FORMAT_R16:
		case Image::FORMAT_R16I:
			return 2;
		case Image::FORMAT_RG16:
		case Image::FORMAT_RG16I:
			return 4;
		case Image::FORMAT_RGB16:
		case Image::FORMAT_RGB16I:
			return 6;
		case Image::FORMAT_RGBA16:
		case Image::FORMAT_RGBA16I:
			return 8;
		case Image::FORMAT_MAX:
		default:
			return 0;
	}
}

int format_rshift(Image::Format p_format) {
	// Image::get_format_pixel_rshift() in core/io/image.cpp.
	if (p_format == Image::FORMAT_ASTC_8x8) {
		return 2;
	}
	switch (p_format) {
		case Image::FORMAT_DXT1:
		case Image::FORMAT_RGTC_R:
		case Image::FORMAT_ETC:
		case Image::FORMAT_ETC2_R11:
		case Image::FORMAT_ETC2_R11S:
		case Image::FORMAT_ETC2_RGB8:
		case Image::FORMAT_ETC2_RGB8A1:
			return 1;
		default:
			return 0;
	}
}

bool is_ctex_path(const String &p_path) {
	return p_path.to_lower().ends_with(".ctex");
}

String find_imported_ctex(const String &p_source_res) {
	const String import_path = p_source_res + String(".import");
	Ref<ConfigFile> cfg;
	cfg.instantiate();
	if (cfg->load(import_path) != OK) {
		return String();
	}

	if (cfg->has_section("remap")) {
		const PackedStringArray keys = cfg->get_section_keys("remap");
		for (int i = 0; i < keys.size(); ++i) {
			const String key = keys[i];
			if (key != "path" && !key.begins_with("path.")) {
				continue;
			}
			const String candidate = String(cfg->get_value("remap", key, String())).strip_edges();
			if (is_ctex_path(candidate)) {
				return candidate;
			}
		}
	}

	if (cfg->has_section("deps")) {
		const Array dest_files = cfg->get_value("deps", "dest_files", Array());
		for (int i = 0; i < dest_files.size(); ++i) {
			const String candidate = String(dest_files[i]).strip_edges();
			if (is_ctex_path(candidate)) {
				return candidate;
			}
		}
		const Array files = cfg->get_value("deps", "files", Array());
		for (int i = 0; i < files.size(); ++i) {
			const String candidate = String(files[i]).strip_edges();
			if (is_ctex_path(candidate)) {
				return candidate;
			}
		}
	}

	return String();
}

} // namespace

namespace godot {

void DSTools::_bind_methods() {
	ClassDB::bind_static_method("DSTools", D_METHOD("estimate_imported_texture_bytes", "source_res"),
			&DSTools::estimate_imported_texture_bytes);
}

int64_t DSTools::estimate_imported_texture_bytes(const String &p_source_res) {
	if (!p_source_res.begins_with("res://")) {
		return 0;
	}
	const String ctex_path = find_imported_ctex(p_source_res);
	if (ctex_path.is_empty()) {
		return 0;
	}

	Ref<FileAccess> file = FileAccess::open(ctex_path, FileAccess::READ);
	if (file.is_null() || file->get_length() < CSTEX_HEADER_WORDS_BYTES + CSTEX_IMAGE_HEADER_BYTES) {
		return 0;
	}

	const PackedByteArray magic = file->get_buffer(4);
	if (magic.size() != 4 || magic[0] != 'G' || magic[1] != 'S' || magic[2] != 'T' || magic[3] != '2') {
		return 0; // "GST2" 2D; layered "GSTL" is deliberately out of scope.
	}
	if (file->get_32() > CSTEX_FORMAT_VERSION) {
		return 0;
	}

	const uint32_t width = file->get_32();
	const uint32_t height = file->get_32();
	file->get_32(); // data format flags
	file->get_32(); // mipmap limit
	file->get_32();
	file->get_32();
	file->get_32(); // three reserved words

	file->get_32(); // embedded image data format
	file->get_16(); // stored width
	file->get_16(); // stored height
	const uint32_t extra_mips = file->get_32();
	const Image::Format format = static_cast<Image::Format>(file->get_32());

	const int bytes_per_pixel = pixel_size_for_format(format);
	if (width == 0 || height == 0 || bytes_per_pixel == 0) {
		return 0;
	}

	uint64_t memory = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) *
			static_cast<uint64_t>(bytes_per_pixel);
	memory >>= format_rshift(format);

	// editor/scene/texture/texture_editor_plugin.cpp, TexturePreview:
	// each extra mip adds 25% of the previous increment (~1.333x for a full chain).
	double mipmap_multiplier = 1.0;
	double increment = 0.25;
	for (uint32_t i = 0; i < extra_mips; ++i) {
		mipmap_multiplier += increment;
		increment *= 0.25;
	}
	const double estimate = static_cast<double>(memory) * mipmap_multiplier;
	if (estimate > static_cast<double>(std::numeric_limits<int64_t>::max())) {
		return 0;
	}
	return static_cast<int64_t>(estimate);
}

} // namespace godot
