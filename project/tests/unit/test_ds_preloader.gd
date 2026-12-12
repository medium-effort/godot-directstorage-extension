extends GutTest

const PreloaderScript := preload("uid://h8ts55gju2q4")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const PROBE_DIR := "res://gut_tmp_ds_preloader/"
const DSPKG_PATH := "res://textures.dspkg"
const FORCE_ARCHIVE_SETTING := "dsgd_extension/force_archive_resolution"
const SKIP_IMPORT_SETTING := "dsgd_extension/skip_archive_import_check"
const TEX_W := 64
const TEX_H := 64
const SET_N := 3
const MAX_PUMP_FRAMES := 600

var _had_force_archive := false
var _prev_force_archive: Variant = null
var _had_skip_import := false
var _prev_skip_import: Variant = null


func before_each() -> void:
	Helpers.ensure_clean_dir(PROBE_DIR)
	_had_force_archive = ProjectSettings.has_setting(FORCE_ARCHIVE_SETTING)
	_prev_force_archive = ProjectSettings.get_setting(FORCE_ARCHIVE_SETTING) if _had_force_archive else null
	ProjectSettings.set_setting(FORCE_ARCHIVE_SETTING, true)
	_had_skip_import = ProjectSettings.has_setting(SKIP_IMPORT_SETTING)
	_prev_skip_import = ProjectSettings.get_setting(SKIP_IMPORT_SETTING) if _had_skip_import else null
	ProjectSettings.set_setting(SKIP_IMPORT_SETTING, false)


func after_each() -> void:
	Helpers.restore_setting(FORCE_ARCHIVE_SETTING, _had_force_archive, _prev_force_archive)
	Helpers.restore_setting(SKIP_IMPORT_SETTING, _had_skip_import, _prev_skip_import)
	if Engine.has_singleton("DSTextureCache"):
		Engine.get_singleton("DSTextureCache").clear()
	if Engine.has_singleton("DSContext"):
		var ctx := Engine.get_singleton("DSContext")
		if ctx != null and ctx.is_initialized():
			ctx.shutdown_ds()
	var abs_pkg := ProjectSettings.globalize_path(DSPKG_PATH)
	if FileAccess.file_exists(abs_pkg):
		DirAccess.remove_absolute(abs_pkg)
	Helpers.rm_dir_recursive(PROBE_DIR)


func test_async_prewarm_archive_import_and_cancel() -> void:
	var ctx := Engine.get_singleton("DSContext")
	var cache := Engine.get_singleton("DSTextureCache")
	assert_not_null(ctx)
	assert_not_null(cache)
	assert_true(ctx.initialize_ds())
	var gpu: bool = bool(ctx.is_d3d12_backend())

	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(180)

	var set_pkg: Array[String] = []
	var set_imp: Array[String] = []
	var pkg_dstex: Array[String] = []
	for i in SET_N:
		var dstex := PROBE_DIR + "pkg_%02d.dstex" % i
		_write_dstex(dstex, payload)
		pkg_dstex.append(dstex)
		set_pkg.append(PROBE_DIR + "pkg_%02d.png" % i)
	for i in SET_N:
		var dstex := PROBE_DIR + "imp_%02d.dstex" % i
		var png := PROBE_DIR + "imp_%02d.png" % i
		_write_dstex(dstex, payload)
		_write_import(png, dstex)
		set_imp.append(png)

	var dspkg := DSPkg.new()
	assert_eq(dspkg.create(ProjectSettings.globalize_path(DSPKG_PATH)), OK)
	for i in set_pkg.size():
		assert_eq(dspkg.add_texture(set_pkg[i], pkg_dstex[i]), OK)
	assert_eq(dspkg.finalize(), OK)

	var scene_path := PROBE_DIR + "probe_scene.tscn"
	_write_scene(scene_path, set_imp[0])

	assert_true(PreloaderScript.is_stream_prewarm_available())
	var collected: PackedStringArray = PreloaderScript.collect_scene_textures(scene_path)
	assert_true(set_imp[0] in collected)

	var tag_pkg := PreloaderScript.prewarm_async(PackedStringArray(set_pkg))
	assert_gt(tag_pkg, 0)
	assert_true(await _pump_until(ctx, cache, tag_pkg))
	for p in set_pkg:
		var tex: Texture2D = cache.get_cached(p, 1)
		assert_not_null(tex)
		if not gpu:
			assert_true(tex is ImageTexture)

	var tag_imp := PreloaderScript.prewarm_async(PackedStringArray(set_imp))
	assert_gt(tag_imp, 0)
	assert_ne(tag_imp, tag_pkg)
	assert_true(await _pump_until(ctx, cache, tag_imp))

	var unknown_state: Dictionary = PreloaderScript.get_prewarm_state(999999999)
	assert_true(bool(unknown_state.get("complete", false)))
	assert_eq(unknown_state.get("progress", Vector2i(-1, -1)), Vector2i(0, 0))

	ctx.cancel_prewarm(tag_imp)
	ctx.cancel_prewarm(999999999)
	assert_true(ctx.is_prewarm_complete(999999999))


