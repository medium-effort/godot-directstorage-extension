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

## Minimal stand-in for the DSContext stream coordinator: only the native
## state read by DSRuntime._publish_pressure_label() is needed here.
class FakeStreamContext extends RefCounted:
	var label: String = "warm"
	var ema_ms: float = 0.0
	func get_stream_pressure_label() -> String:
		return label
	func get_stream_slice_ema_ms() -> float:
		return ema_ms

var _finished: Array[int] = []
var _runtime: Node = null
var _saved_profile: int = -1
var _saved_config: Dictionary = {}
var _pressure_events: Array = []
var _saved_label: String = "warm"
var _saved_ema_ms: float = 0.0
var _saved_baseline_ms: float = 0.0
var _saved_ema_init: bool = false
var _saved_baseline_init: bool = false
var _saved_warm_slices: int = 0
var _saved_mild_slices: int = 0
var _saved_heavy_slices: int = 0
var _saved_profiler: Object = null
var _saved_profiler_probed: bool = false
var _saved_has_frame_window_stats: bool = false


func before_each() -> void:
	_finished.clear()
	_pressure_events.clear()
	Helpers.ensure_clean_dir(PROBE_DIR)
	_saved_profile = -1
	_saved_config = {}
	var rt: Node = _runtime_node()
	if rt != null and rt.has_method("get_streaming_profile") and rt.has_method("get_pacing_config"):
		_saved_profile = int(rt.call("get_streaming_profile"))
		var cfg: Dictionary = rt.call("get_pacing_config")
		_saved_config = cfg.duplicate(true)
	if rt != null:
		_saved_label = str(rt.get("_slice_label"))
		_saved_ema_ms = float(rt.get("_slice_ema_ms"))
		_saved_baseline_ms = float(rt.get("_baseline_ema_ms"))
		_saved_ema_init = bool(rt.get("_slice_ema_init"))
		_saved_baseline_init = bool(rt.get("_baseline_init"))
		_saved_warm_slices = int(rt.get("_warm_slices"))
		_saved_mild_slices = int(rt.get("_mild_slices"))
		_saved_heavy_slices = int(rt.get("_heavy_slices"))
		_saved_profiler = rt.get("_profiler")
		_saved_profiler_probed = bool(rt.get("_profiler_probed"))
		_saved_has_frame_window_stats = bool(rt.get("_has_frame_window_stats"))


func after_each() -> void:
	var rt: Node = _runtime_node()
	if rt != null and _saved_profile >= 0 and rt.has_method("set_pacing_config") and rt.has_method("apply_streaming_profile"):
		if not _saved_config.is_empty():
			rt.call("set_pacing_config", _saved_config)
		if _saved_profile != PROFILE_CUSTOM:
			rt.call("apply_streaming_profile", _saved_profile)
	if rt != null:
		rt.set("_slice_label", _saved_label)
		rt.set("_slice_ema_ms", _saved_ema_ms)
		rt.set("_baseline_ema_ms", _saved_baseline_ms)
		rt.set("_slice_ema_init", _saved_ema_init)
		rt.set("_baseline_init", _saved_baseline_init)
		rt.set("_warm_slices", _saved_warm_slices)
		rt.set("_mild_slices", _saved_mild_slices)
		rt.set("_heavy_slices", _saved_heavy_slices)
		rt.set("_profiler", _saved_profiler)
		rt.set("_profiler_probed", _saved_profiler_probed)
		rt.set("_has_frame_window_stats", _saved_has_frame_window_stats)
		if rt.has_signal("streaming_pressure_changed") and rt.streaming_pressure_changed.is_connected(_on_streaming_pressure):
			rt.streaming_pressure_changed.disconnect(_on_streaming_pressure)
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


func _on_streaming_pressure(label: String, ema_ms: float) -> void:
	_pressure_events.append([label, ema_ms])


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


func test_streaming_pressure_signal_emits_only_on_real_transitions() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var fake := FakeStreamContext.new()
	var was_processing: bool = rt.is_processing()
	rt.set_process(false)
	rt._slice_label = "warm"
	_pressure_events.clear()
	rt.streaming_pressure_changed.connect(_on_streaming_pressure)
	rt._publish_pressure_label(fake)
	fake.label = "mild"
	fake.ema_ms = 18.0
	rt._publish_pressure_label(fake)
	fake.ema_ms = 18.5
	rt._publish_pressure_label(fake)
	fake.label = "heavy"
	fake.ema_ms = 42.0
	rt._publish_pressure_label(fake)
	fake.ema_ms = 43.0
	rt._publish_pressure_label(fake)
	fake.label = "warm"
	fake.ema_ms = 8.0
	rt._publish_pressure_label(fake)
	assert_eq(_pressure_events.size(), 3, "one emission per real transition")
	if _pressure_events.size() == 3:
		assert_eq(_pressure_events[0], ["mild", 18.0])
		assert_eq(_pressure_events[1], ["heavy", 42.0])
		assert_eq(_pressure_events[2], ["warm", 8.0])
	rt.streaming_pressure_changed.disconnect(_on_streaming_pressure)
	rt.set_process(was_processing)


