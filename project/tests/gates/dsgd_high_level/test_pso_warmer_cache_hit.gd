extends SceneTree

## Windowed D3D12 smoke test verifying DSPsoWarmer cache hit when force=false.
## Must NOT be run with --headless (DSPsoWarmer short-circuits under headless).

const TMP_DIR := "user://test_pso_warmer_cache_hit"

var _failures: int = 0
var _done: bool = false


func _fail(msg: String) -> void:
	_failures += 1
	push_error("FAIL: " + msg)
	print("FAIL: " + msg)


func _assert(cond: bool, msg: String) -> void:
	if not cond:
		_fail(msg)
	else:
		print("PASS: " + msg)


func _cleanup_tmp() -> void:
	var abs_dir := ProjectSettings.globalize_path(TMP_DIR)
	if DirAccess.dir_exists_absolute(abs_dir):
		var da := DirAccess.open(TMP_DIR)
		if da != null:
			da.list_dir_begin()
			var name := da.get_next()
			while not name.is_empty():
				if not da.current_is_dir():
					da.remove(name)
				name = da.get_next()
			da.list_dir_end()
		DirAccess.remove_absolute(abs_dir)


func _initialize() -> void:
	var watchdog := create_timer(15.0)
	watchdog.timeout.connect(func() -> void:
		if not _done:
			_fail("Watchdog timeout (15s) exceeded")
			quit(1)
	)
	call_deferred("_run_tests")


func _run_tests() -> void:
	if DisplayServer.get_name() == "headless":
		print("SKIP: DSPsoWarmer requires a windowed renderer (not headless)")
		_done = true
		quit(0)
		return

	_cleanup_tmp()
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(TMP_DIR))

	if ClassDB.class_exists("DSPsoWarmer"):
		var clear_warmer: Object = ClassDB.instantiate("DSPsoWarmer")
		if clear_warmer != null and clear_warmer.has_method("clear_cache"):
			clear_warmer.call("clear_cache")

	var mat := StandardMaterial3D.new()
	mat.albedo_color = Color(0.9, 0.3, 0.2, 1.0)
	var mesh := BoxMesh.new()
	mesh.material = mat
	var mi := MeshInstance3D.new()
	mi.mesh = mesh
	var packed := PackedScene.new()
	_assert(packed.pack(mi) == OK, "Packed PSO test scene")
	mi.free()
	var scene_path := TMP_DIR.path_join("pso_scene.tscn")
	_assert(ResourceSaver.save(packed, scene_path) == OK, "Saved PSO test scene")

	var host := Node3D.new()
	root.add_child(host)
	await process_frame

	var p1 := ResourceLoader.load(scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE) as PackedScene
	var scenes1: Array[PackedScene] = [p1]
	var stats1: Dictionary = await DSGD.warm_scene_pipelines_async(host, scenes1, 4000, false)
	_assert(bool(stats1.get("ok", false)), "First warm_scene_pipelines_async succeeded")
	_assert(not bool(stats1.get("skipped_from_cache", true)), "First warm was not skipped_from_cache")

	var p2 := ResourceLoader.load(scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE) as PackedScene
	var scenes2: Array[PackedScene] = [p2]
	var stats2: Dictionary = await DSGD.warm_scene_pipelines_async(host, scenes2, 4000, false)
	_assert(bool(stats2.get("ok", false)), "Second warm_scene_pipelines_async succeeded")
	_assert(bool(stats2.get("skipped_from_cache", false)), "Second warm hit cache (skipped_from_cache == true)")
	_assert(int(stats2.get("frames", -1)) == 0, "Second warm took 0 frames")

	host.queue_free()
	_cleanup_tmp()
	_done = true
	print("SUMMARY: failures=%d" % _failures)
	quit(0 if _failures == 0 else 1)
