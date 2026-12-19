# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0

@tool
class_name ResourceImporterDirectStorageTexture2DArray
extends EditorImportPlugin

## Imports a stacked sprite sheet (a LightmapGI atlas in particular) as a
## layered DirectStorage .dstex container (v3 2D_ARRAY). It is deliberately a
## LOW priority importer so ordinary 2D assets keep Godot's texture importer or
## the DirectStorage 2D importer; selecting it is always explicit (Import dock,
## migration dialog, or LightmapGI re-bake auto-conversion).

const LOG_PREFIX := "[DirectStorage Layered Importer] "
const FORMAT_VERSION := 1
const MAX_DIMENSION := 16384
const COLOR_SPACE_LINEAR := 0
const COLOR_SPACE_SRGB := 1
const CHANNEL_PACK_SRGB_FRIENDLY := 0
const CHANNEL_PACK_OPTIMIZED := 1
const IMPORTER = preload("uid://kqg57i3wmiw")


static func _default_gdeflate_level() -> int:
	return 0 if IMPORTER.default_disk_compression() == IMPORTER.DISK_COMPRESSION_NONE else IMPORTER.DEFAULT_GDEFLATE_LEVEL


## Godot's 2d_array_texture writes compress/mode = 2 (VRAM Compressed) and 3
## (VRAM Uncompressed). This importer historically used 0 and 1. Accept both
## so a LightmapGI re-bake sidecar needs no hand editing.
static func _is_vram_compressed(p_mode: int) -> bool:
	return p_mode == 0 or p_mode == 2


func _get_importer_name() -> String:
	return "directstorage_texture_2d_array"


func _get_visible_name() -> String:
	return "DirectStorage Texture2DArray"


func _get_recognized_extensions() -> PackedStringArray:
	return PackedStringArray(["exr", "png", "jpg", "jpeg", "webp", "tga", "dds"])


func _get_save_extension() -> String:
	return "dstex"


func _get_resource_type() -> String:
	return "Texture2DArray"


func _get_format_version() -> int:
	return FORMAT_VERSION


func _get_priority() -> float:
	return 0.5


func _get_import_order() -> int:
	return 0


func _get_preset_count() -> int:
	return 1


func _get_preset_name(_preset_index: int) -> String:
	return "Layered Atlas"


## Mirrors Godot's 2d_array_texture option names so .import slices survive a
## LightmapGI re-bake (the bake tool rewrites importer/type but leaves params).
func _get_import_options(_path: String, _preset_index: int) -> Array[Dictionary]:
	return [
		{
			"name": "slices/horizontal",
			"default_value": 1,
			"property_hint": PROPERTY_HINT_RANGE,
			"hint_string": "1,256,1",
		},
		{
			"name": "slices/vertical",
			"default_value": 1,
			"property_hint": PROPERTY_HINT_RANGE,
			"hint_string": "1,256,1",
		},
		{
			"name": "compress/mode",
			"default_value": 0,
			"property_hint": PROPERTY_HINT_ENUM,
			"hint_string": "VRAM Compressed,VRAM Uncompressed",
		},
		{
			"name": "compress/high_quality",
			"default_value": true,
		},
		{
			"name": "compress/hdr_compression",
			"default_value": 1,
			"property_hint": PROPERTY_HINT_ENUM,
			"hint_string": "Disabled,BC6H,RGBE9995",
		},
		{
			"name": "compress/channel_pack",
			"default_value": CHANNEL_PACK_SRGB_FRIENDLY,
			"property_hint": PROPERTY_HINT_ENUM,
			"hint_string": "sRGB Friendly,Optimized",
		},
		{
			"name": "compress/color_space",
			"default_value": COLOR_SPACE_LINEAR,
			"property_hint": PROPERTY_HINT_ENUM,
			"hint_string": "Linear,sRGB",
		},
		{
			"name": "mipmaps/generate",
			"default_value": false,
		},
		{
			"name": "compression/disk_compression",
			"default_value": IMPORTER.default_disk_compression(),
			"property_hint": PROPERTY_HINT_ENUM,
			"hint_string": IMPORTER.DISK_COMPRESSION_HINT_STRING,
			"usage": PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_UPDATE_ALL_IF_MODIFIED,
		},
		{
			"name": "compression/gdeflate_level",
			"default_value": _default_gdeflate_level(),
			"property_hint": PROPERTY_HINT_RANGE,
			"hint_string": "0,12,1",
		},
		{
			"name": "compression/zstd_level",
			"default_value": IMPORTER.DEFAULT_ZSTD_LEVEL,
			"property_hint": PROPERTY_HINT_RANGE,
			"hint_string": "1,19,1,prefer_slider",
		},
		{
			"name": "compression/chunk_size_kb",
			"default_value": 8192,
			"property_hint": PROPERTY_HINT_RANGE,
			"hint_string": "0,65536,1024,or_greater",
		},
		{
			"name": "compression/bler_reduction",
			"default_value": IMPORTER.BLER_REDUCTION_OFF,
			"property_hint": PROPERTY_HINT_ENUM,
			"hint_string": IMPORTER.BLER_REDUCTION_HINT_STRING,
		},
		{
			"name": "compatibility/as_image_texture",
			"default_value": false,
		},
	]


