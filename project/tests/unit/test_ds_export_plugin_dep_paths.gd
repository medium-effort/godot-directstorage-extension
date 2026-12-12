extends GutTest

## Guards the dependency strings that ResourceLoader.get_dependencies() returns.
## Godot 4.7 emits "uid://<id>::::<res://path>" when add_types is false, and a
## split on the first "::" leaves "::res://..." behind, which is not loadable.
## That silently made every exported scene index zero dependencies.

const Plugin = preload("res://addons/directstorage_accelerator/scripts/ds_export_plugin.gd")


func test_resolve_scene_dep_path_forms() -> void:
	assert_eq(Plugin._resolve_scene_dep_path("res://plain.png"), "res://plain.png")
	assert_eq(
		Plugin._resolve_scene_dep_path("uid://cuxcvurbkofgn::::res://levels/world.tscn"),
		"res://levels/world.tscn",
		"four-colon uid fallback must be unwrapped before the two-colon split"
	)
	assert_eq(
		Plugin._resolve_scene_dep_path("res://scene.tscn::2"),
		"res://scene.tscn",
		"a sub-resource reference must keep the owning file"
	)
	assert_eq(
		Plugin._resolve_scene_dep_path("res://a.tscn::res://b.tscn"),
		"res://b.tscn",
		"a path rewrite must take the suffix"
	)
	assert_eq(Plugin._resolve_scene_dep_path(""), "")
	assert_eq(
		Plugin._resolve_scene_dep_path("uid://cuxcvurbkofgn"),
		"",
		"an unresolved uid without a fallback path must not become a bogus path"
	)
