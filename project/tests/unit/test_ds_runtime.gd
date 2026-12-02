extends GutTest

const PreloaderScript := preload("uid://h8ts55gju2q4")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const PROBE_DIR := "res://gut_tmp_ds_runtime/"
const TEX_W := 64
const TEX_H := 64
const MAX_FRAMES := 900
const UNKNOWN_TAG_OFFSET := 1000000
# Mirrors DSRuntime.StreamingProfile; kept as ints so a statically typed Node
# reference does not need dynamic enum lookup.
const PROFILE_SMOOTH: int = 0
const PROFILE_BALANCED: int = 1
const PROFILE_FAST: int = 2
const PROFILE_CUSTOM: int = 3

var _finished: Array[int] = []
var _runtime: Node = null
var _saved_profile: int = -1
var _saved_config: Dictionary = {}


func before_each() -> void:
	_finished.clear()
	Helpers.ensure_clean_dir(PROBE_DIR)
	_saved_profile = -1
	_saved_config = {}
	var rt: Node = _runtime_node()
	if rt != null and rt.has_method("get_streaming_profile") and rt.has_method("get_pacing_config"):
		_saved_profile = int(rt.call("get_streaming_profile"))
		var cfg: Dictionary = rt.call("get_pacing_config")
		_saved_config = cfg.duplicate(true)


func after_each() -> void:
	var rt: Node = _runtime_node()
	if rt != null and _saved_profile >= 0 and rt.has_method("set_pacing_config") and rt.has_method("apply_streaming_profile"):
		if not _saved_config.is_empty():
			rt.call("set_pacing_config", _saved_config)
		if _saved_profile != PROFILE_CUSTOM:
			rt.call("apply_streaming_profile", _saved_profile)
	if _runtime != null and _runtime.prewarm_finished.is_connected(_on_prewarm_finished):
		_runtime.prewarm_finished.disconnect(_on_prewarm_finished)
	if _runtime != null:
		_runtime.set_process(true)
	var root := get_tree().root
	var alias := root.get_node_or_null("DSBatchManager")
	if alias != null:
		alias.set_process(true)
	if Engine.has_singleton("DSTextureCache"):
		Engine.get_singleton("DSTextureCache").clear()
	if Engine.has_singleton("DSContext"):
		var ctx := Engine.get_singleton("DSContext")
		if ctx != null and ctx.is_initialized():
			ctx.shutdown_ds()
	Helpers.rm_dir_recursive(PROBE_DIR)


func _on_prewarm_finished(tag: int) -> void:
	_finished.append(tag)


func _runtime_node() -> Node:
	var root := get_tree().root
	var rt: Node = root.get_node_or_null("DSRuntime")
	if rt == null:
		rt = root.get_node_or_null("DSBatchManager")
	return rt


func test_prewarm_finished_withheld_until_builds_drain() -> void:
	for cls in ["DSContext", "DSTextureCache", "DSTex"]:
		assert_true(ClassDB.class_exists(cls), "ClassDB has " + cls)

	var ctx := Engine.get_singleton("DSContext")
	var cache := Engine.get_singleton("DSTextureCache")
	assert_not_null(ctx)
	assert_not_null(cache)
	assert_true(ctx.initialize_ds(), "DSContext initializes")

	await get_tree().process_frame
	await get_tree().process_frame

	var root := get_tree().root
	_runtime = root.get_node_or_null("DSRuntime")
	if _runtime == null:
		_runtime = root.get_node_or_null("DSBatchManager")
	assert_not_null(_runtime, "DSRuntime autoload present")

	_runtime.prewarm_finished.connect(_on_prewarm_finished)
	_runtime.set_process(false)
	var alias := root.get_node_or_null("DSBatchManager")
	if alias != null:
		alias.set_process(false)

	var png := _stage_pair("tick")
	var tag := PreloaderScript.prewarm_async(PackedStringArray([png]))
	assert_gt(tag, 0, "prewarm_async issues a tag")
	assert_true(bool(_runtime.is_tracking_prewarm(tag)))

	assert_true(await _pump_requests_only(ctx, tag), "request leg converges")
	assert_true(bool(ctx.is_prewarm_complete(tag)))
	assert_gt(int(cache.get_unbuilt_prewarm_count(tag)), 0, "unbuilt texture still pending")
	assert_false(bool(PreloaderScript.is_prewarm_complete(tag)))
	assert_true(_finished.is_empty())

	_runtime._poll_prewarm_progress(ctx)
	assert_true(_finished.is_empty(), "prewarm_finished withheld while unbuilt")

	assert_true(await _drain_builds(cache, tag), "build queue drains")
	assert_eq(int(cache.get_unbuilt_prewarm_count(tag)), 0)
	assert_true(bool(PreloaderScript.is_prewarm_complete(tag)))
	_runtime._poll_prewarm_progress(ctx)
	assert_eq(_finished, [tag])
	assert_false(bool(_runtime.is_tracking_prewarm(tag)))

	var control_tag := tag + UNKNOWN_TAG_OFFSET
	_runtime.track_prewarm(control_tag)
	assert_true(bool(_runtime.is_tracking_prewarm(control_tag)))
	_runtime._poll_prewarm_progress(ctx)
	assert_eq(_finished, [tag, control_tag])


