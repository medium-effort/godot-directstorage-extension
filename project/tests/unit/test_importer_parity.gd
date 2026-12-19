extends GutTest

const Helpers = preload("res://tests/unit/_gut_helpers.gd")
const IMPORTER_SCRIPT = preload("uid://kqg57i3wmiw")

const PROFILE_SETTING := "dsgd_extension/default_import_profile"
const DISK_COMPRESSION_SETTING = IMPORTER_SCRIPT.IMPORT_DISK_COMPRESSION_SETTING
const TMP_DIR := "user://gut_tmp/importer_parity"

var _had_profile := false
var _prev_profile: Variant = null
var _had_disk_compression := false
var _prev_disk_compression: Variant = null


func before_each() -> void:
	Helpers.ensure_clean_dir(TMP_DIR)
	_had_profile = ProjectSettings.has_setting(PROFILE_SETTING)
	_prev_profile = ProjectSettings.get_setting(PROFILE_SETTING) if _had_profile else null
	_had_disk_compression = ProjectSettings.has_setting(DISK_COMPRESSION_SETTING)
	_prev_disk_compression = ProjectSettings.get_setting(DISK_COMPRESSION_SETTING) if _had_disk_compression else null


func after_each() -> void:
	Helpers.restore_setting(PROFILE_SETTING, _had_profile, _prev_profile)
	Helpers.restore_setting(DISK_COMPRESSION_SETTING, _had_disk_compression, _prev_disk_compression)
	Helpers.rm_dir_recursive(TMP_DIR)


func test_importer_presets_visibility_and_output() -> void:
	if not ClassDB.can_instantiate("EditorImportPlugin"):
		pending("EditorImportPlugin requires --editor context")
		return

	assert_true(ClassDB.class_exists("DSTex"), "DSTex class is registered")
	var importer := ResourceImporterDirectStorageTexture.new()
	var opts_3d: Array = importer._get_import_options("", 1)
	var opts_2d: Array = importer._get_import_options("", 2)
	var d3d := _defaults(opts_3d)
	var d2d := _defaults(opts_2d)

	assert_eq(importer._get_format_version(), 5)
	assert_eq(importer._get_preset_count(), 3)
	assert_eq(importer._get_preset_name(1), "3D (Streaming)")
	assert_eq(importer._get_preset_name(2), "CPU / ImageTexture (2D, UI, Decals)")
	assert_true(d3d.has("compression/color_space") and not d3d.has("compression/source"))
	assert_eq(int(d3d["compression/color_space"]), 1)
	assert_eq(int(d3d["compress/normal_map"]), 0)
	assert_eq(int(d3d["compress/channel_pack"]), 0)
	assert_eq(int(d3d["compression/mode"]), 0)
	assert_eq(int(d3d["compression/disk_compression"]), 1)
	assert_true(bool(d3d["mipmaps/generate"]))
	assert_false(bool(d3d["compatibility/as_image_texture"]))
	assert_eq(int(d2d["compression/mode"]), 1)
	assert_eq(int(d2d["compression/disk_compression"]), 1)
	assert_false(bool(d2d["mipmaps/generate"]))
	assert_true(bool(d2d["process/fix_alpha_border"]))
	assert_true(bool(d2d["compatibility/as_image_texture"]))

	assert_true(importer._get_option_visibility("", &"compression/high_quality", {"compression/mode": 0}))
	assert_false(importer._get_option_visibility("", &"compression/high_quality", {"compression/mode": 1}))
	assert_true(importer._get_option_visibility("", &"compress/channel_pack", {"compression/mode": 0}))
	assert_false(importer._get_option_visibility("", &"compress/channel_pack", {"compression/mode": 1}))
	assert_true(importer._get_option_visibility("", &"compress/normal_map", {"compression/mode": 1}))

	ProjectSettings.set_setting(PROFILE_SETTING, 1)
	assert_eq(importer._get_preset_name(0), "Project Default (2D)")
	assert_eq(int(_defaults(importer._get_import_options("", 0))["compression/mode"]), 1)
	ProjectSettings.set_setting(PROFILE_SETTING, 0)
	assert_eq(importer._get_preset_name(0), "Project Default (3D)")
	assert_eq(int(_defaults(importer._get_import_options("", 0))["compression/mode"]), 0)

	var rgba_fixture := TMP_DIR.path_join("rgba.png")
	_make_png(rgba_fixture, 128, 128, Image.FORMAT_RGBA8, false)
	var bc7 := _import_fixture(importer, rgba_fixture, "bc7", _with(d3d, {
		"compression/high_quality": true,
		"compression/color_space": 1,
		"mipmaps/generate": true,
	}))
	assert_eq(int(bc7["header"]["pixel_format"]), RenderingDevice.DATA_FORMAT_BC7_SRGB_BLOCK)
	assert_gt(int(bc7["header"]["mip_count"]), 1)
	assert_eq(int(bc7["header"]["version"]), 2)

	var npot_fixture := TMP_DIR.path_join("npot.png")
	_make_png(npot_fixture, 100, 50, Image.FORMAT_RGBA8, false)
	var npot := _import_fixture(importer, npot_fixture, "npot", _with(d3d, {
		"compression/mode": 0,
		"mipmaps/generate": false,
	}))
	assert_eq(int(npot["header"]["version"]), 3)
	assert_eq(int(npot["header"]["width"]), 100)
	assert_eq(int(npot["header"]["height"]), 52)
	assert_eq(int(npot["header"]["logical_width"]), 100)
	assert_eq(int(npot["header"]["logical_height"]), 50)
	var npot_tex: Texture2D = load(npot["path"])
	assert_not_null(npot_tex)
	assert_eq(npot_tex.get_width(), 100)
	assert_eq(npot_tex.get_height(), 50)