func test_streaming_active_includes_registered_scene_slicers() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var saved_tags: Dictionary = rt.get("_tracked_tags")
	var saved_prewarms: Dictionary = rt.get("_scene_prewarms")
	var saved_slicers: Array = rt.get("_active_slicers")
	rt.set("_tracked_tags", {})
	rt.set("_scene_prewarms", {})
	var empty_slicers: Array[Dictionary] = []
	rt.set("_active_slicers", empty_slicers)
	assert_false(bool(rt.call("_is_streaming_active")), "idle runtime is not streaming")
	rt.set("_tracked_tags", {1: true})
	assert_true(bool(rt.call("_is_streaming_active")), "tracked tag counts as streaming")
	rt.set("_tracked_tags", {})
	rt.set("_scene_prewarms", {1: true})
	assert_true(bool(rt.call("_is_streaming_active")), "scene prewarm counts as streaming")
	rt.set("_scene_prewarms", {})
	var active_slicers: Array[Dictionary] = [{"slicer": null, "budget_usec": 4000}]
	rt.set("_active_slicers", active_slicers)
	assert_true(bool(rt.call("_is_streaming_active")), "registered scene slicer counts as streaming")
	rt.set("_tracked_tags", saved_tags)
	rt.set("_scene_prewarms", saved_prewarms)
	rt.set("_active_slicers", saved_slicers)


func test_native_context_cache_rebuilds_after_reload() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	rt.call("_refresh_native_bindings")
	var ctx: Object = rt.call("_native_context_for_frame")
	assert_not_null(ctx, "native context cached")
	assert_true(bool(rt.get("_has_native_driver")), "native driver capability cached")
	rt.call("_on_extension_reloaded")
	assert_not_null(rt.call("_native_context_for_frame"), "cache rebuilds after reload")


func test_extension_reload_signals_invalidate_native_cache() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var mgr: Object = Engine.get_singleton("GDExtensionManager")
	assert_not_null(mgr, "GDExtensionManager singleton present")
	if mgr == null:
		return
	var callback := Callable(rt, "_on_extension_reloaded")
	if mgr.has_signal("extension_loaded"):
		assert_true(mgr.is_connected("extension_loaded", callback), "extension_loaded connected")
	if mgr.has_signal("extensions_reloaded"):
		assert_true(mgr.is_connected("extensions_reloaded", callback), "extensions_reloaded connected")
	# Simulate the notification without unloading the DLL that provides DSContext.
	rt.set("_has_native_driver", false)
	rt.set("_profiler_probed", true)
	if mgr.has_signal("extensions_reloaded"):
		mgr.emit_signal("extensions_reloaded")
		assert_eq(bool(rt.get("_has_native_driver")), true, "signal handler rebuilt capability flag")
		assert_eq(bool(rt.get("_profiler_probed")), false, "signal handler reset profiler probe")
	var ctx: Object = Engine.get_singleton("DSContext")
	if ctx != null and ctx.has_method("get_stream_pacing_config"):
		var key := "gpu_pump_stride_mild"
		var expected: int = int(rt.get(key))
		var native: Dictionary = ctx.get_stream_pacing_config()
		assert_eq(int(native.get(key, -1)), expected, "reload re-applied pacing config")


func test_direct_pacing_assignment_pushes_to_native_driver() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var ctx: Object = Engine.get_singleton("DSContext")
	if ctx == null or not ctx.has_method("get_stream_pacing_config"):
		return
	var key := "gpu_pump_stride_mild"
	var saved: int = int(rt.get(key))
	var target: int = 5 if saved != 5 else 7
	rt.set(key, target)
	var native: Dictionary = ctx.get_stream_pacing_config()
	assert_eq(int(native.get(key, -1)), target, "direct assignment reached native config")
	rt.set(key, 999)
	native = ctx.get_stream_pacing_config()
	assert_eq(int(rt.get(key)), 16, "direct assignment clamps to declared bound")
	assert_eq(int(native.get(key, -1)), 16, "clamped value reached native config")
	rt.set_pacing_config({key: saved})


func test_legacy_alias_forwards_to_optimized_runtime() -> void:
	var root := get_tree().root
	var rt: Node = root.get_node_or_null("DSRuntime")
	var alias: Node = root.get_node_or_null("DSBatchManager")
	assert_not_null(rt, "DSRuntime autoload present")
	assert_not_null(alias, "legacy DSBatchManager alias present")
	if rt == null or alias == null:
		return
	assert_eq(alias.get_slice_stats(), rt.get_slice_stats(), "alias forwards slice stats")
	var ctx: Object = Engine.get_singleton("DSContext")
	if ctx != null and ctx.has_method("is_stream_slice_debug"):
		alias.set_slice_debug(true)
		assert_eq(bool(ctx.call("is_stream_slice_debug")), true, "alias forwards slice debug enable")
		alias.set_slice_debug(false)