func test_adaptive_gpu_backpressure_stride_state_machine() -> void:
	var root := get_tree().root
	var rt := root.get_node_or_null("DSRuntime")
	assert_not_null(rt, "DSRuntime autoload present")

	assert_eq(rt._effective_gpu_slice_label("warm", 8.0), "warm")
	assert_eq(rt._effective_gpu_slice_label("warm", 20.0), "mild")
	assert_eq(rt._effective_gpu_slice_label("warm", 40.0), "heavy")
	assert_eq(rt._effective_gpu_slice_label("mild", 8.0), "mild")
	assert_eq(rt._effective_gpu_slice_label("heavy", 8.0), "heavy")

	rt._gpu_pump_frames_since = 0
	assert_true(rt._should_pump_gpu_now("warm", 8.0), "warm pumps every frame")

	rt._gpu_pump_frames_since = 0
	var mild_pumps := 0
	for _i in range(rt.gpu_pump_stride_mild):
		if rt._should_pump_gpu_now("mild", 8.0):
			mild_pumps += 1
	assert_eq(mild_pumps, 1, "mild pumps once per gpu_pump_stride_mild")

	rt._gpu_pump_frames_since = 0
	var heavy_pumps := 0
	for _i in range(rt.gpu_pump_stride_heavy):
		if rt._should_pump_gpu_now("heavy", 8.0):
			heavy_pumps += 1
	assert_eq(heavy_pumps, 1, "heavy is paced, never stopped")