func test_prewarm_variant_only_import_remap() -> void:
	# A VRAM-compressed .import has `path.s3tc` and no plain `path`. The runtime
	# resolver must still find the .dstex or the texture silently skips prewarm.
	var ctx := Engine.get_singleton("DSContext")
	var cache := Engine.get_singleton("DSTextureCache")
	assert_not_null(ctx)
	assert_not_null(cache)
	assert_true(ctx.initialize_ds())

	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(120)
	var png := PROBE_DIR + "variant_remap.png"
	var dstex := PROBE_DIR + "variant_remap.dstex"
	_write_dstex(dstex, payload)
	var imp := FileAccess.open(png + ".import", FileAccess.WRITE)
	assert_not_null(imp)
	imp.store_string("[remap]\n\nimporter=\"directstorage_texture\"\npath.s3tc=\"" + dstex + "\"\n")
	imp.close()

	var tag := PreloaderScript.prewarm_async(PackedStringArray([png]))
	assert_gt(tag, 0)
	assert_true(await _pump_until(ctx, cache, tag))
	assert_not_null(cache.get_cached(png, 1))


func test_archive_discovery_uses_toc_as_image_texture_flag() -> void:
	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(180)

	var normal_png := PROBE_DIR + "toc_normal.png"
	var compat_png := PROBE_DIR + "toc_compat.png"
	var normal_dstex := PROBE_DIR + "toc_normal.dstex"
	var compat_dstex := PROBE_DIR + "toc_compat.dstex"
	_write_dstex(normal_dstex, payload, false)
	_write_dstex(compat_dstex, payload, true)

	var dspkg := DSPkg.new()
	assert_eq(dspkg.create(ProjectSettings.globalize_path(DSPKG_PATH)), OK)
	assert_eq(dspkg.add_texture(normal_png, normal_dstex), OK)
	assert_eq(dspkg.add_texture(compat_png, compat_dstex), OK)
	assert_eq(dspkg.finalize(), OK)

	var reader := DSPkg.new()
	assert_eq(reader.open(ProjectSettings.globalize_path(DSPKG_PATH)), OK)
	var normal_info: Dictionary = reader.call("get_entry_info", normal_png)
	var compat_info: Dictionary = reader.call("get_entry_info", compat_png)
	assert_false(bool(normal_info.get("as_image_texture", false)))
	assert_true(bool(compat_info.get("as_image_texture", false)))
	# No sidecars exist: a passing exclusion can only have come from the TOC.
	assert_false(FileAccess.file_exists(normal_png + ".import"))
	assert_false(FileAccess.file_exists(compat_png + ".import"))

	var collected: PackedStringArray = PreloaderScript.collect_scene_textures("", PackedStringArray([PROBE_DIR]))
	assert_true(normal_png in collected)
	assert_false(compat_png in collected)


func test_scene_index_keeps_extra_scan_dirs_coverage() -> void:
	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(180)
	var indexed_png := PROBE_DIR + "indexed.png"
	var extra_png := PROBE_DIR + "extra_dir.png"
	var indexed_dstex := PROBE_DIR + "indexed.dstex"
	var extra_dstex := PROBE_DIR + "extra_dir.dstex"
	_write_dstex(indexed_dstex, payload, false)
	_write_dstex(extra_dstex, payload, false)

	var scene_path := PROBE_DIR + "indexed_scene.tscn"
	var pkg := DSPkg.new()
	assert_eq(pkg.create(ProjectSettings.globalize_path(DSPKG_PATH)), OK)
	assert_eq(pkg.add_texture(indexed_png, indexed_dstex), OK)
	assert_eq(pkg.add_texture(extra_png, extra_dstex), OK)
	assert_eq(pkg.set_scene_dependencies(scene_path, PackedStringArray([indexed_png])), OK)
	assert_eq(pkg.finalize(), OK)

	# The index hit alone must still return only its own dependency.
	var indexed_only: PackedStringArray = PreloaderScript.collect_scene_textures(scene_path)
	assert_eq(indexed_only, PackedStringArray([indexed_png]))

	# With a caller directory requested, the indexed dependency and the
	# directory scan must both be present, sorted and de-duplicated.
	var merged: PackedStringArray = PreloaderScript.collect_scene_textures(scene_path, PackedStringArray([PROBE_DIR]))
	assert_true(extra_png in merged)
	assert_eq(merged, PackedStringArray([extra_png, indexed_png]))

	var control: PackedStringArray = PreloaderScript.collect_scene_textures("", PackedStringArray([PROBE_DIR]))
	assert_true(extra_png in control)