func _get_option_visibility(_path: String, option_name: StringName, options: Dictionary) -> bool:
	if option_name == &"compress/high_quality" or option_name == &"compress/channel_pack" \
			or option_name == &"compression/bler_reduction":
		return _is_vram_compressed(int(options.get("compress/mode", 0)))
	var disk_compression := int(options.get("compression/disk_compression", IMPORTER.default_disk_compression()))
	if option_name == &"compression/gdeflate_level":
		return disk_compression == IMPORTER.DISK_COMPRESSION_GDEFLATE
	if option_name == &"compression/zstd_level":
		return disk_compression == IMPORTER.DISK_COMPRESSION_ZSTD
	if option_name == &"compression/chunk_size_kb":
		return disk_compression != IMPORTER.DISK_COMPRESSION_ZSTD
	return true


## Resolves the codec for a layered import. Sidecars written before the
## compression/disk_compression option existed encoded "store raw" as
## compression/gdeflate_level == 0 and otherwise implied GDeflate; keep that
## stored behavior instead of retroactively applying the current project default.
static func _resolve_disk_compression(source_file: String, options: Dictionary, gdeflate_level: int) -> int:
	var config := ConfigFile.new()
	if config.load(source_file + ".import") == OK and config.has_section("params") \
			and not config.has_section_key("params", "compression/disk_compression"):
		return IMPORTER.DISK_COMPRESSION_NONE if gdeflate_level <= 0 else IMPORTER.DISK_COMPRESSION_GDEFLATE
	var configured := int(options.get("compression/disk_compression", IMPORTER.default_disk_compression()))
	if configured != IMPORTER.DISK_COMPRESSION_NONE and configured != IMPORTER.DISK_COMPRESSION_GDEFLATE \
			and configured != IMPORTER.DISK_COMPRESSION_ZSTD:
		return IMPORTER.DISK_COMPRESSION_GDEFLATE
	return configured