func test_cpu_pump_aimd_only_ramps_when_pumping() -> void:
	var root := get_tree().root
	var rt := root.get_node_or_null("DSRuntime")
	assert_not_null(rt, "DSRuntime autoload present")

	# An idle warm frame waiting on an in-flight Win32 batch must not undo backoff.
	rt._cpu_window_items = 4
	rt._cpu_window_bytes = 4 * 1024 * 1024
	rt._cpu_pump_cooldown_frames = 0
	rt._step_cpu_aimd("warm", 8.0, rt.GPU_FRAME_BUDGET_MILD_MS, rt.GPU_FRAME_BUDGET_HEAVY_MS, 8, false)
	assert_eq(rt._cpu_window_items, 4, "idle warm frame does not ramp items")
	assert_eq(rt._cpu_window_bytes, 4 * 1024 * 1024, "idle warm frame does not ramp bytes")

	# A warm frame that really pumps ramps up, then caps at the ceilings.
	for _i in range(100):
		rt._step_cpu_aimd("warm", 8.0, rt.GPU_FRAME_BUDGET_MILD_MS, rt.GPU_FRAME_BUDGET_HEAVY_MS, 8, true)
	assert_eq(rt._cpu_window_items, rt.cpu_bg_max_items, "items cap at cpu_bg_max_items")
	assert_eq(rt._cpu_window_bytes, rt.cpu_bg_max_bytes, "bytes cap at cpu_bg_max_bytes")

	# Overshoot cuts the window and arms a cooldown frame.
	rt._step_cpu_aimd("heavy", 40.0, rt.GPU_FRAME_BUDGET_MILD_MS, rt.GPU_FRAME_BUDGET_HEAVY_MS, 8, true)
	assert_eq(rt._cpu_window_items, rt.cpu_bg_max_items / 2, "heavy halves items")
	assert_eq(rt._cpu_window_bytes, rt.cpu_bg_max_bytes / 2, "heavy halves bytes")
	assert_eq(rt._cpu_pump_cooldown_frames, 1, "heavy arms one cooldown frame")
	rt._step_cpu_aimd("mild", 20.0, rt.GPU_FRAME_BUDGET_MILD_MS, rt.GPU_FRAME_BUDGET_HEAVY_MS, 8, false)
	assert_eq(rt._cpu_window_items, 12, "mild multiplies items by 0.75")
	assert_eq(rt._cpu_window_bytes, 12 * 1024 * 1024, "mild multiplies bytes by 0.75")

	# Both reset paths clear the init flag and cooldown.
	rt._cpu_window_init = true
	rt._cpu_pump_cooldown_frames = 3
	rt.reset_slice_stats()
	assert_false(rt._cpu_window_init, "reset_slice_stats clears window init")
	assert_eq(rt._cpu_pump_cooldown_frames, 0, "reset_slice_stats clears cooldown")
	rt._cpu_window_init = true
	rt._cpu_pump_cooldown_frames = 3
	var was_pacing: bool = bool(rt.is_background_pacing())
	rt.set_background_pacing(not was_pacing)
	rt.set_background_pacing(was_pacing)
	assert_false(rt._cpu_window_init, "set_background_pacing clears window init")
	assert_eq(rt._cpu_pump_cooldown_frames, 0, "set_background_pacing clears cooldown")


func test_streaming_profile_default_is_balanced() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	assert_eq(int(rt.call("get_streaming_profile")), PROFILE_BALANCED)
	var cfg: Dictionary = rt.call("get_pacing_config")
	assert_eq(cfg.size(), 10, "ten pacing keys exposed")
	assert_eq(int(cfg["gpu_loading_max_chunks_per_frame"]), int(rt.GPU_LOADING_PUMP_MAX_CHUNKS_PER_FRAME))
	assert_eq(int(cfg["gpu_loading_budget_usec"]), int(rt.GPU_LOADING_PUMP_BUDGET_USEC))
	assert_eq(int(cfg["gpu_bg_max_window_chunks"]), int(rt.GPU_BG_MAX_WINDOW_CHUNKS_DEFAULT))
	assert_eq(int(cfg["gpu_bg_budget_usec"]), int(rt.GPU_BG_PUMP_BUDGET_USEC_DEFAULT))
	assert_eq(int(cfg["gpu_bg_default_chunk_bytes"]), int(rt.GPU_BG_DEFAULT_CHUNK_BYTES_DEFAULT))
	assert_eq(int(cfg["gpu_pump_stride_mild"]), int(rt.GPU_PUMP_FRAME_STRIDE_MILD))
	assert_eq(int(cfg["gpu_pump_stride_heavy"]), int(rt.GPU_PUMP_FRAME_STRIDE_HEAVY))
	assert_eq(int(cfg["cpu_bg_max_items"]), int(rt.CPU_BG_WINDOW_MAX_ITEMS))
	assert_eq(int(cfg["cpu_bg_max_bytes"]), int(rt.CPU_BG_WINDOW_MAX_BYTES))
	assert_eq(int(cfg["cpu_bg_max_bytes_per_call"]), int(rt.CPU_BG_PUMP_MAX_BYTES_PER_CALL))