func test_slice_debug_reaches_native_driver() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var ctx: Object = Engine.get_singleton("DSContext")
	if ctx == null or not ctx.has_method("is_stream_slice_debug"):
		return
	rt.call("set_slice_debug", true)
	assert_eq(bool(ctx.call("is_stream_slice_debug")), true, "slice debug enabled in native driver")
	rt.call("set_slice_debug", false)
	assert_eq(bool(ctx.call("is_stream_slice_debug")), false, "slice debug disabled in native driver")


func test_get_streaming_health_contract() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var health: Dictionary = rt.call("get_streaming_health")
	assert_eq(health.size(), 10, "ten health keys exposed")
	for key in ["label", "ema_ms", "baseline_ms", "warm", "mild", "heavy", "background_pacing", "profile", "gpu_decompression_enabled", "frame_window"]:
		assert_true(health.has(key), "health has " + key)
	assert_true(health["label"] in ["warm", "mild", "heavy"], "valid pressure label")
	assert_true(health["ema_ms"] is float)
	assert_true(health["baseline_ms"] is float)
	assert_true(health["warm"] is int)
	assert_true(health["mild"] is int)
	assert_true(health["heavy"] is int)
	assert_true(health["background_pacing"] is bool)
	assert_true(health["profile"] is int)
	assert_true(health["gpu_decompression_enabled"] is bool)
	assert_true(health["frame_window"] is Dictionary)
	_pressure_events.clear()
	rt.streaming_pressure_changed.connect(_on_streaming_pressure)
	rt.call("get_streaming_health")
	assert_true(_pressure_events.is_empty(), "pull snapshot never emits pressure")
	rt.streaming_pressure_changed.disconnect(_on_streaming_pressure)


func test_streaming_health_reflects_internal_state() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	rt.set("_slice_ema_ms", 23.5)
	rt.set("_baseline_ema_ms", 8.25)
	rt.set("_warm_slices", 2)
	rt.set("_mild_slices", 3)
	rt.set("_heavy_slices", 4)
	rt.call("apply_streaming_profile", PROFILE_SMOOTH)
	var was_pacing: bool = bool(rt.call("is_background_pacing"))
	rt.call("set_background_pacing", true)
	var health: Dictionary = rt.call("get_streaming_health")
	rt.call("set_background_pacing", was_pacing)
	assert_eq(health["ema_ms"], 23.5)
	assert_eq(health["baseline_ms"], 8.25)
	assert_eq(health["warm"], 2)
	assert_eq(health["mild"], 3)
	assert_eq(health["heavy"], 4)
	assert_eq(int(health["profile"]), PROFILE_SMOOTH)
	assert_true(bool(health["background_pacing"]))
	var ctx = Engine.get_singleton("DSContext")
	if ctx != null and ctx.has_method("is_initialized") and ctx.is_initialized():
		assert_eq(bool(health["gpu_decompression_enabled"]), bool(ctx.is_gpu_decompression_enabled()))


func test_streaming_health_frame_window_is_empty_without_api() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	rt.set("_profiler_probed", true)
	rt.set("_profiler", null)
	rt.set("_has_frame_window_stats", false)
	var health: Dictionary = rt.call("get_streaming_health")
	assert_eq(health["frame_window"], {})


func test_profile_and_slice_reset_do_not_emit_pressure() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	_pressure_events.clear()
	rt.streaming_pressure_changed.connect(_on_streaming_pressure)
	rt.call("apply_streaming_profile", PROFILE_FAST)
	rt.call("set_pacing_config", {"gpu_bg_budget_usec": 1000})
	rt.call("reset_slice_stats")
	assert_true(_pressure_events.is_empty(), "profile/pacing/reset never emit pressure")
	rt.streaming_pressure_changed.disconnect(_on_streaming_pressure)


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


## #0398: the duplicate guard must compare node identity, not the node name. A
## copy carrying the name "DSRuntime" used to pass as primary and run a second
## coordinator (own per-frame pump, own listeners, own boot report).
func test_duplicate_named_dsruntime_is_not_primary() -> void:
	var duplicate: Node = Node.new()
	duplicate.name = "DSRuntime"
	duplicate.set_script(load("res://addons/directstorage_accelerator/scripts/ds_runtime.gd"))
	add_child_autofree(duplicate)
	await get_tree().process_frame
	assert_true(bool(duplicate.get("_secondary_instance")), "a second DSRuntime-named node must classify itself as secondary")
	assert_false(duplicate.is_processing(), "a secondary instance must not pump the stream queue")