func test_default_import_disk_compression_setting_controls_new_imports() -> void:
	if not ClassDB.can_instantiate("EditorImportPlugin"):
		pending("EditorImportPlugin requires --editor context")
		return
	var importer := ResourceImporterDirectStorageTexture.new()

	ProjectSettings.set_setting(DISK_COMPRESSION_SETTING, 0)
	assert_eq(int(_defaults(importer._get_import_options("", 0))["compression/disk_compression"]), 0)
	assert_eq(int(_defaults(importer._get_import_options("", 1))["compression/disk_compression"]), 0)
	assert_eq(int(_defaults(importer._get_import_options("", 2))["compression/disk_compression"]), 0)
	assert_false(importer._get_option_visibility("", &"compression/gdeflate_level", {}))
	assert_false(importer._get_option_visibility("", &"compression/zstd_level", {}))
	assert_true(importer._get_option_visibility("", &"compression/chunk_size_kb", {}))

	ProjectSettings.set_setting(DISK_COMPRESSION_SETTING, 1)
	assert_eq(int(_defaults(importer._get_import_options("", 0))["compression/disk_compression"]), 1)
	assert_eq(int(_defaults(importer._get_import_options("", 1))["compression/disk_compression"]), 1)
	assert_eq(int(_defaults(importer._get_import_options("", 2))["compression/disk_compression"]), 1)
	assert_true(importer._get_option_visibility("", &"compression/gdeflate_level", {}))
	assert_false(importer._get_option_visibility("", &"compression/zstd_level", {}))
	assert_true(importer._get_option_visibility("", &"compression/chunk_size_kb", {}))

	ProjectSettings.set_setting(DISK_COMPRESSION_SETTING, 2)
	assert_eq(int(_defaults(importer._get_import_options("", 0))["compression/disk_compression"]), 2)
	assert_eq(int(_defaults(importer._get_import_options("", 1))["compression/disk_compression"]), 2)
	assert_eq(int(_defaults(importer._get_import_options("", 2))["compression/disk_compression"]), 2)
	assert_false(importer._get_option_visibility("", &"compression/gdeflate_level", {}))
	assert_true(importer._get_option_visibility("", &"compression/zstd_level", {}))
	assert_false(importer._get_option_visibility("", &"compression/chunk_size_kb", {}))
	var zstd_defaults := _defaults(importer._get_import_options("", 1))
	assert_eq(int(zstd_defaults["compression/zstd_level"]), 3)
	assert_eq(int(zstd_defaults["compression/disk_compression"]), 2)

	# An import whose options omit the key uses the project-wide default too.
	ProjectSettings.set_setting(DISK_COMPRESSION_SETTING, 0)
	var fixture := TMP_DIR.path_join("disk_setting_none.png")
	_make_png(fixture, 64, 64, Image.FORMAT_RGBA8, false)
	var opts := _with(_defaults(importer._get_import_options("", 1)), {
		"compression/mode": 1,
		"mipmaps/generate": false,
	})
	opts.erase("compression/disk_compression")
	var imported := _import_fixture(importer, fixture, "disk_setting_none", opts)
	assert_eq(int(imported["header"]["compression_format"]), 0)

	# Zstd selected by the project default writes v3 ZSTD payloads.
	ProjectSettings.set_setting(DISK_COMPRESSION_SETTING, 2)
	var zstd_fixture := TMP_DIR.path_join("disk_setting_zstd.png")
	_make_png(zstd_fixture, 128, 128, Image.FORMAT_RGBA8, false)
	var zstd_opts := _with(_defaults(importer._get_import_options("", 1)), {
		"compression/mode": 1,
		"mipmaps/generate": false,
	})
	var zstd_imported := _import_fixture(importer, zstd_fixture, "disk_setting_zstd", zstd_opts)
	assert_eq(int(zstd_imported["header"]["version"]), 3)
	assert_eq(int(zstd_imported["header"]["compression_format"]), 2)
	assert_not_null(load(zstd_imported["path"]))