func _import(source_file: String, save_path: String, options: Dictionary, _platform_variants: Array[String], gen_files: Array[String]) -> Error:
	if not ClassDB.class_exists("DSTex"):
		push_error(LOG_PREFIX + "DSTex class is unavailable; is the GDExtension built?")
		return ERR_UNCONFIGURED

	var global_path := ProjectSettings.globalize_path(source_file)
	var source := Image.load_from_file(global_path)
	if source == null or source.is_empty():
		push_error(LOG_PREFIX + "Failed to load source image: " + source_file)
		return ERR_CANT_OPEN

	var slices_h: int = maxi(1, int(options.get("slices/horizontal", 1)))
	var slices_v: int = maxi(1, int(options.get("slices/vertical", 1)))
	var layer_count := slices_h * slices_v
	# LightmapGI writes 2d_array_texture even when a scene fits on one atlas
	# page. A 1-layer 2D_ARRAY is a valid D3D12 / Godot texture and must stay
	# streamable, so only the container's upper bound is enforced here.
	if layer_count < 1:
		push_error(LOG_PREFIX + "A layered atlas needs at least one slice: " + source_file)
		return ERR_INVALID_PARAMETER
	var slice_width := source.get_width() / slices_h
	var slice_height := source.get_height() / slices_v
	if slice_width < 1 or slice_height < 1 or slice_width > MAX_DIMENSION or slice_height > MAX_DIMENSION:
		push_error(LOG_PREFIX + "Invalid slice dimensions for: " + source_file)
		return ERR_INVALID_DATA
	if layer_count > 2048:
		push_error(LOG_PREFIX + "Slice count exceeds the layered container limit: " + source_file)
		return ERR_INVALID_PARAMETER

	var compression_mode: int = int(options.get("compress/mode", 0))
	var vram_compressed := _is_vram_compressed(compression_mode)
	var high_quality: bool = bool(options.get("compress/high_quality", true))
	var hdr_compression: int = int(options.get("compress/hdr_compression", 1))
	var channel_pack: int = int(options.get("compress/channel_pack", CHANNEL_PACK_SRGB_FRIENDLY))
	var generate_mipmaps: bool = bool(options.get("mipmaps/generate", false))
	var source_format := source.get_format()
	# Lightmapper bakes half-float RGBH atlases; treating only RGBF/RGBAF as
	# HDR left them uncompressed and unsupported on D3D12.
	var is_hdr := source_format == Image.FORMAT_RGBF or source_format == Image.FORMAT_RGBAF \
			or source_format == Image.FORMAT_RGBH or source_format == Image.FORMAT_RGBAH
	# Lightmaps and shadowmasks are linear. The declared colour space wins for
	# LDR assets, but HDR is always linear regardless of a stale sidecar value.
	var is_srgb := int(options.get("compress/color_space", COLOR_SPACE_LINEAR)) == COLOR_SPACE_SRGB
	if is_hdr:
		is_srgb = false

	var layer_data: Array[PackedByteArray] = []
	var output_format := Image.FORMAT_RGBA8
	var output_width := slice_width
	var output_height := slice_height
	var final_mip_count := 1
	for layer in range(layer_count):
		var col := layer % slices_h
		var row := layer / slices_h
		var region := Rect2i(col * slice_width, row * slice_height, slice_width, slice_height)
		var slice := source.get_region(region)
		if slice == null or slice.is_empty():
			return ERR_INVALID_DATA

		var fmt := slice.get_format()
		if fmt == Image.FORMAT_L8 or fmt == Image.FORMAT_LA8 or fmt == Image.FORMAT_RGB8:
			slice.convert(Image.FORMAT_RGBA8)
			fmt = Image.FORMAT_RGBA8
		# hdr_compression: 0 = leave float, 1 = BC6H (below), 2 = RGBE9995.
		if is_hdr and hdr_compression == 2:
			slice.convert(Image.FORMAT_RGBE9995)
			fmt = Image.FORMAT_RGBE9995
		elif is_hdr and hdr_compression == 0 and (fmt == Image.FORMAT_RGBH or fmt == Image.FORMAT_RGBF):
			# D3D12 has no 3-channel float texture format; pad to RGBA.
			slice.convert(Image.FORMAT_RGBAH if fmt == Image.FORMAT_RGBH else Image.FORMAT_RGBAF)
			fmt = slice.get_format()

		if generate_mipmaps:
			slice.generate_mipmaps()
		else:
			slice.clear_mipmaps()

		if vram_compressed:
			var source_enum := Image.COMPRESS_SOURCE_SRGB if (is_srgb and channel_pack == CHANNEL_PACK_SRGB_FRIENDLY) else Image.COMPRESS_SOURCE_GENERIC
			if is_hdr and hdr_compression == 1:
				if slice.compress(Image.COMPRESS_BPTC, Image.COMPRESS_SOURCE_GENERIC) == OK:
					fmt = slice.get_format()
			elif high_quality:
				if slice.compress(Image.COMPRESS_BPTC, source_enum) == OK:
					fmt = slice.get_format()
			if not slice.is_compressed() and slice.compress(Image.COMPRESS_S3TC, source_enum) == OK:
				fmt = slice.get_format()

		# Block codecs round dimensions to 4x4; all layers must share storage
		# dimensions, so use the first slice's result as the contract.
		if layer == 0:
			output_format = fmt
			output_width = slice.get_width()
			output_height = slice.get_height()
		elif slice.get_width() != output_width or slice.get_height() != output_height or slice.get_format() != output_format:
			push_error(LOG_PREFIX + "Slices differ in format or dimensions: " + source_file)
			return ERR_INVALID_DATA
		layer_data.append(slice.get_data())
		final_mip_count = (slice.get_mipmap_count() + 1) if slice.has_mipmaps() else 1

	var bler_reduction: int = clampi(int(options.get("compression/bler_reduction", IMPORTER.BLER_REDUCTION_OFF)), 0, 100)
	var bler_applied := false
	var layers: Array[PackedByteArray] = []
	for data in layer_data:
		var layer_payload := data
		if bler_reduction > 0 and vram_compressed and IMPORTER.BLER_SUPPORTED_FORMATS.has(output_format):
			var conditioned: PackedByteArray = ClassDB.class_call_static(
				"DSTex", "bler_condition", data, output_width, output_height,
				output_format, final_mip_count, bler_reduction)
			if conditioned.size() == data.size():
				layer_payload = conditioned
				bler_applied = true
			else:
				push_warning(LOG_PREFIX + "BLER conditioning returned an unexpected size; keeping the unconditioned payload.")
		layers.append(layer_payload)
	if bler_applied:
		push_warning(LOG_PREFIX + "BLER %d%% is lossy. It merges similar 4x4 BCn slice blocks for smaller disk payloads; review results visually because PSNR is not a sufficient perceptual metric." % bler_reduction)
	elif bler_reduction > 0 and vram_compressed:
		push_warning(LOG_PREFIX + "BLER skipped for unsupported or uncompressed slice format %d." % output_format)

	# compression/gdeflate_level == 0 already means "store raw footprints" for
	# legacy sidecars; new imports choose the codec explicitly below.
	var gdeflate_level: int = int(options.get("compression/gdeflate_level", _default_gdeflate_level()))
	var zstd_level: int = int(options.get("compression/zstd_level", IMPORTER.DEFAULT_ZSTD_LEVEL))
	var disk_compression: int = _resolve_disk_compression(source_file, options, gdeflate_level)
	if disk_compression == IMPORTER.DISK_COMPRESSION_GDEFLATE and gdeflate_level <= 0:
		disk_compression = IMPORTER.DISK_COMPRESSION_NONE
	# Persist the resolved codec if Godot rewrites a legacy sidecar that predates
	# the compression/disk_compression option.
	options["compression/disk_compression"] = disk_compression
	# Single-layer atlases cannot use GPU decompression in Godot, so they fall
	# back to the CPU path where disk decompression is the dominant cost. The
	# opt-in setting skips disk compression for them, which measured about 3.4x
	# faster to load at the cost of a much larger .dstex. This is codec-neutral:
	# any future disk codec should treat the setting the same way.
	if layer_count == 1 and bool(ProjectSettings.get_setting("dsgd_extension/skip_compression_on_single_layer_lightmap", false)):
		disk_compression = IMPORTER.DISK_COMPRESSION_NONE
	var effective_compression_level: int = 0
	if disk_compression == IMPORTER.DISK_COMPRESSION_GDEFLATE:
		effective_compression_level = gdeflate_level
	elif disk_compression == IMPORTER.DISK_COMPRESSION_ZSTD:
		effective_compression_level = zstd_level
	var chunk_size_kb: int = int(options.get("compression/chunk_size_kb", 8192))
	var as_image_texture: bool = bool(options.get("compatibility/as_image_texture", false))

	var dstex = ClassDB.instantiate("DSTex")
	if dstex == null:
		return ERR_CANT_CREATE
	var out_path := save_path + "." + _get_save_extension()
	var write_err: Error = dstex.call(
		"write_layered_to_file", out_path, layers, output_width, output_height,
		output_format, final_mip_count,
		effective_compression_level, is_srgb, as_image_texture,
		chunk_size_kb, disk_compression)
	if write_err != OK:
		push_error(LOG_PREFIX + "Failed to write layered .dstex: " + out_path)
		return write_err

	gen_files.append(out_path)
	return OK
