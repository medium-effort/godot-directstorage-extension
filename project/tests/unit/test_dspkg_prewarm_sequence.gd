extends GutTest

## Round-trips the optional prewarm sequence TLV through DSPkg. The record stores TOC
## indices on disk; the GDScript getter maps them back to resource paths and
## reports the boot/stream split.

const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const PROBE_DIR := "res://gut_tmp_dspkg_sequence/"
const ARCHIVE := PROBE_DIR + "sequence.dspkg"
const SCENE := "res://sequence_scene.tscn"
const TEX_W := 16
const TEX_H := 16
const ARCHIVE_ID := 0x5150
const RESOLUTION_SETTING := "dsgd_extension/prewarm_resolution"

var _had_resolution := false
var _prev_resolution: Variant = null


func before_each() -> void:
	Helpers.ensure_clean_dir(PROBE_DIR)
	_had_resolution = ProjectSettings.has_setting(RESOLUTION_SETTING)
	_prev_resolution = ProjectSettings.get_setting(RESOLUTION_SETTING) if _had_resolution else null


func after_each() -> void:
	if _had_resolution:
		ProjectSettings.set_setting(RESOLUTION_SETTING, _prev_resolution)
	else:
		ProjectSettings.clear(RESOLUTION_SETTING)
	Helpers.rm_dir_recursive(PROBE_DIR)


func test_prewarm_sequence_round_trip() -> void:
	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(96)
	var dstex_a := PROBE_DIR + "a.dstex"
	var dstex_b := PROBE_DIR + "b.dstex"
	_write_dstex(dstex_a, payload)
	_write_dstex(dstex_b, payload)
	var a := PROBE_DIR + "a.png"
	var b := PROBE_DIR + "b.png"

	var builder := DSPkg.new()
	assert_eq(builder.create(ARCHIVE, ARCHIVE_ID), OK)
	assert_eq(builder.add_texture(a, dstex_a), OK)
	assert_eq(builder.add_texture(b, dstex_b), OK)
	assert_eq(builder.set_scene_dependencies(SCENE, PackedStringArray([a, b])), OK)
	assert_eq(builder.set_prewarm_sequence(SCENE, PackedStringArray([b, a]), 1), OK)
	assert_eq(builder.set_prewarm_sequence("res://missing.tscn", PackedStringArray(["res://not_present.png"]), 0), OK)
	assert_eq(builder.finalize(), OK)

	var reader := DSPkg.new()
	assert_eq(reader.open(ARCHIVE, ARCHIVE_ID), OK)
	assert_true(reader.has_scene_dependencies())
	assert_true(reader.has_prewarm_sequences())
	assert_true(reader.has_prewarm_sequence(SCENE))
	assert_false(reader.has_prewarm_sequence("res://missing.tscn"))
	var sequence: Dictionary = reader.get_prewarm_sequence(SCENE)
	assert_eq(sequence.get("paths", PackedStringArray()), PackedStringArray([b, a]))
	assert_eq(int(sequence.get("boot_count", 0)), 1)
	assert_true(reader.get_prewarm_sequence("res://absent.tscn").is_empty())

	# The native resolver test proves the mode selects sequence/index/crawl order.
	# Here the public surface must accept every mode and keep the sequence and
	# dependency getters stable.
	for mode in ["sequence", "index", "crawl", "auto"]:
		ProjectSettings.set_setting(RESOLUTION_SETTING, mode)
		assert_eq(String(ProjectSettings.get_setting(RESOLUTION_SETTING)), mode)
		assert_true(reader.has_prewarm_sequence(SCENE))
		assert_eq(reader.get_prewarm_sequence(SCENE).get("paths", PackedStringArray()), PackedStringArray([b, a]))
		assert_eq(reader.get_scene_dependencies(SCENE), PackedStringArray([a, b]))

	# Release-safe tier proof surface: DSTextureCache forwards the preloader's
	# last resolution source. No resolution runs in this test, so the value is
	# a String (empty) rather than a tier.
	if Engine.has_singleton("DSTextureCache"):
		var cache := Engine.get_singleton("DSTextureCache")
		assert_true(cache.has_method("get_last_prewarm_source"))
		assert_eq(typeof(cache.get_last_prewarm_source()), TYPE_STRING)


func _write_dstex(path: String, payload: PackedByteArray) -> void:
	var dstex := DSTex.new()
	assert_eq(dstex.write_to_file(path, payload, TEX_W, TEX_H, Image.FORMAT_RGBA8, 1, 1, false, false), OK)