func test_apply_streaming_profile_sets_every_preset_key() -> void:
	var rt: Node = _runtime_node()
	if rt == null:
		return
	var expected: Dictionary = {
		PROFILE_SMOOTH: {
			"gpu_loading_max_chunks_per_frame": 8,
			"gpu_loading_budget_usec": 5000,
			"gpu_bg_max_window_chunks": 1,
			"gpu_bg_budget_usec": 1000,
			"gpu_bg_default_chunk_bytes": 1 * 1024 * 1024,
			"gpu_pump_stride_mild": 4,
			"gpu_pump_stride_heavy": 10,
			"cpu_bg_max_items": 16,
			"cpu_bg_max_bytes": 16 * 1024 * 1024,
			"cpu_bg_max_bytes_per_call": 16 * 1024 * 1024,
		},
		PROFILE_BALANCED: {
			"gpu_loading_max_chunks_per_frame": 8,
			"gpu_loading_budget_usec": 5000,
			"gpu_bg_max_window_chunks": 4,
			"gpu_bg_budget_usec": 2000,
			"gpu_bg_default_chunk_bytes": 2 * 1024 * 1024,
			"gpu_pump_stride_mild": 3,
			"gpu_pump_stride_heavy": 8,
			"cpu_bg_max_items": 32,
			"cpu_bg_max_bytes": 32 * 1024 * 1024,
			"cpu_bg_max_bytes_per_call": 16 * 1024 * 1024,
		},
		PROFILE_FAST: {
			"gpu_loading_max_chunks_per_frame": 8,
			"gpu_loading_budget_usec": 5000,
			"gpu_bg_max_window_chunks": 8,
			"gpu_bg_budget_usec": 4000,
			"gpu_bg_default_chunk_bytes": 4 * 1024 * 1024,
			"gpu_pump_stride_mild": 2,
			"gpu_pump_stride_heavy": 4,
			"cpu_bg_max_items": 64,
			"cpu_bg_max_bytes": 64 * 1024 * 1024,
			"cpu_bg_max_bytes_per_call": 16 * 1024 * 1024,
		},
	}
	for profile in [PROFILE_SMOOTH, PROFILE_BALANCED, PROFILE_FAST]:
		rt.call("apply_streaming_profile", profile)
		assert_eq(int(rt.call("get_streaming_profile")), profile)
		var cfg: Dictionary = rt.call("get_pacing_config")
		var preset: Dictionary = expected[profile]
		for key in preset:
			assert_eq(int(cfg[key]), int(preset[key]), "profile %d key %s" % [profile, key])
	rt.call("apply_streaming_profile", PROFILE_CUSTOM)
	assert_eq(int(rt.call("get_streaming_profile")), PROFILE_FAST, "CUSTOM marker is not a preset")


func test_set_pacing_config_clamps_and_switches_to_custom() -> void:
	var rt: Node = _runtime_node()
	if rt == null:
		return
	rt.call("apply_streaming_profile", PROFILE_BALANCED)
	rt.call("set_pacing_config", {
		"gpu_bg_budget_usec": 99999,
		"gpu_pump_stride_mild": -5,
		"bogus_key": 1,
	})
	var cfg: Dictionary = rt.call("get_pacing_config")
	assert_eq(int(cfg["gpu_bg_budget_usec"]), 10000, "budget clamps to upper bound")
	assert_eq(int(cfg["gpu_pump_stride_mild"]), 1, "stride clamps to lower bound")
	assert_false(cfg.has("bogus_key"), "unknown keys are ignored")
	assert_eq(int(rt.call("get_streaming_profile")), PROFILE_CUSTOM)


func test_profile_change_clamps_active_windows_immediately() -> void:
	var rt: Node = _runtime_node()
	if rt == null:
		return
	rt.call("apply_streaming_profile", PROFILE_FAST)
	rt._cpu_window_items = 128
	rt._cpu_window_bytes = 134217728
	rt._gpu_window_chunks = 16
	rt.call("apply_streaming_profile", PROFILE_SMOOTH)
	assert_eq(rt._cpu_window_items, 16, "items clamp to SMOOTH cap")
	assert_eq(rt._cpu_window_bytes, 16 * 1024 * 1024, "bytes clamp to SMOOTH cap")
	assert_eq(rt._gpu_window_chunks, 1, "GPU window clamps to SMOOTH cap")