func test_dstex_writers_accept_zstd_codec() -> void:
	if not ClassDB.class_exists("DSTex"):
		pending("DSTex class requires the built GDExtension")
		return
	var dstex: Variant = ClassDB.instantiate("DSTex")
	var layer := PackedByteArray()
	layer.resize(64 * 64 * 4)
	var layers: Array[PackedByteArray] = [layer, layer]
	var layered_path := TMP_DIR.path_join("layered_zstd.dstex")
	assert_eq(dstex.write_layered_to_file(layered_path, layers, 64, 64, Image.FORMAT_RGBA8, 1, 3, false, false, 8192, 2), OK)
	var layered_header: Dictionary = dstex.read_header(layered_path)
	assert_eq(int(layered_header.get("version", 0)), 3)
	assert_eq(int(layered_header.get("compression_format", -1)), 2)
	assert_eq(int(layered_header.get("depth_or_layers", 0)), 2)

	var flat_path := TMP_DIR.path_join("flat_zstd.dstex")
	assert_eq(dstex.write_to_file(flat_path, layer, 64, 64, Image.FORMAT_RGBA8, 1, 3, false, false, 0, 0, 0, 8192, 2), OK)
	var flat_header: Dictionary = dstex.read_header(flat_path)
	assert_eq(int(flat_header.get("version", 0)), 3)
	assert_eq(int(flat_header.get("compression_format", -1)), 2)


