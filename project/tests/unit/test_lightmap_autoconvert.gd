extends GutTest

## Regression coverage for the lightmap bake auto-convert sidecar rewrite.
## LightmapGI rewrites the atlas .import to 2d_array_texture on every bake; the
## plugin restores a canonical layered remap so Godot never resolves our .dstex
## through the built-in CompressedTexture2DArray loader ("Bad header").

const PLUGIN_SCRIPT_PATH := "res://addons/directstorage_accelerator/scripts/ds_plugin.gd"
const HASH := "e15e6c193e24043a8a5230f8c0c5e47b"
const IMPORTED_BASE := "res://.godot/imported/main.exr-" + HASH


func _bake_style_config() -> ConfigFile:
	var cfg := ConfigFile.new()
	cfg.set_value("remap", "importer", "2d_array_texture")
	cfg.set_value("remap", "type", "CompressedTexture2DArray")
	cfg.set_value("remap", "uid", "uid://b8nplfybga2ji")
	cfg.set_value("remap", "importer_version", 1)
	cfg.set_value("remap", "path.bptc", IMPORTED_BASE + ".bptc.ctexarray")
	cfg.set_value("remap", "metadata", {"imported_formats": ["s3tc_bptc"], "vram_texture": true})
	cfg.set_value("deps", "source_file", "res://main.exr")
	cfg.set_value("deps", "dest_files", [IMPORTED_BASE + ".bptc.ctexarray"])
	cfg.set_value("params", "compress/mode", 2)
	cfg.set_value("params", "compress/channel_pack", 1)
	cfg.set_value("params", "slices/horizontal", 1)
	cfg.set_value("params", "slices/vertical", 4)
	return cfg


func test_bake_sidecar_becomes_canonical_layered_remap() -> void:
	var plugin := load(PLUGIN_SCRIPT_PATH) as GDScript
	assert_not_null(plugin, "ds_plugin.gd loads")
	var cfg := _bake_style_config()

	plugin._layered_sidecar_for_bake(cfg)

	var expected_path := IMPORTED_BASE + ".dstex"
	assert_false(cfg.has_section_key("remap", "path.bptc"), "feature-qualified path is dropped")
	assert_eq(str(cfg.get_value("remap", "path", "")), expected_path, "plain .dstex path is written")
	assert_eq(str(cfg.get_value("remap", "importer", "")), "directstorage_texture_2d_array")
	assert_eq(str(cfg.get_value("remap", "type", "")), "Texture2DArray")
	assert_eq(int(cfg.get_value("remap", "importer_version", -1)), 0, "version 0 forces reimport")
	assert_eq(str(cfg.get_value("remap", "uid", "")), "uid://b8nplfybga2ji", "UID is preserved")
	assert_false(cfg.has_section_key("remap", "metadata"), "stale .ctexarray metadata is dropped")
	assert_eq(cfg.get_value("deps", "dest_files", []), [expected_path], "deps point at the layered artifact")
	assert_eq(str(cfg.get_value("deps", "source_file", "")), "res://main.exr")
	assert_eq(int(cfg.get_value("params", "compress/mode", -1)), 0, "VRAM Compressed 2 maps to 0")
	assert_eq(int(cfg.get_value("params", "slices/vertical", -1)), 4, "bake slice grid survives")
	assert_eq(int(cfg.get_value("params", "slices/horizontal", -1)), 1)
	assert_eq(int(cfg.get_value("params", "compress/channel_pack", -1)), 1)


func test_uncompressed_mode_and_plain_ctexarray_path() -> void:
	var plugin := load(PLUGIN_SCRIPT_PATH) as GDScript
	assert_not_null(plugin, "ds_plugin.gd loads")
	var cfg := _bake_style_config()
	cfg.erase_section_key("remap", "path.bptc")
	cfg.set_value("remap", "path", IMPORTED_BASE + ".ctexarray")
	cfg.set_value("params", "compress/mode", 3)

	plugin._layered_sidecar_for_bake(cfg)

	assert_eq(str(cfg.get_value("remap", "path", "")), IMPORTED_BASE + ".dstex")
	assert_eq(int(cfg.get_value("params", "compress/mode", -1)), 1, "VRAM Uncompressed 3 maps to 1")


func test_already_layered_path_is_idempotent() -> void:
	var plugin := load(PLUGIN_SCRIPT_PATH) as GDScript
	assert_not_null(plugin, "ds_plugin.gd loads")
	var cfg := _bake_style_config()
	cfg.erase_section_key("remap", "path.bptc")
	cfg.set_value("remap", "path", IMPORTED_BASE + ".dstex")
	cfg.set_value("params", "compress/mode", 0)

	plugin._layered_sidecar_for_bake(cfg)

	assert_eq(str(cfg.get_value("remap", "path", "")), IMPORTED_BASE + ".dstex")
	assert_eq(int(cfg.get_value("params", "compress/mode", -1)), 0)
