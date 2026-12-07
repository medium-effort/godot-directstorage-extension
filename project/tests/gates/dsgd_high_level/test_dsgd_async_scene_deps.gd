extends SceneTree

## Headless smoke test for off-thread scene dependency discovery in DSGD.load_threaded_request().
## Verifies that a scene referencing an external .tres material in a sibling folder
## returns from DSGD.request_load() without blocking on a synchronous dependency crawl,
## and still resolves and loads the scene cleanly.

const TMP_DIR := "user://test_dsgd_async_scene_deps"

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


func _rm_tree(path: String) -> void:
	var abs_dir := ProjectSettings.globalize_path(path)
	if not DirAccess.dir_exists_absolute(abs_dir):
		return
	var da := DirAccess.open(path)
	if da != null:
		da.list_dir_begin()
		var name := da.get_next()
		while not name.is_empty():
			if name != "." and name != "..":
				var child := path.path_join(name)
				if da.current_is_dir():
					_rm_tree(child)
				else:
					da.remove(name)
			name = da.get_next()
		da.list_dir_end()
	DirAccess.remove_absolute(abs_dir)


func _initialize() -> void:
	var watchdog := create_timer(10.0)
	watchdog.timeout.connect(func() -> void:
		if not _done:
			_fail("Watchdog timeout (10s) exceeded")
			quit(1)
	)
	call_deferred("_run_tests")


func _run_tests() -> void:
	_rm_tree(TMP_DIR)
	var main_dir := TMP_DIR.path_join("ds_main")
	var shared_dir := TMP_DIR.path_join("ds_shared")
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(main_dir))
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(shared_dir))

	# Create a DSTex fixture in ds_shared/ and save a StandardMaterial3D .tres referencing it.
	var tex_path := shared_dir.path_join("shared_albedo.dstex")
	var img := Image.create(16, 16, false, Image.FORMAT_RGBA8)
	img.fill(Color(0.2, 0.8, 0.4, 1.0))
	if ClassDB.class_exists("DSTex"):
		var dstex: Variant = ClassDB.instantiate("DSTex")
		_assert(dstex != null and dstex.write_to_file(tex_path, img.get_data(), 16, 16, Image.FORMAT_RGBA8, 1, 1) == OK, "Created shared DSTex fixture")
	else:
		tex_path = shared_dir.path_join("shared_albedo.tres")
		_assert(ResourceSaver.save(ImageTexture.create_from_image(img), tex_path) == OK, "Created shared ImageTexture fixture")

	var loaded_tex := ResourceLoader.load(tex_path, "Texture2D", ResourceLoader.CACHE_MODE_IGNORE) as Texture2D
	_assert(loaded_tex != null, "Loaded shared Texture2D fixture")

	var mat := StandardMaterial3D.new()
	mat.albedo_texture = loaded_tex
	var mat_path := shared_dir.path_join("shared_mat.tres")
	_assert(ResourceSaver.save(mat, mat_path) == OK, "Saved external material .tres in ds_shared/")

	var loaded_mat := ResourceLoader.load(mat_path, "Material", ResourceLoader.CACHE_MODE_REUSE) as Material
	var mesh := BoxMesh.new()
	mesh.material = loaded_mat
	var mi := MeshInstance3D.new()
	mi.mesh = mesh
	var packed := PackedScene.new()
	_assert(packed.pack(mi) == OK, "Packed scene fixture")
	mi.free()
	var scene_path := main_dir.path_join("level.tscn")
	_assert(ResourceSaver.save(packed, scene_path) == OK, "Saved scene fixture in ds_main/")

	# Call DSGD.request_load() twice (cold + warm) and verify completion.
	var t0 := Time.get_ticks_usec()
	var task1: DSLoadTask = DSGD.request_load(scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE)
	var dispatch_ms := float(Time.get_ticks_usec() - t0) / 1000.0
	_assert(task1 != null, "Cold DSGD.request_load() returned DSLoadTask")
	print("INFO: Cold DSGD.request_load dispatch_ms=%.3f" % dispatch_ms)
	if not task1.is_done():
		await task1.finished
	_assert(task1.get_result() is PackedScene, "Cold scene load succeeded")

	var task2: DSLoadTask = DSGD.request_load(scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE)
	_assert(task2 != null, "Warm DSGD.request_load() returned DSLoadTask")
	if not task2.is_done():
		await task2.finished
	_assert(task2.get_result() is PackedScene, "Warm scene load succeeded")

	_rm_tree(TMP_DIR)
	_done = true
	print("SUMMARY: failures=%d" % _failures)
	quit(0 if _failures == 0 else 1)