func test_bler_native_condition_contract() -> void:
	if not ClassDB.class_exists("DSTex"):
		pending("DSTex class requires the built GDExtension")
		return
	var payload := PackedByteArray()
	payload.resize(32)
	var endpoints := [[100, 100], [101, 101], [200, 200], [201, 201]]
	for b in 4:
		payload[b * 8] = endpoints[b][0]
		payload[b * 8 + 1] = endpoints[b][1]
	var disabled: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", payload, 8, 8, Image.FORMAT_RGTC_R, 1, 0)
	assert_true(disabled == payload)
	var unsupported_dxt3: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", payload, 8, 8, Image.FORMAT_DXT3, 1, 25)
	assert_true(unsupported_dxt3 == payload)
	var unsupported_rgba8: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", payload, 8, 8, Image.FORMAT_RGBA8, 1, 25)
	assert_true(unsupported_rgba8 == payload)
	var wrong_size: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", payload, 16, 16, Image.FORMAT_RGTC_R, 1, 25)
	assert_true(wrong_size == payload)
	var conditioned: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", payload, 8, 8, Image.FORMAT_RGTC_R, 1, 25)
	assert_eq(conditioned.size(), payload.size())
	assert_true(conditioned != payload)
	for i in 8:
		assert_eq(conditioned[8 + i], conditioned[i])
		assert_eq(conditioned[24 + i], conditioned[16 + i])


func test_bler_option_defaults_and_visibility() -> void:
	if not ClassDB.can_instantiate("EditorImportPlugin"):
		pending("EditorImportPlugin requires --editor context")
		return
	var importer := ResourceImporterDirectStorageTexture.new()
	assert_eq(IMPORTER_SCRIPT.BLER_REDUCTION_OFF, 0)
	assert_eq(IMPORTER_SCRIPT.BLER_REDUCTION_CONSERVATIVE, 10)
	assert_eq(IMPORTER_SCRIPT.BLER_REDUCTION_AGGRESSIVE, 25)
	assert_true(IMPORTER_SCRIPT.BLER_REDUCTION_HINT_STRING.contains("Off:0"))
	assert_true(IMPORTER_SCRIPT.BLER_REDUCTION_HINT_STRING.contains("10"))
	assert_true(IMPORTER_SCRIPT.BLER_REDUCTION_HINT_STRING.contains("25"))
	assert_true(IMPORTER_SCRIPT.BLER_REDUCTION_HINT_STRING.to_lower().contains("lossy"))
	var d3d := _defaults(importer._get_import_options("", 1))
	var d2d := _defaults(importer._get_import_options("", 2))
	assert_true(d3d.has("compression/bler_reduction"))
	assert_eq(int(d3d["compression/bler_reduction"]), 0)
	assert_eq(int(d2d["compression/bler_reduction"]), 0)
	assert_true(importer._get_option_visibility("", &"compression/bler_reduction", {"compression/mode": 0}))
	assert_false(importer._get_option_visibility("", &"compression/bler_reduction", {"compression/mode": 1}))

	var layered := ResourceImporterDirectStorageTexture2DArray.new()
	var layered_defaults := _defaults(layered._get_import_options("", 0))
	assert_true(layered_defaults.has("compression/bler_reduction"))
	assert_eq(int(layered_defaults["compression/bler_reduction"]), 0)
	assert_true(layered._get_option_visibility("", &"compression/bler_reduction", {"compress/mode": 0}))
	assert_false(layered._get_option_visibility("", &"compression/bler_reduction", {"compress/mode": 1}))
	assert_true(layered._get_option_visibility("", &"compression/bler_reduction", {"compress/mode": 2}))
	assert_false(layered._get_option_visibility("", &"compression/bler_reduction", {"compress/mode": 3}))