func test_resolve_scene_prewarm_dependencies_defaults_to_native() -> void:
	var scene_path := PROBE_DIR + "resolve_scene.tscn"
	_write_scene(scene_path, "")

	var loose_png := PROBE_DIR + "loose_sweep.png"
	var loose_dstex := PROBE_DIR + "loose_sweep.dstex"
	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(64)
	_write_dstex(loose_dstex, payload)
	_write_import(loose_png, loose_dstex)

	# Empty precollected and scan inputs: forward an empty array so DSRuntime
	# resolves the native prewarmable set, the same set DSGD uses.
	var default_deps: PackedStringArray = PreloaderScript.resolve_scene_prewarm_dependencies(scene_path)
	assert_true(default_deps.is_empty())

	# A precollected set always wins.
	var precollected := PackedStringArray([loose_png])
	var forwarded: PackedStringArray = PreloaderScript.resolve_scene_prewarm_dependencies(scene_path, PackedStringArray(), precollected)
	assert_eq(forwarded, precollected)

	# An explicit scan root opts into the directory sweep.
	var swept: PackedStringArray = PreloaderScript.resolve_scene_prewarm_dependencies(scene_path, PackedStringArray([PROBE_DIR]))
	assert_true(loose_png in swept)


func test_prewarm_scene_async_and_stage_cancels() -> void:
	await get_tree().process_frame
	await get_tree().process_frame

	var runtime := get_tree().root.get_node_or_null("DSRuntime")
	assert_not_null(runtime)

	var scene_a := PROBE_DIR + "scene_a.tscn"
	var scene_b := PROBE_DIR + "scene_b.tscn"
	var scene_c := PROBE_DIR + "scene_c.tscn"
	_write_scene(scene_a, "")
	_write_scene(scene_b, "")
	_write_scene(scene_c, "")

	var progress_events: Array[Dictionary] = []
	var on_prog := func(stage: String, progress: float) -> void:
		progress_events.append({"stage": stage, "progress": progress})

	var packed_a: PackedScene = await PreloaderScript.prewarm_scene_async(
		scene_a, PackedStringArray(), 16, true, 0, on_prog
	)
	assert_not_null(packed_a)
	assert_false(progress_events.is_empty())
	assert_eq(String(progress_events[progress_events.size() - 1]["stage"]), "done")

	var tag_b := PreloaderScript.start_scene_prewarm(scene_b)
	assert_gt(tag_b, 0)
	var fin_b := {"done": false, "packed": null}
	var cb_b := func(t: int, _p: String, packed: PackedScene) -> void:
		if t == tag_b:
			fin_b["done"] = true
			fin_b["packed"] = packed
	runtime.scene_prewarm_finished.connect(cb_b)
	PreloaderScript.cancel_scene_prewarm(tag_b)
	var guard := 0
	while not bool(fin_b["done"]) and guard < 240:
		await get_tree().process_frame
		guard += 1
	if runtime.scene_prewarm_finished.is_connected(cb_b):
		runtime.scene_prewarm_finished.disconnect(cb_b)
	assert_true(bool(fin_b["done"]))
	assert_null(fin_b["packed"])
	assert_true(bool(runtime.is_scene_prewarm_complete(tag_b)))

	var tag_c := int(runtime.start_scene_prewarm(scene_c, PackedStringArray()))
	assert_gt(tag_c, 0)
	var fin_c := {"done": false, "packed": null}
	var cb_c := func(t: int, _p: String, packed: PackedScene) -> void:
		if t == tag_c:
			fin_c["done"] = true
			fin_c["packed"] = packed
	runtime.scene_prewarm_finished.connect(cb_c)
	await get_tree().process_frame
	PreloaderScript.cancel_scene_prewarm(tag_c)
	var guard_c := 0
	while not bool(fin_c["done"]) and guard_c < 240:
		await get_tree().process_frame
		guard_c += 1
	if runtime.scene_prewarm_finished.is_connected(cb_c):
		runtime.scene_prewarm_finished.disconnect(cb_c)
	assert_true(bool(fin_c["done"]))
	assert_null(fin_c["packed"])
	assert_true(bool(runtime.is_scene_prewarm_complete(tag_c)))