func test_background_chunk_bytes_auto_applies_only_when_pacing() -> void:
	var rt: Node = _runtime_node()
	if rt == null:
		return
	rt.call("apply_streaming_profile", PROFILE_BALANCED)
	var was_pacing: bool = bool(rt.call("is_background_pacing"))
	rt.call("set_background_pacing", true)
	assert_eq(int(PreloaderScript._effective_gpu_chunk_bytes(0)), int(rt.gpu_bg_default_chunk_bytes))
	rt.call("set_background_pacing", false)
	assert_eq(int(PreloaderScript._effective_gpu_chunk_bytes(0)), 0, "loading-screen mode keeps native cap")
	assert_eq(int(PreloaderScript._effective_gpu_chunk_bytes(1234567)), 1234567, "explicit value wins")
	rt.call("set_background_pacing", was_pacing)


func test_profile_survives_pacing_toggle_and_slice_reset() -> void:
	var rt: Node = _runtime_node()
	if rt == null:
		return
	rt.call("apply_streaming_profile", PROFILE_SMOOTH)
	var before: Dictionary = rt.call("get_pacing_config")
	var was_pacing: bool = bool(rt.call("is_background_pacing"))
	rt.call("set_background_pacing", not was_pacing)
	rt.call("set_background_pacing", was_pacing)
	rt.call("reset_slice_stats")
	assert_eq(int(rt.call("get_streaming_profile")), PROFILE_SMOOTH)
	assert_eq(rt.call("get_pacing_config"), before)


func _pump_requests_only(ctx: Object, tag: int) -> bool:
	var frames := 0
	while not bool(ctx.is_prewarm_complete(tag)):
		if ctx.is_batch_complete() and ctx.has_pending_results():
			ctx.collect_completed_results()
		if ctx.has_stream_pending():
			ctx.flush_stream_async()
		frames += 1
		if frames > MAX_FRAMES:
			return false
		await get_tree().process_frame
	if ctx.is_batch_complete() and ctx.has_pending_results():
		ctx.collect_completed_results()
	return true


func _drain_builds(cache: Object, tag: int) -> bool:
	var frames := 0
	while int(cache.get_unbuilt_prewarm_count(tag)) > 0:
		cache.poll_completed(0, 32, 8000)
		frames += 1
		if frames > MAX_FRAMES:
			return false
		await get_tree().process_frame
	return true


func _stage_pair(key: String) -> String:
	var dstex_path := PROBE_DIR + key + ".dstex"
	var png_path := PROBE_DIR + key + ".png"
	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(128)
	var dstex := DSTex.new()
	assert_eq(dstex.write_to_file(dstex_path, payload, TEX_W, TEX_H, Image.FORMAT_RGBA8, 1, 1), OK)
	var img := Image.create(TEX_W, TEX_H, false, Image.FORMAT_RGBA8)
	assert_eq(img.save_png(ProjectSettings.globalize_path(png_path)), OK)
	var imp := FileAccess.open(png_path + ".import", FileAccess.WRITE)
	assert_not_null(imp)
	imp.store_string("[remap]\n\npath=\"" + dstex_path + "\"\n")
	imp.close()
	return png_path


func test_non_dsgd_lightmap_warning_records_ctexarray_once() -> void:
	var root := get_tree().root
	var runtime: Node = root.get_node_or_null("DSRuntime")
	if runtime == null:
		runtime = root.get_node_or_null("DSBatchManager")
	assert_not_null(runtime, "DSRuntime autoload present")
	if runtime == null:
		return

	var data := LightmapGIData.new()
	var ctexarray := CompressedTexture2DArray.new()
	var layers: Array[TextureLayered] = []
	layers.append(ctexarray)
	data.lightmap_textures = layers
	var lightmap := LightmapGI.new()
	lightmap.light_data = data
	add_child_autofree(lightmap)

	var key := str(data.get_path()) if not str(data.get_path()).is_empty() else str(lightmap.get_path())
	runtime.call("_on_node_added_warning_check", lightmap)
	var warned: Dictionary = runtime.get("_non_dsgd_lightmap_warned")
	assert_true(warned.has(key), "one-shot warning records the .ctexarray lightmap")

	# A second scan of the same node must not record it again.
	runtime.call("_on_node_added_warning_check", lightmap)
	warned = runtime.get("_non_dsgd_lightmap_warned")
	assert_eq(warned.size(), 1, "warning is one-shot per lightmap data")

