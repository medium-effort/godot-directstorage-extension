extends SceneTree

## Headless smoke test for DSGD.set_debug_prefer_gpu() and DSGD.supports_prefer_gpu().
##
## Run from worktree root via:
##   & .agents/skills/godot-specifics/scripts/run_headless_test.ps1 `
##       -Target "test_dsgd_debug_prefer_gpu.gd" ... (with --path project -s res://tests/gates/dsgd_high_level/test_dsgd_debug_prefer_gpu.gd)

const TMP_DIR := "user://test_dsgd_debug_prefer_gpu"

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
			var fname := da.get_next()
			while not fname.is_empty():
				if not da.current_is_dir():
					da.remove(fname)
				fname = da.get_next()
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
	# 1. Default state and setter/getter round-trip.
	_assert(DSGD.get_debug_prefer_gpu() == true, "DSGD.get_debug_prefer_gpu() defaults to true")
	DSGD.set_debug_prefer_gpu(false)
	_assert(DSGD.get_debug_prefer_gpu() == false, "DSGD.set_debug_prefer_gpu(false) updates getter")
	DSGD.set_debug_prefer_gpu(true)
	_assert(DSGD.get_debug_prefer_gpu() == true, "DSGD.set_debug_prefer_gpu(true) restores getter")

	# 2. Capability probe.
	var native_present := ClassDB.class_exists("DSTextureCache")
	if native_present:
		_assert(DSGD.supports_prefer_gpu() == true, "DSGD.supports_prefer_gpu() is true when DSTextureCache is loaded")
	else:
		_assert(DSGD.supports_prefer_gpu() == false, "DSGD.supports_prefer_gpu() is false without DSTextureCache")

	# 3. Fixture setup: a 16x16 PNG + a PackedScene referencing it on a MeshInstance3D.
	_cleanup_tmp()
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(TMP_DIR))

	var tex_path := TMP_DIR.path_join("albedo.dstex")
	var img := Image.create(16, 16, false, Image.FORMAT_RGBA8)
	img.fill(Color(0.25, 0.5, 0.75, 1.0))
	if ClassDB.class_exists("DSTex"):
		var dstex: Variant = ClassDB.instantiate("DSTex")
		_assert(dstex != null and dstex.write_to_file(tex_path, img.get_data(), 16, 16, Image.FORMAT_RGBA8, 1, 1) == OK, "Created temporary DSTex fixture")
	else:
		tex_path = TMP_DIR.path_join("albedo.tres")
		_assert(ResourceSaver.save(ImageTexture.create_from_image(img), tex_path) == OK, "Created temporary ImageTexture fixture")

	var scene_path := TMP_DIR.path_join("test_scene.tscn")
	var loaded_tex := ResourceLoader.load(tex_path, "Texture2D", ResourceLoader.CACHE_MODE_IGNORE) as Texture2D
	_assert(loaded_tex != null, "Loaded fixture Texture2D for scene authoring")

	var mat := StandardMaterial3D.new()
	mat.albedo_texture = loaded_tex
	var mesh := BoxMesh.new()
	mesh.material = mat
	var mi := MeshInstance3D.new()
	mi.mesh = mesh
	var packed := PackedScene.new()
	_assert(packed.pack(mi) == OK, "Packed temporary scene fixture")
	mi.free()
	_assert(ResourceSaver.save(packed, scene_path) == OK, "Saved temporary scene fixture")

	# 4. Exercise DSGD.request_load with debug_prefer_gpu = false.
	DSGD.set_debug_prefer_gpu(false)
	var tex_task: DSLoadTask = DSGD.request_load(tex_path, "Texture2D", ResourceLoader.CACHE_MODE_REUSE)
	_assert(tex_task != null, "DSGD.request_load(texture) returned a DSLoadTask")
	_assert(tex_task.get_prefer_gpu() == false, "tex_task.get_prefer_gpu() records false")
	if not tex_task.is_done():
		await tex_task.finished
	var res_tex: Resource = tex_task.get_result()
	_assert(res_tex is Texture2D, "Texture load completed with a Texture2D")
	_assert(not (res_tex is Texture2DRD), "CPU route did not return Texture2DRD")

	var scene_task: DSLoadTask = DSGD.request_load(scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE)
	_assert(scene_task != null, "DSGD.request_load(scene) returned a DSLoadTask")
	_assert(scene_task.get_prefer_gpu() == false, "scene_task.get_prefer_gpu() records false")
	if not scene_task.is_done():
		await scene_task.finished
	var res_scene := scene_task.get_result() as PackedScene
	_assert(res_scene != null, "Scene load completed with a PackedScene")

	# 5. Restore default and verify task marker flips back to true.
	DSGD.set_debug_prefer_gpu(true)
	var default_task: DSLoadTask = DSGD.request_load(tex_path, "Texture2D", ResourceLoader.CACHE_MODE_REUSE)
	_assert(default_task.get_prefer_gpu() == true, "default_task.get_prefer_gpu() records true after restore")
	if not default_task.is_done():
		await default_task.finished

	_cleanup_tmp()
	_done = true
	print("SUMMARY: failures=%d" % _failures)
	quit(0 if _failures == 0 else 1)
