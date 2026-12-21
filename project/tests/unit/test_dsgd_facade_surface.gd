# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends GutTest

## Coverage for the DSGD facade surface expansion batch 1: the public
## prefer_gpu preference with its debug aliases, the typed texture helper,
## and the load-then-mount convenience.

const TMP_DIR := "user://test_dsgd_facade_surface"
const MISSING_TEXTURE := "res://__dsgd_facade_missing_texture__.png"
const MISSING_SCENE := "res://__dsgd_facade_missing_scene__.tscn"

var _original_prefer_gpu: bool = true


func before_each() -> void:
	_original_prefer_gpu = DSGD.get_prefer_gpu()


func after_each() -> void:
	DSGD.set_prefer_gpu(_original_prefer_gpu)
	_cleanup_tmp()


func _cleanup_tmp() -> void:
	var abs_dir := ProjectSettings.globalize_path(TMP_DIR)
	if DirAccess.dir_exists_absolute(abs_dir):
		var da := DirAccess.open(TMP_DIR)
		if da != null:
			da.list_dir_begin()
			var fname := da.get_next()
			while not fname.is_empty():
				if not da.current_is_dir():
					da.remove(fname)
				fname = da.get_next()
			da.list_dir_end()
		DirAccess.remove_absolute(abs_dir)


## A missing path is the failure being exercised, so Godot's ResourceLoader
## errors on that path are expected and marked handled rather than ignored.
func _accept_expected_load_errors() -> void:
	for err in get_errors():
		err.handled = true


func test_prefer_gpu_public_api_and_debug_aliases_share_state() -> void:
	DSGD.set_prefer_gpu(false)
	assert_false(DSGD.get_prefer_gpu(), "public setter updates public getter")
	assert_false(DSGD.get_debug_prefer_gpu(), "public setter is visible through the debug alias")
	DSGD.set_debug_prefer_gpu(true)
	assert_true(DSGD.get_prefer_gpu(), "debug setter updates the public getter")
	assert_true(DSGD.get_debug_prefer_gpu(), "debug setter updates the debug getter")


func test_prefer_gpu_reads_direct_dscontext_override() -> void:
	if not Engine.has_singleton("DSContext"):
		pass_test("DSContext singleton unavailable")
		return
	var ctx: Object = Engine.get_singleton("DSContext")
	if not ctx.has_method("set_prefer_gpu") or not ctx.has_method("get_prefer_gpu"):
		pass_test("DSContext prefer_gpu bindings unavailable")
		return
	ctx.call("set_prefer_gpu", false)
	assert_false(DSGD.get_prefer_gpu(), "DSGD.get_prefer_gpu() reflects direct DSContext.set_prefer_gpu(false)")
	ctx.call("set_prefer_gpu", true)
	assert_true(DSGD.get_prefer_gpu(), "DSGD.get_prefer_gpu() reflects direct DSContext.set_prefer_gpu(true)")


func test_request_load_records_public_prefer_gpu_choice() -> void:
	DSGD.set_prefer_gpu(false)
	var task: DSLoadTask = DSGD.request_load(MISSING_TEXTURE)
	_accept_expected_load_errors()
	assert_not_null(task, "request_load returns a task even for a missing path")
	assert_false(task.get_prefer_gpu(), "the task captures the public preference")


func test_load_texture_async_returns_texture_for_loose_image() -> void:
	_cleanup_tmp()
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(TMP_DIR))
	var path := TMP_DIR.path_join("albedo.tres")
	var img := Image.create(8, 8, false, Image.FORMAT_RGBA8)
	img.fill(Color(0.2, 0.4, 0.6, 1.0))
	assert_eq(ResourceSaver.save(ImageTexture.create_from_image(img), path), OK, "saved a loose texture fixture")
	var tex: Texture = await DSGD.load_texture_async(path)
	assert_not_null(tex, "load_texture_async returns a texture")
	assert_true(tex is Texture2D, "a single image resolves to a Texture2D subclass")


func test_load_texture_async_returns_null_for_missing_path() -> void:
	var tex: Texture = await DSGD.load_texture_async(MISSING_TEXTURE)
	_accept_expected_load_errors()
	assert_null(tex, "a failed texture load returns null instead of a wrong-type resource")


func test_load_and_mount_async_missing_scene_leaves_parent_unchanged() -> void:
	var parent := Node.new()
	add_child_autofree(parent)
	var before := parent.get_child_count()
	var mounted: Node = await DSGD.load_and_mount_async(parent, MISSING_SCENE)
	_accept_expected_load_errors()
	assert_null(mounted, "a missing scene produces no mounted root")
	assert_eq(parent.get_child_count(), before, "the parent is untouched on a failed load")


func test_load_and_mount_async_mounts_a_valid_scene() -> void:
	_cleanup_tmp()
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(TMP_DIR))
	var root := Node.new()
	root.name = "FacadeRoot"
	var packed := PackedScene.new()
	assert_eq(packed.pack(root), OK, "packed a small scene fixture")
	root.free()
	var path := TMP_DIR.path_join("facade_scene.tscn")
	assert_eq(ResourceSaver.save(packed, path), OK, "saved the scene fixture")

	var parent := Node.new()
	add_child_autofree(parent)
	var mounted: Node = await DSGD.load_and_mount_async(parent, path)
	assert_not_null(mounted, "a successful load mounts a root")
	if mounted != null:
		assert_eq(mounted.get_parent(), parent, "the mounted root is attached to the requested parent")
		assert_eq(mounted.name, "FacadeRoot", "the mounted root comes from the loaded scene")
