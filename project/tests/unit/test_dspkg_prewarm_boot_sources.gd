extends GutTest

## Boot-prefix sources for prewarm sequences: manifest resolution, ordering,
## stale-capture rejection, capture lifecycle, and local cache merge.

const Plugin = preload("res://addons/directstorage_accelerator/scripts/ds_export_plugin.gd")


func test_manifest_boot_paths_and_sequence_order() -> void:
	var scene := "res://tests/unit/test_ds_export_plugin_dep_paths.gd"
	var deps := PackedStringArray(["res://a.png", "res://b.png", "res://c.png"])
	var manifest := {
		scene: {
			"scene_hash": FileAccess.get_sha256(scene),
			"entries": [{"path": "res://c.png", "first_frame": 0}, {"path": "res://a.png", "first_frame": 1}],
		},
	}
	var sources: Dictionary = {}
	var boot := Plugin._resolve_prewarm_boot(scene, deps, {}, manifest, "auto", sources)
	assert_eq(boot, PackedStringArray(["res://c.png", "res://a.png"]))
	assert_eq(int(sources.get("manifest", 0)), 1)
	var sequence := Plugin._build_prewarm_sequence(scene, deps, boot)
	assert_eq(int(sequence["boot_count"]), 2)
	assert_eq(sequence["paths"], PackedStringArray(["res://c.png", "res://a.png", "res://b.png"]))
	var filtered := Plugin._build_prewarm_sequence(scene, deps, PackedStringArray(["res://unknown.png", "res://b.png"]))
	assert_eq(int(filtered["boot_count"]), 1)
	assert_eq(filtered["paths"], PackedStringArray(["res://b.png", "res://a.png", "res://c.png"]))


func test_manual_override_wins_and_capture_does_not_crawl() -> void:
	var scene := "res://does_not_exist_scene.tscn"
	var deps := PackedStringArray(["res://a.png", "res://b.png"])
	var manifest := {scene: {"entries": [{"path": "res://b.png"}]}}
	var manual := {scene: PackedStringArray(["res://a.png"])}
	var sources: Dictionary = {}
	assert_eq(Plugin._resolve_prewarm_boot(scene, deps, manual, manifest, "auto", sources), PackedStringArray(["res://a.png"]))
	assert_eq(int(sources.get("manual", 0)), 1)
	var capture_sources: Dictionary = {}
	assert_eq(Plugin._resolve_prewarm_boot("res://other.tscn", deps, {}, manifest, "capture", capture_sources), PackedStringArray())


func test_stale_manifest_hash_is_rejected() -> void:
	var real_scene := "res://tests/unit/test_ds_export_plugin_dep_paths.gd"
	assert_true(FileAccess.file_exists(real_scene))
	var deps := PackedStringArray(["res://a.png"])
	var stale_manifest := {real_scene: {"scene_hash": "stale-hash", "entries": [{"path": "res://a.png"}]}}
	var sources: Dictionary = {}
	assert_eq(Plugin._resolve_prewarm_boot(real_scene, deps, {}, stale_manifest, "capture", sources), PackedStringArray())


func test_manifest_capture_requires_positively_matching_scene_hash() -> void:
	var real_scene := "res://main.tscn"
	assert_true(FileAccess.file_exists(real_scene))
	var deps := PackedStringArray(["res://a.png", "res://b.png"])
	var boot_entries := [{"path": "res://b.png"}, {"path": "res://a.png"}]
	var expected_boot := PackedStringArray(["res://b.png", "res://a.png"])

	# A correct hash must still be trusted.
	var good_hash := FileAccess.get_sha256(real_scene)
	var good_manifest := {real_scene: {"scene_hash": good_hash, "entries": boot_entries}}
	var good_sources: Dictionary = {}
	assert_eq(Plugin._resolve_prewarm_boot(real_scene, deps, {}, good_manifest, "auto", good_sources), expected_boot)
	assert_eq(int(good_sources.get("manifest", 0)), 1)

	# A missing scene_hash key must not be treated as a current capture.
	var no_hash_manifest := {real_scene: {"entries": boot_entries}}
	var no_hash_sources: Dictionary = {}
	Plugin._resolve_prewarm_boot(real_scene, deps, {}, no_hash_manifest, "auto", no_hash_sources)
	assert_eq(int(no_hash_sources.get("manifest", 0)), 0)

	# An unresolved scene path gives an empty expected hash and must be rejected.
	# Use capture mode so the rejection returns before the heuristic tries to load
	# the missing resource and logs an engine error GUT would count as unexpected.
	var ghost := "res://does_not_exist_scene.tscn"
	var ghost_manifest := {ghost: {"scene_hash": good_hash, "entries": boot_entries}}
	var ghost_sources: Dictionary = {}
	assert_eq(Plugin._resolve_prewarm_boot(ghost, deps, {}, ghost_manifest, "capture", ghost_sources), PackedStringArray())
	assert_eq(int(ghost_sources.get("manifest", 0)), 0)

	# Capture mode must fail closed as well.
	var capture_sources: Dictionary = {}
	assert_eq(Plugin._resolve_prewarm_boot(real_scene, deps, {}, no_hash_manifest, "capture", capture_sources), PackedStringArray())
	assert_eq(int(capture_sources.get("manifest", 0)), 0)


func test_capture_lifecycle() -> void:
	if not Engine.has_singleton("DSTextureCache"):
		pass_test("DSTextureCache singleton unavailable")
		return
	var cache: Object = Engine.get_singleton("DSTextureCache")
	assert_true(cache.has_method("begin_prewarm_capture"))
	cache.call("begin_prewarm_capture", 2)
	assert_true(bool(cache.call("is_prewarm_capture_active")))
	cache.call("advance_prewarm_capture_frame")
	assert_true(bool(cache.call("is_prewarm_capture_active")))
	cache.call("advance_prewarm_capture_frame")
	assert_false(bool(cache.call("is_prewarm_capture_active")))
	var result: Dictionary = cache.call("take_prewarm_capture")
	assert_eq(int(result.get("frames", 0)), 2)
	assert_true(result.get("paths", null) is PackedStringArray)
	assert_true(result.get("first_frames", null) is PackedInt32Array)


func test_merge_capture_manifest_keeps_multiple_scenes() -> void:
	var path := "user://dsgd_test_prewarm_boot.json"
	var abs_path := ProjectSettings.globalize_path(path)
	if FileAccess.file_exists(path):
		DirAccess.remove_absolute(abs_path)
	var err: Error = DSPreloader._merge_prewarm_boot_manifest(path, "res://a.tscn", 2, [{"path": "res://x.png", "first_frame": 0}])
	assert_eq(err, OK)
	err = DSPreloader._merge_prewarm_boot_manifest(path, "res://b.tscn", 1, [{"path": "res://y.png", "first_frame": 0}])
	assert_eq(err, OK)
	var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(path))
	assert_true(parsed is Dictionary)
	assert_eq(int(parsed.get("schema", 0)), 1)
	var scenes: Dictionary = parsed.get("scenes", {})
	assert_eq(scenes.size(), 2)
	assert_eq(String(scenes["res://b.tscn"]["entries"][0]["path"]), "res://y.png")
	DirAccess.remove_absolute(abs_path)