func test_start_scene_prewarm_with_deps_completes_when_context_uninitialized() -> void:
	var runtime := get_tree().root.get_node_or_null("DSRuntime")
	assert_not_null(runtime)
	var ctx := Engine.get_singleton("DSContext")
	assert_not_null(ctx)
	if ctx.is_initialized():
		ctx.shutdown_ds()
	assert_false(bool(ctx.is_initialized()))

	var scene_d := PROBE_DIR + "scene_d_uninit.tscn"
	_write_scene(scene_d, "")
	var tag_d := int(runtime.start_scene_prewarm(scene_d, PackedStringArray(["res://nonexistent_probe.png"])))
	assert_gt(tag_d, 0)
	var fin_d := {"done": false, "packed": null}
	var cb_d := func(t: int, _p: String, packed: PackedScene) -> void:
		if t == tag_d:
			fin_d["done"] = true
			fin_d["packed"] = packed
	runtime.scene_prewarm_finished.connect(cb_d)
	var guard := 0
	while not bool(fin_d["done"]) and guard < 240:
		await get_tree().process_frame
		guard += 1
	if runtime.scene_prewarm_finished.is_connected(cb_d):
		runtime.scene_prewarm_finished.disconnect(cb_d)
	assert_true(bool(fin_d["done"]), "scene prewarm must not hang when DSContext is uninitialized")
	assert_not_null(fin_d["packed"])


func _pump_until(ctx: Object, cache: Object, tag: int) -> bool:
	var frames := 0
	while not PreloaderScript.is_prewarm_complete(tag):
		if ctx.is_batch_complete() and ctx.has_pending_results():
			ctx.collect_completed_results()
		if ctx.has_stream_pending():
			ctx.flush_stream_async()
		cache.poll_completed(tag, 0, 0)
		frames += 1
		if frames > MAX_PUMP_FRAMES:
			return false
		await get_tree().process_frame
	if ctx.is_batch_complete() and ctx.has_pending_results():
		ctx.collect_completed_results()
	cache.poll_completed(tag, 0, 0)
	return true


func _write_dstex(dstex_res: String, payload: PackedByteArray, as_image_texture: bool = false) -> void:
	var dstex := DSTex.new()
	assert_eq(dstex.write_to_file(dstex_res, payload, TEX_W, TEX_H, Image.FORMAT_RGBA8, 1, 1, false, as_image_texture), OK)


func _write_import(png_res: String, dstex_res: String) -> void:
	var img := Image.create(TEX_W, TEX_H, false, Image.FORMAT_RGBA8)
	assert_eq(img.save_png(ProjectSettings.globalize_path(png_res)), OK)
	var imp := FileAccess.open(png_res + ".import", FileAccess.WRITE)
	assert_not_null(imp)
	imp.store_string("[remap]\n\npath=\"" + dstex_res + "\"\n")
	imp.close()


func _write_scene(scene_path: String, tex_virtual: String) -> void:
	var content: String
	if tex_virtual.is_empty():
		content = "[gd_scene load_steps=2 format=3]\n\n[sub_resource type=\"StandardMaterial3D\" id=\"StandardMaterial3D_1\"]\nalbedo_color = Color(0.2, 0.6, 0.9, 1)\n\n[node name=\"Root\" type=\"Node3D\"]\n\n[node name=\"TestMesh\" type=\"MeshInstance3D\" parent=\".\"]\nmaterial_override = SubResource(\"StandardMaterial3D_1\")\n"
	else:
		content = "[gd_scene load_steps=3 format=3]\n\n[ext_resource type=\"Texture2D\" path=\"%s\" id=\"1_tex\"]\n\n[sub_resource type=\"StandardMaterial3D\" id=\"StandardMaterial3D_1\"]\nalbedo_texture = ExtResource(\"1_tex\")\n\n[node name=\"Root\" type=\"Node3D\"]\n\n[node name=\"TestMesh\" type=\"MeshInstance3D\" parent=\".\"]\nmaterial_override = SubResource(\"StandardMaterial3D_1\")\n" % tex_virtual
	var f := FileAccess.open(scene_path, FileAccess.WRITE)
	assert_not_null(f)
	f.store_string(content)
	f.close()