func test_bler_off_parity_enabled_conditioning_and_skip() -> void:
	if not ClassDB.can_instantiate("EditorImportPlugin"):
		pending("EditorImportPlugin requires --editor context")
		return
	var importer := ResourceImporterDirectStorageTexture.new()
	var base := _defaults(importer._get_import_options("", 1))
	var fixture := TMP_DIR.path_join("bler_gradient.png")
	_make_png(fixture, 128, 128, Image.FORMAT_RGBA8, false)
	var common := _with(base, {
		"compression/mode": 0,
		"compression/disk_compression": 0,
		"compression/high_quality": false,
		"compression/color_space": 1,
		"mipmaps/generate": true,
	})
	var omitted_opts := common.duplicate()
	omitted_opts.erase("compression/bler_reduction")
	var off := _import_fixture(importer, fixture, "bler_off", omitted_opts)
	var zero := _import_fixture(importer, fixture, "bler_zero", _with(common, {"compression/bler_reduction": 0}))
	assert_true(_file_bytes(off["path"]) == _file_bytes(zero["path"]), "BLER default/0 must be byte-identical")
	var supported_rd_formats := [
		RenderingDevice.DATA_FORMAT_BC1_RGB_UNORM_BLOCK,
		RenderingDevice.DATA_FORMAT_BC1_RGB_SRGB_BLOCK,
		RenderingDevice.DATA_FORMAT_BC1_RGBA_UNORM_BLOCK,
		RenderingDevice.DATA_FORMAT_BC1_RGBA_SRGB_BLOCK,
		RenderingDevice.DATA_FORMAT_BC3_UNORM_BLOCK,
		RenderingDevice.DATA_FORMAT_BC3_SRGB_BLOCK,
		RenderingDevice.DATA_FORMAT_BC4_UNORM_BLOCK,
		RenderingDevice.DATA_FORMAT_BC5_UNORM_BLOCK,
		RenderingDevice.DATA_FORMAT_BC7_UNORM_BLOCK,
		RenderingDevice.DATA_FORMAT_BC7_SRGB_BLOCK,
	]
	assert_true(supported_rd_formats.has(int(off["header"]["pixel_format"])), "fixture must import as a BLER-supported BCn format")

	var conditioned_opts := _with(common, {"compression/bler_reduction": 25})
	var conditioned := _import_fixture(importer, fixture, "bler_25", conditioned_opts)
	assert_eq(int(conditioned["header"]["pixel_format"]), int(off["header"]["pixel_format"]))
	assert_eq(int(conditioned["header"]["mip_count"]), int(off["header"]["mip_count"]))
	assert_eq(int(conditioned["header"]["compression_format"]), 0)
	assert_true(_file_bytes(conditioned["path"]) != _file_bytes(off["path"]), "BLER 25% must mutate supported BCn payloads")
	assert_not_null(load(conditioned["path"]))

	# VRAM Uncompressed never invokes BLER: the file stays byte-identical to Off.
	var uncomp_common := _with(common, {"compression/mode": 1, "mipmaps/generate": false})
	var uncomp_off := _import_fixture(importer, fixture, "bler_uncomp_off", _with(uncomp_common, {"compression/bler_reduction": 0}))
	var uncomp_on := _import_fixture(importer, fixture, "bler_uncomp_on", _with(uncomp_common, {"compression/bler_reduction": 25}))
	assert_true(_file_bytes(uncomp_off["path"]) == _file_bytes(uncomp_on["path"]))

	# Unsupported and uncompressed formats are returned unchanged by the native helper.
	var synthetic := PackedByteArray()
	synthetic.resize(32)
	for i in synthetic.size():
		synthetic[i] = i
	var unsupported_dxt3: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", synthetic, 8, 8, Image.FORMAT_DXT3, 1, 25)
	var unsupported_rgba8: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", synthetic, 8, 8, Image.FORMAT_RGBA8, 1, 25)
	var disabled_rgtc: PackedByteArray = ClassDB.class_call_static(
		"DSTex", "bler_condition", synthetic, 8, 8, Image.FORMAT_RGTC_R, 1, 0)
	assert_true(unsupported_dxt3 == synthetic)
	assert_true(unsupported_rgba8 == synthetic)
	assert_true(disabled_rgtc == synthetic)


