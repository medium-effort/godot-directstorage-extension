# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends GutTest

## Coverage for the Batch 2 DSGD facade: cache residency control and the
## curated capability snapshot. Uses the bound DSTextureCache singleton so the
## fixtures are deterministic in headless mode.

const TMP_DIR := "user://test_dsgd_facade_residency"

var _cache: Object = null
var _path_a: String = ""
var _path_b: String = ""
var _prev_entries: int = 512
var _prev_vram_mb: int = 0


func before_each() -> void:
	_cache = Engine.get_singleton("DSTextureCache") if Engine.has_singleton("DSTextureCache") else null
	_cleanup_tmp()
	if _cache == null:
		return
	_prev_entries = int(_cache.call("get_max_entries"))
	_prev_vram_mb = int(_cache.call("get_max_vram_mb"))
	_cache.call("clear")
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(TMP_DIR))

	_path_a = TMP_DIR.path_join("residency_a.png")
	_path_b = TMP_DIR.path_join("residency_b.png")
	var image := Image.create(8, 8, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.1, 0.2, 0.3, 1.0))
	_cache.call("store", _path_a, ImageTexture.create_from_image(image))
	image.fill(Color(0.4, 0.5, 0.6, 1.0))
	_cache.call("store", _path_b, ImageTexture.create_from_image(image))


func after_each() -> void:
	if _cache != null:
		_cache.call("clear")
		_cache.call("set_max_entries", _prev_entries)
		_cache.call("set_max_vram_mb", _prev_vram_mb)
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


func test_get_residency_reports_cache_counts_and_limits() -> void:
	if _cache == null:
		pass_test("DSTextureCache singleton unavailable")
		return
	var residency: Dictionary = DSGD.get_residency()
	for key in ["cached_bytes", "cached_count", "max_vram_mb", "max_entries", "pending_prewarm", "unbuilt_prewarm"]:
		assert_true(residency.has(key), "residency includes '%s'" % key)
	assert_eq(residency["cached_count"], int(_cache.call("get_cached_count")), "cached_count matches the cache")
	assert_eq(residency["max_entries"], _prev_entries, "max_entries matches the cache")
	assert_eq(residency["max_vram_mb"], _prev_vram_mb, "max_vram_mb matches the cache")


func test_release_drops_only_the_requested_entry_and_preserves_held_texture() -> void:
	if _cache == null:
		pass_test("DSTextureCache singleton unavailable")
		return
	var held: Texture2D = _cache.call("get_cached", _path_a)
	assert_not_null(held, "obtained an external reference to the first texture")
	var before: int = int(_cache.call("get_cached_count"))
	var dropped: int = DSGD.release(PackedStringArray([_path_a]))
	assert_eq(dropped, 1, "one cache entry was dropped")
	assert_eq(int(_cache.call("get_cached_count")), before - 1, "the other cached texture stays resident")
	assert_true(is_instance_valid(held), "a held texture remains a valid instance after eviction")
	assert_eq(held.get_width(), 8, "the held texture is still usable")
	assert_not_null(_cache.call("get_cached", _path_b), "the unreleased path is still cached")


func test_release_unused_drops_unheld_entries() -> void:
	if _cache == null:
		pass_test("DSTextureCache singleton unavailable")
		return
	assert_eq(int(_cache.call("get_cached_count")), 2, "two fixtures were cached")
	DSGD.release_unused()
	assert_eq(int(_cache.call("get_cached_count")), 0, "the unused sweep drops both unheld entries")


func test_set_vram_budget_mb_round_trips_through_the_cache() -> void:
	if _cache == null:
		pass_test("DSTextureCache singleton unavailable")
		return
	DSGD.set_vram_budget_mb(7)
	assert_eq(int(_cache.call("get_max_vram_mb")), 7, "runtime budget is applied")
	DSGD.set_vram_budget_mb(0)
	assert_eq(int(_cache.call("get_max_vram_mb")), 0, "zero disables the byte cap")


func test_get_capabilities_returns_a_stable_projection_in_headless() -> void:
	var caps: Dictionary = DSGD.get_capabilities()
	for key in ["backend", "codecs", "gpu_decompression_enabled", "gpu_tier", "zstd_gpu_available", "is_d3d12", "is_uma", "loader_gpu_loads", "loader_hits", "loader_cpu_fallbacks", "settings"]:
		assert_true(caps.has(key), "capabilities include '%s'" % key)
	assert_true(caps["codecs"] is Dictionary, "codecs is a stable projection dictionary")
	for codec_key in ["gdeflate", "zstd"]:
		assert_true(caps["codecs"].has(codec_key), "codecs include '%s'" % codec_key)
		assert_true(str(caps["codecs"][codec_key]) in ["NONE", "CPU_FALLBACK", "GPU_FALLBACK", "GPU_OPTIMIZED"], "codec tier is a known label")
	assert_true(caps["zstd_gpu_available"] is bool, "zstd_gpu_available is a boolean")
	assert_true(caps["settings"] is Dictionary, "settings is a read-only snapshot dictionary")
	assert_true(caps["loader_hits"] is int, "loader_hits is an integer")
	assert_false(str(caps["backend"]).is_empty(), "backend label is populated")


func test_release_expands_a_scene_path_into_its_texture_dependencies() -> void:
	if _cache == null:
		pass_test("DSTextureCache singleton unavailable")
		return
	var dep_path := TMP_DIR.path_join("scene_dep.png")
	var image := Image.create(8, 8, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.7, 0.8, 0.9, 1.0))
	_cache.call("store", dep_path, ImageTexture.create_from_image(image))

	# Author the scene directly: an ext_resource path is enough for the
	# dependency walk, and no PNG importer is needed in a headless worktree.
	var scene_path := TMP_DIR.path_join("residency_scene.tscn")
	var scene_text := "[gd_scene load_steps=2 format=3]\n\n[ext_resource type=\"Texture2D\" path=\"%s\" id=\"1_dep\"]\n\n[node name=\"Root\" type=\"Sprite2D\"]\ntexture = ExtResource(\"1_dep\")\n" % dep_path
	var file := FileAccess.open(scene_path, FileAccess.WRITE)
	assert_not_null(file, "opened the scene fixture for writing")
	if file == null:
		return
	file.store_string(scene_text)
	file.close()

	var deps: PackedStringArray = DSPreloader.collect_scene_textures(scene_path)
	assert_true(deps.has(dep_path), "the scene dependency graph yields the declared texture path")
	var before: int = int(_cache.call("get_cached_count"))
	var dropped: int = DSGD.release(PackedStringArray([scene_path]))
	assert_gt(dropped, 0, "releasing the scene path evicts its declared texture")
	assert_eq(int(_cache.call("get_cached_count")), before - dropped, "cache count reflects the evictions")
