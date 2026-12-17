extends GutTest

## A scene's script preloads a .tres, whose ext_resource is an archive texture.
## Godot's ResourceLoader.get_dependencies() returns [] for .gd scripts (the
## GDScriptParser dependency tracker is a stub), so the export dependency walk
## must scan literal preload() paths itself or those textures stay un-prewarmed.

const Plugin = preload("res://addons/directstorage_accelerator/scripts/ds_export_plugin.gd")
const SCENE := "res://tests/unit/fixtures/dep_traversal/root.tscn"
const TEXTURE := "res://tests/unit/fixtures/dep_traversal/tex.png"
const IGNORED := "res://tests/unit/fixtures/dep_traversal/ignored.png"


func test_preloaded_tres_texture_is_indexed() -> void:
	var deps: PackedStringArray = Plugin._collect_archive_deps(SCENE, {TEXTURE: true})
	assert_true(deps.has(TEXTURE), "texture behind script preload -> .tres ext_resource must be indexed")
	assert_false(deps.has(IGNORED), "commented-out preload must not be indexed")


func test_script_preload_paths_are_extracted() -> void:
	var paths := Plugin._script_preload_paths("res://tests/unit/fixtures/dep_traversal/owner.gd")
	assert_eq(paths, PackedStringArray(["res://tests/unit/fixtures/dep_traversal/sprite_frames.tres"]))


func test_missing_preload_target_warns_and_is_skipped() -> void:
	var deps := Plugin._collect_archive_deps("res://tests/unit/fixtures/dep_traversal/root_missing.tscn", {TEXTURE: true})
	assert_false(deps.has(TEXTURE))
	assert_push_warning("does_not_exist.tres")