func test_bler_layered_importer_off_parity_and_enabled_conditioning() -> void:
	if not ClassDB.can_instantiate("EditorImportPlugin"):
		pending("EditorImportPlugin requires --editor context")
		return
	var layered := ResourceImporterDirectStorageTexture2DArray.new()
	var base := _defaults(layered._get_import_options("", 0))
	var fixture := TMP_DIR.path_join("bler_layered_sheet.png")
	_make_png(fixture, 64, 64, Image.FORMAT_RGBA8, false)
	var common := _with(base, {
		"slices/horizontal": 2,
		"slices/vertical": 1,
		"compress/mode": 0,
		"compress/high_quality": false,
		"compress/color_space": 1,
		"mipmaps/generate": false,
		"compression/disk_compression": 0,
	})
	var omitted_opts := common.duplicate()
	omitted_opts.erase("compression/bler_reduction")
	var off_generated := _layered_import_fixture(layered, fixture, "bler_layered_off", omitted_opts)
	var zero_generated := _layered_import_fixture(layered, fixture, "bler_layered_zero", _with(common, {"compression/bler_reduction": 0}))
	assert_true(_file_bytes(off_generated[0]) == _file_bytes(zero_generated[0]), "layered BLER default/0 must be byte-identical")
	var on_generated := _layered_import_fixture(layered, fixture, "bler_layered_25", _with(common, {"compression/bler_reduction": 25}))
	assert_true(_file_bytes(on_generated[0]) != _file_bytes(off_generated[0]), "layered BLER 25% must mutate supported BCn slices")
	var dstex: Variant = ClassDB.instantiate("DSTex")
	var off_header: Dictionary = dstex.read_header(off_generated[0])
	var on_header: Dictionary = dstex.read_header(on_generated[0])
	assert_eq(int(on_header.get("depth_or_layers", 0)), 2)
	assert_eq(int(on_header.get("pixel_format", 0)), int(off_header.get("pixel_format", -1)))
	assert_eq(int(on_header.get("width", 0)), 32)
	assert_eq(int(on_header.get("height", 0)), 64)


func _file_bytes(path: String) -> PackedByteArray:
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		return PackedByteArray()
	var data := file.get_buffer(int(file.get_length()))
	file.close()
	return data


func _layered_import_fixture(importer: ResourceImporterDirectStorageTexture2DArray, source: String, tag: String, options: Dictionary) -> Array[String]:
	var generated: Array[String] = []
	var save_base := TMP_DIR.path_join(tag)
	var error: Error = importer._import(source, save_base, options, [], generated)
	assert_eq(error, OK)
	assert_false(generated.is_empty())
	return generated


func _defaults(options: Array) -> Dictionary:
	var result := {}
	for option in options:
		result[String(option["name"])] = option["default_value"]
	return result


func _with(base: Dictionary, overrides: Dictionary) -> Dictionary:
	var result := base.duplicate()
	for key in overrides:
		result[key] = overrides[key]
	return result


func _make_png(path: String, width: int, height: int, format: int, gradient_alpha: bool) -> void:
	var image := Image.create(width, height, false, format)
	for y in height:
		for x in width:
			var luminance := float(x) / float(maxi(1, width - 1))
			var color := Color(luminance, float(y) / float(maxi(1, height - 1)), 0.25, 1.0)
			if gradient_alpha:
				color.a = 0.0 if (x + y) % 3 == 0 else 1.0
			image.set_pixel(x, y, color)
	assert_eq(image.save_png(path), OK)


func _import_fixture(importer: ResourceImporterDirectStorageTexture, source: String, tag: String, options: Dictionary) -> Dictionary:
	var save_base := TMP_DIR.path_join(tag)
	var generated: Array[String] = []
	var error: Error = importer._import(source, save_base, options, [], generated)
	assert_eq(error, OK)
	assert_false(generated.is_empty())
	var dstex: Variant = ClassDB.instantiate("DSTex")
	var header: Dictionary = dstex.read_header(generated[0])
	assert_false(header.is_empty())
	return {"header": header, "path": generated[0]}
