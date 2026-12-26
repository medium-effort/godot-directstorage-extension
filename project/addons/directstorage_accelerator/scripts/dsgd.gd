# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MIT
#
# Licensed under the MIT License. See LICENSE-MIT in the repository/addon root.

class_name DSGD
extends RefCounted

## High-level drop-in facade for DirectStorage-accelerated loading and
## frame-budgeted scene mounting.
##
## Every drop-in method preserves Godot's leading arguments, defaults, and
## return types, and automatically falls back to standard Godot APIs when an
## asset, mode, or scene is unsupported or too small to benefit from slicing.

const PRELOADER_SCRIPT := preload("res://addons/directstorage_accelerator/scripts/ds_preloader.gd")
const LOAD_TASK_SCRIPT := preload("res://addons/directstorage_accelerator/scripts/ds_load_task.gd")
const PREWARM_TASK_SCRIPT := preload("res://addons/directstorage_accelerator/scripts/ds_prewarm_task.gd")

## Minimum node count before time-sliced instantiation or attachment engages.
const SLICE_NODE_THRESHOLD: int = 32

## Maximum instanced-sub-scene nesting depth walked by
## [method _count_state_nodes_bounded]; mirrors [code]kMaxSceneNestingDepth[/code]
## in [DSSceneSlicer] so the gate and the slicer agree on where descending stops.
const SLICE_NESTING_DEPTH_LIMIT: int = 32

## Active scene prewarms keyed by resource path:
## path -> { "scene_tag": int, "runtime": Node }
static var _active_scene_loads: Dictionary = {}

## Active single-texture prewarms keyed by resource path:
## path -> { "tex_tag": int, "runtime": Node, "type_hint": String, "cancelled": bool, "tasks": Array }
static var _active_texture_loads: Dictionary = {}

## Session preference controlling whether high-level loads and prewarms use
## GPU VRAM (true, default) or System RAM / [ImageTexture] destinations (false).
## UMA and low-VRAM projects can set this once for the whole session;
## [method prewarm] still accepts an explicit per-batch override.
static var _debug_prefer_gpu: bool = true


## Sets the session destination preference for high-level loads and prewarms:
## GPU VRAM ([code]true[/code], default) or CPU/RAM [ImageTexture]
## ([code]false[/code]).
##
## This is a runtime, session-scoped preference. It is active in both debug and
## release builds so exported benchmark runs can toggle the destination without
## changing drop-in call sites.
static func set_prefer_gpu(prefer_gpu: bool) -> void:
	_debug_prefer_gpu = prefer_gpu
	var ctx: Object = Engine.get_singleton("DSContext") if Engine.has_singleton("DSContext") else null
	if ctx != null and ctx.has_method("set_prefer_gpu"):
		ctx.call("set_prefer_gpu", prefer_gpu)


## Returns the current session destination preference.
static func get_prefer_gpu() -> bool:
	var ctx: Object = Engine.get_singleton("DSContext") if Engine.has_singleton("DSContext") else null
	if ctx != null and ctx.has_method("get_prefer_gpu"):
		return bool(ctx.call("get_prefer_gpu"))
	return _debug_prefer_gpu


## Alias for [method set_prefer_gpu], kept so existing benchmark scripts and
## gates that still use the debug naming keep working.
static func set_debug_prefer_gpu(prefer_gpu: bool) -> void:
	set_prefer_gpu(prefer_gpu)


## Alias for [method get_prefer_gpu].
static func get_debug_prefer_gpu() -> bool:
	return get_prefer_gpu()


## Returns [code]true[/code] when the native [DSTextureCache] binding exposes
## [method DSTextureCache.prewarm_gpu_async] with the [code]prefer_gpu[/code]
## parameter (at least 4 arguments).
static func supports_prefer_gpu() -> bool:
	if not ClassDB.class_exists("DSTextureCache"):
		return false
	if not ClassDB.class_has_method("DSTextureCache", &"prewarm_gpu_async"):
		return false
	for method_info: Dictionary in ClassDB.class_get_method_list("DSTextureCache"):
		if method_info.get("name", "") == "prewarm_gpu_async":
			var args: Array = method_info.get("args", [])
			return args.size() >= 4
	return false


class _ScenePrewarmBridge extends RefCounted:
	var task: RefCounted = null
	var runtime: Node = null
	var scene_tag: int = 0
	var path: String = ""
	var active_loads: Dictionary = {}
	var _self_ref: RefCounted = null
	var _timeout_ms: int = 0
	var _last_alive_msec: int = 0
	var _last_fingerprint: Dictionary = {}
	var _tree: SceneTree = null

	func start_listening(p_task: RefCounted, p_runtime: Node, p_tag: int, p_path: String, p_active_loads: Dictionary, p_timeout_ms: int = 0) -> void:
		task = p_task
		runtime = p_runtime
		scene_tag = p_tag
		path = p_path
		active_loads = p_active_loads
		_timeout_ms = maxi(0, p_timeout_ms)
		_self_ref = self
		runtime.connect("scene_prewarm_progress", _on_progress)
		runtime.connect("scene_prewarm_finished", _on_finished)
		task._set_cancel_callback(_on_cancel)
		if _timeout_ms > 0:
			var loop: MainLoop = Engine.get_main_loop()
			if loop is SceneTree:
				_tree = loop as SceneTree
				_last_alive_msec = Time.get_ticks_msec()
				_last_fingerprint = _liveness_fingerprint()
				_tree.process_frame.connect(_on_process_frame)

	func _cleanup() -> void:
		if _tree != null and _tree.process_frame.is_connected(_on_process_frame):
			_tree.process_frame.disconnect(_on_process_frame)
		_tree = null
		if runtime != null and is_instance_valid(runtime):
			if runtime.is_connected("scene_prewarm_progress", _on_progress):
				runtime.disconnect("scene_prewarm_progress", _on_progress)
			if runtime.is_connected("scene_prewarm_finished", _on_finished):
				runtime.disconnect("scene_prewarm_finished", _on_finished)
		_self_ref = null

	func _liveness_fingerprint() -> Dictionary:
		var runtime_stage := ""
		var runtime_progress := 0.0
		var runtime_tex_tag := 0
		if runtime != null and is_instance_valid(runtime):
			var st: Dictionary = runtime.call("get_scene_prewarm_state", scene_tag)
			runtime_stage = String(st.get("stage", ""))
			runtime_progress = float(st.get("progress", 0.0))
			runtime_tex_tag = int(st.get("tex_tag", 0))
		var tex_progress: Vector2i = Vector2i.ZERO
		var pending := 0
		var unbuilt := 0
		if runtime_tex_tag > 0:
			tex_progress = PRELOADER_SCRIPT.get_prewarm_progress(runtime_tex_tag)
			var tex_state: Dictionary = PRELOADER_SCRIPT.get_prewarm_state(runtime_tex_tag)
			pending = int(tex_state.get("pending", 0))
			unbuilt = int(tex_state.get("unbuilt", 0))
		return {
			"stage": runtime_stage,
			"progress": runtime_progress,
			"tex_tag": runtime_tex_tag,
			"tex_done": tex_progress.x,
			"tex_total": tex_progress.y,
			"pending": pending,
			"unbuilt": unbuilt,
		}

	func _cancel_underlying() -> void:
		if runtime != null and is_instance_valid(runtime):
			runtime.call("cancel_scene_prewarm", scene_tag)
		active_loads.erase(path)

	func _on_process_frame() -> void:
		if task == null or task.is_done():
			return
		var now: int = Time.get_ticks_msec()
		var fingerprint: Dictionary = _liveness_fingerprint()
		if fingerprint != _last_fingerprint:
			_last_fingerprint = fingerprint
			_last_alive_msec = now
			return
		if now - _last_alive_msec < _timeout_ms:
			return
		var stage_name: String = String(task.get_stage())
		push_warning("DSGD.request_load: timed out after %d ms without progress for scene '%s' (stage=%s); cancelling the request." % [_timeout_ms, path, stage_name])
		_cancel_underlying()
		_cleanup()
		if task != null:
			task._complete(null, LOAD_TASK_SCRIPT.Failure.TIMEOUT, "timed out after %d ms without progress for scene '%s' (stage=%s)" % [_timeout_ms, path, stage_name])

	func _on_progress(tag: int, stage: String, ratio: float) -> void:
		if tag != scene_tag or task == null:
			return
		task._set_progress(stage, ratio)

	func _on_finished(tag: int, _finished_path: String, packed: PackedScene) -> void:
		if tag != scene_tag or task == null:
			return
		if runtime != null and is_instance_valid(runtime):
			runtime.call("take_scene_prewarm_result", scene_tag)
		active_loads.erase(path)
		_cleanup()
		if packed != null:
			task._complete(packed)
		else:
			var failure: int = LOAD_TASK_SCRIPT.Failure.NOT_FOUND if not ResourceLoader.exists(path) else LOAD_TASK_SCRIPT.Failure.LOAD_FAILED
			task._complete(null, failure, "scene prewarm produced no PackedScene for '%s'" % path)

	func _on_cancel() -> void:
		_cancel_underlying()
		_cleanup()
		if task != null:
			task._complete(null)


static func _is_scene_path(path: String) -> bool:
	var ext: String = path.get_extension().to_lower()
	return ext == "tscn" or ext == "scn"


static func _is_texture_path(path: String) -> bool:
	return PRELOADER_SCRIPT.PREWARMABLE_EXTENSIONS.has(path.get_extension().to_lower())


class _TexturePrewarmBridge extends RefCounted:
	var task: RefCounted = null
	var runtime: Node = null
	var tex_tag: int = 0
	var path: String = ""
	var type_hint: String = ""
	var active_loads: Dictionary = {}
	var _self_ref: RefCounted = null
	var _timeout_ms: int = 0
	var _last_alive_msec: int = 0
	var _last_fingerprint: Dictionary = {}
	var _tree: SceneTree = null

	func start_listening(p_task: RefCounted, p_runtime: Node, p_tag: int, p_path: String, p_type_hint: String, p_active_loads: Dictionary, p_timeout_ms: int = 0) -> void:
		task = p_task
		runtime = p_runtime
		tex_tag = p_tag
		path = p_path
		type_hint = p_type_hint
		active_loads = p_active_loads
		_timeout_ms = maxi(0, p_timeout_ms)
		_self_ref = self
		runtime.connect("prewarm_progress", _on_progress)
		runtime.connect("prewarm_finished", _on_finished)
		task._set_cancel_callback(_on_cancel)
		if _timeout_ms > 0:
			var loop: MainLoop = Engine.get_main_loop()
			if loop is SceneTree:
				_tree = loop as SceneTree
				_last_alive_msec = Time.get_ticks_msec()
				_last_fingerprint = _liveness_fingerprint()
				_tree.process_frame.connect(_on_process_frame)

	func _cleanup() -> void:
		if _tree != null and _tree.process_frame.is_connected(_on_process_frame):
			_tree.process_frame.disconnect(_on_process_frame)
		_tree = null
		if runtime != null and is_instance_valid(runtime):
			if runtime.is_connected("prewarm_progress", _on_progress):
				runtime.disconnect("prewarm_progress", _on_progress)
			if runtime.is_connected("prewarm_finished", _on_finished):
				runtime.disconnect("prewarm_finished", _on_finished)
			runtime.call("untrack_prewarm", tex_tag)
		_self_ref = null

	func _liveness_fingerprint() -> Dictionary:
		var progress: Vector2i = PRELOADER_SCRIPT.get_prewarm_progress(tex_tag)
		var pending := 0
		var unbuilt := 0
		var st: Dictionary = PRELOADER_SCRIPT.get_prewarm_state(tex_tag)
		pending = int(st.get("pending", 0))
		unbuilt = int(st.get("unbuilt", 0))
		return {
			"done": progress.x,
			"total": progress.y,
			"pending": pending,
			"unbuilt": unbuilt,
			"stage": String(task.get_stage()) if task != null else "",
		}

	func _cancel_underlying() -> void:
		PRELOADER_SCRIPT.cancel_prewarm(tex_tag)
		active_loads.erase(path)

	func _on_process_frame() -> void:
		if task == null or task.is_done():
			return
		var now: int = Time.get_ticks_msec()
		var fingerprint: Dictionary = _liveness_fingerprint()
		if fingerprint != _last_fingerprint:
			_last_fingerprint = fingerprint
			_last_alive_msec = now
			return
		if now - _last_alive_msec < _timeout_ms:
			return
		var stage_name: String = String(task.get_stage())
		push_warning("DSGD.request_load: timed out after %d ms without progress for texture '%s' (stage=%s); cancelling the request." % [_timeout_ms, path, stage_name])
		_cancel_underlying()
		_cleanup()
		if task != null:
			task._complete(null, LOAD_TASK_SCRIPT.Failure.TIMEOUT, "timed out after %d ms without progress for texture '%s' (stage=%s)" % [_timeout_ms, path, stage_name])

	func _on_progress(tag: int, done: int, total: int) -> void:
		if tag != tex_tag or task == null:
			return
		var ratio: float = clampf(float(done) / float(maxi(1, total)), 0.0, 1.0)
		task._set_progress("textures", ratio)

	func _on_finished(tag: int) -> void:
		if tag != tex_tag or task == null:
			return
		active_loads.erase(path)
		_cleanup()
		var res: Resource = ResourceLoader.load(path, type_hint, ResourceLoader.CACHE_MODE_REUSE)
		if res != null:
			task._complete(res)
		else:
			var failure: int = LOAD_TASK_SCRIPT.Failure.NOT_FOUND if not ResourceLoader.exists(path) else LOAD_TASK_SCRIPT.Failure.LOAD_FAILED
			task._complete(null, failure, "ResourceLoader.load returned null after prewarm for '%s'" % path)

	func _on_cancel() -> void:
		_cancel_underlying()
		_cleanup()
		if task != null:
			task._complete(null)


class _PrewarmBridge extends RefCounted:
	var task: RefCounted = null
	var runtime: Node = null
	var tag: int = 0
	var _self_ref: RefCounted = null

	func start_listening(p_task: RefCounted, p_runtime: Node, p_tag: int) -> void:
		task = p_task
		runtime = p_runtime
		tag = p_tag
		_self_ref = self
		runtime.connect("prewarm_progress", _on_progress)
		runtime.connect("prewarm_finished", _on_finished)
		task._set_cancel_callback(_on_cancel)

	func _cleanup() -> void:
		if runtime != null and is_instance_valid(runtime):
			if runtime.is_connected("prewarm_progress", _on_progress):
				runtime.disconnect("prewarm_progress", _on_progress)
			if runtime.is_connected("prewarm_finished", _on_finished):
				runtime.disconnect("prewarm_finished", _on_finished)
			runtime.call("untrack_prewarm", tag)
		_self_ref = null

	func _on_progress(t: int, done: int, total: int) -> void:
		if t != tag or task == null:
			return
		task._set_progress(Vector2i(done, total))

	func _on_finished(t: int) -> void:
		if t != tag or task == null:
			return
		# A finished tag may already be erased, in which case the query reports
		# (0, 0). Keep the last progress the runtime emitted instead of
		# clobbering real counts with zeros.
		var final_progress: Vector2i = PRELOADER_SCRIPT.get_prewarm_progress(tag)
		if final_progress.y > 0 and final_progress != task.get_progress():
			task._set_progress(final_progress)
		_cleanup()
		if task != null:
			task._complete()

	func _on_cancel() -> void:
		PRELOADER_SCRIPT.cancel_prewarm(tag)
		_cleanup()
		if task != null:
			task._complete()


static func _count_nodes_bounded(node: Node, limit: int) -> int:
	if node == null or limit <= 0:
		return 0
	var stack: Array[Node] = [node]
	var count: int = 0
	while not stack.is_empty():
		var cur: Node = stack.pop_back()
		count += 1
		if count >= limit:
			return count
		var child_count: int = cur.get_child_count()
		for i in child_count:
			stack.append(cur.get_child(i))
	return count


## Counts the nodes a [PackedScene] actually instantiates, following instanced
## sub-scenes down the [code]node_instance[/code] chain the same way
## [DSSceneSlicer] does.
##
## [method SceneState.get_node_count] reports each instanced sub-scene as a
## single node, so a thin root whose content lives in heavy instanced sub-scenes
## looks small to the slice threshold even though instantiating it is the
## expensive part. Bounded by [param limit] (plus at most one nesting level) and
## by [constant SLICE_NESTING_DEPTH_LIMIT], so a pathological scene cannot stall
## the caller.
static func _count_state_nodes_bounded(state: SceneState, limit: int, depth: int = 0) -> int:
	if state == null or limit <= 0:
		return 0
	var total: int = state.get_node_count()
	if depth + 1 >= SLICE_NESTING_DEPTH_LIMIT:
		return total
	for i in range(state.get_node_count()):
		if total >= limit:
			break
		if state.is_node_instance_placeholder(i):
			continue
		var sub_packed: PackedScene = state.get_node_instance(i)
		if sub_packed == null:
			continue
		var sub_state: SceneState = sub_packed.get_state()
		if sub_state == null or sub_state.get_node_count() <= 0:
			continue
		total += _count_state_nodes_bounded(sub_state, limit - total, depth + 1)
	return total


static func _get_runtime() -> Node:
	return PRELOADER_SCRIPT._get_stream_pump()


static func _get_scene_tree() -> SceneTree:
	var loop: MainLoop = Engine.get_main_loop()
	if loop is SceneTree:
		return loop as SceneTree
	return null


static func _create_slicer() -> Object:
	if not ClassDB.class_exists(&"DSSceneSlicer"):
		return null
	return ClassDB.instantiate(&"DSSceneSlicer")


static func _create_pso_warmer() -> Object:
	if not ClassDB.class_exists(&"DSPsoWarmer"):
		return null
	return ClassDB.instantiate(&"DSPsoWarmer")


static func _classify_missing(path: String) -> int:
	if not ResourceLoader.exists(path):
		return LOAD_TASK_SCRIPT.Failure.NOT_FOUND
	return LOAD_TASK_SCRIPT.Failure.LOAD_FAILED


static func _poll_vanilla_threaded_load(task: RefCounted, path: String, tree: SceneTree, timeout_ms: int = 0) -> void:
	var prog: Array = [0.0]
	var last_alive_msec: int = Time.get_ticks_msec()
	var last_progress: float = -1.0
	while not task.is_done():
		var status: ResourceLoader.ThreadLoadStatus = ResourceLoader.load_threaded_get_status(path, prog)
		if task.is_cancelled():
			if status == ResourceLoader.THREAD_LOAD_IN_PROGRESS:
				await tree.process_frame
				continue
			if status == ResourceLoader.THREAD_LOAD_LOADED:
				var discarded: Resource = ResourceLoader.load_threaded_get(path)
				discarded = null
			task._complete(null)
			return
		if status == ResourceLoader.THREAD_LOAD_IN_PROGRESS:
			var p: float = float(prog[0]) if not prog.is_empty() else 0.0
			task._set_progress("loading", p)
			if timeout_ms > 0:
				var now: int = Time.get_ticks_msec()
				if p > last_progress + 0.0001:
					last_progress = p
					last_alive_msec = now
				elif now - last_alive_msec >= timeout_ms:
					var stage_name: String = String(task.get_stage())
					push_warning("DSGD.request_load: timed out after %d ms without progress for '%s' (stage=%s)." % [timeout_ms, path, stage_name])
					task._complete(null, LOAD_TASK_SCRIPT.Failure.TIMEOUT, "timed out after %d ms without progress for '%s' (stage=%s)" % [timeout_ms, path, stage_name])
					return
			await tree.process_frame
		elif status == ResourceLoader.THREAD_LOAD_LOADED:
			var res: Resource = ResourceLoader.load_threaded_get(path)
			if res != null:
				task._complete(res)
			else:
				task._complete(null, _classify_missing(path), "load_threaded_get returned null for '%s'" % path)
			return
		else:
			var failure: int = LOAD_TASK_SCRIPT.Failure.NOT_FOUND if status == ResourceLoader.THREAD_LOAD_INVALID_RESOURCE else _classify_missing(path)
			task._complete(null, failure, "threaded load finished with status %d for '%s'" % [int(status), path])
			return


# Disabled: standard load() / ResourceLoader.load() already routes through
# DSResourceFormatLoader (DirectStorage GPU DMA + DSTextureCache) under
# CACHE_MODE_REUSE, so a pass-through adds no optimization and could mislead
# callers into thinking regular load() bypasses DirectStorage. Re-enable only
# if synchronous batched texture prewarming for .tscn/.scn paths is added.
#
# static func load(
# 	path: String,
# 	type_hint: String = "",
# 	cache_mode: ResourceLoader.CacheMode = ResourceLoader.CACHE_MODE_REUSE
# ) -> Resource:
# 	return ResourceLoader.load(path, type_hint, cache_mode)


## Drop-in replacement for [method ResourceLoader.load_threaded_request].
## Routes scene paths through [DSRuntime] texture prewarm + single-threaded
## [code]CACHE_MODE_REUSE[/code] scene load when available, falling back to
## [method ResourceLoader.load_threaded_request] for non-scenes or other modes.
static func load_threaded_request(
	path: String,
	type_hint: String = "",
	use_sub_threads: bool = false,
	cache_mode: ResourceLoader.CacheMode = ResourceLoader.CACHE_MODE_REUSE
) -> Error:
	if path.is_empty():
		return ERR_INVALID_PARAMETER
	var runtime: Node = _get_runtime()
	if _is_scene_path(path) and cache_mode == ResourceLoader.CACHE_MODE_REUSE and runtime != null:
		if _active_scene_loads.has(path):
			return OK
		var scene_tag: int = int(runtime.call("start_scene_prewarm", path, PackedStringArray(), 16, get_prefer_gpu()))
		if scene_tag > 0:
			_active_scene_loads[path] = {
				"scene_tag": scene_tag,
				"runtime": runtime,
			}
			return OK
	if _is_texture_path(path) and cache_mode == ResourceLoader.CACHE_MODE_REUSE and runtime != null and PRELOADER_SCRIPT.is_stream_prewarm_available():
		if _active_texture_loads.has(path):
			return OK
		var tex_arr := PackedStringArray([path])
		var tex_tag: int = PRELOADER_SCRIPT.prewarm_gpu_async(tex_arr, 16, get_prefer_gpu()) if PRELOADER_SCRIPT.is_gpu_prewarm_available() else PRELOADER_SCRIPT.prewarm_async(tex_arr)
		if tex_tag > 0:
			runtime.call("track_prewarm", tex_tag)
			_active_texture_loads[path] = {
				"tex_tag": tex_tag,
				"runtime": runtime,
				"type_hint": type_hint,
				"cancelled": false,
				"tasks": [],
			}
			return OK
	return ResourceLoader.load_threaded_request(path, type_hint, use_sub_threads, cache_mode)


## Drop-in replacement for [method ResourceLoader.load_threaded_get_status].
static func load_threaded_get_status(path: String, progress: Array = []) -> ResourceLoader.ThreadLoadStatus:
	if _active_scene_loads.has(path):
		var entry: Dictionary = _active_scene_loads[path]
		var runtime: Node = entry.get("runtime", null)
		var scene_tag: int = int(entry.get("scene_tag", 0))
		if runtime != null and is_instance_valid(runtime) and scene_tag > 0:
			var st: Dictionary = runtime.call("get_scene_prewarm_state", scene_tag)
			if progress != null:
				if progress.is_empty():
					progress.append(float(st.get("progress", 0.0)))
				else:
					progress[0] = float(st.get("progress", 0.0))
			if bool(st.get("active", false)):
				return ResourceLoader.THREAD_LOAD_IN_PROGRESS
			if bool(st.get("cancelled", false)):
				return ResourceLoader.THREAD_LOAD_FAILED
			return ResourceLoader.THREAD_LOAD_LOADED if float(st.get("progress", 0.0)) >= 1.0 else ResourceLoader.THREAD_LOAD_FAILED
		_active_scene_loads.erase(path)
	if _active_texture_loads.has(path):
		var t_entry: Dictionary = _active_texture_loads[path]
		var tex_tag: int = int(t_entry.get("tex_tag", 0))
		if bool(t_entry.get("cancelled", false)):
			return ResourceLoader.THREAD_LOAD_FAILED
		var tp: Vector2i = PRELOADER_SCRIPT.get_prewarm_progress(tex_tag)
		var ratio: float = clampf(float(tp.x) / float(maxi(1, tp.y)), 0.0, 1.0)
		if progress != null:
			if progress.is_empty():
				progress.append(ratio)
			else:
				progress[0] = ratio
		return ResourceLoader.THREAD_LOAD_LOADED if PRELOADER_SCRIPT.is_prewarm_complete(tex_tag) else ResourceLoader.THREAD_LOAD_IN_PROGRESS
	return ResourceLoader.load_threaded_get_status(path, progress)


## Drop-in replacement for [method ResourceLoader.load_threaded_get].
static func load_threaded_get(path: String) -> Resource:
	if _active_scene_loads.has(path):
		var entry: Dictionary = _active_scene_loads[path]
		_active_scene_loads.erase(path)
		var runtime: Node = entry.get("runtime", null)
		var scene_tag: int = int(entry.get("scene_tag", 0))
		if runtime != null and is_instance_valid(runtime) and scene_tag > 0:
			var packed: PackedScene = runtime.call("take_scene_prewarm_result", scene_tag) as PackedScene
			if packed != null:
				return packed
	if _active_texture_loads.has(path):
		var t_entry: Dictionary = _active_texture_loads[path]
		_active_texture_loads.erase(path)
		var t_runtime: Node = t_entry.get("runtime", null)
		var tex_tag: int = int(t_entry.get("tex_tag", 0))
		var t_hint: String = String(t_entry.get("type_hint", ""))
		if t_runtime != null and is_instance_valid(t_runtime) and tex_tag > 0:
			t_runtime.call("untrack_prewarm", tex_tag)
		return ResourceLoader.load(path, t_hint, ResourceLoader.CACHE_MODE_REUSE)
	return ResourceLoader.load_threaded_get(path)


## Cancels an in-flight load started by [method load_threaded_request] or
## [method request_load], draining any [ResourceLoader] state safely.
static func cancel_load(path: String) -> void:
	if _active_scene_loads.has(path):
		var entry: Dictionary = _active_scene_loads[path]
		_active_scene_loads.erase(path)
		var runtime: Node = entry.get("runtime", null)
		var scene_tag: int = int(entry.get("scene_tag", 0))
		if runtime != null and is_instance_valid(runtime) and scene_tag > 0:
			runtime.call("cancel_scene_prewarm", scene_tag)
	if _active_texture_loads.has(path):
		var t_entry: Dictionary = _active_texture_loads[path]
		t_entry["cancelled"] = true
		_active_texture_loads.erase(path)
		var t_runtime: Node = t_entry.get("runtime", null)
		var tex_tag: int = int(t_entry.get("tex_tag", 0))
		var pending_tasks: Array = t_entry.get("tasks", [])
		for pending_task in pending_tasks:
			if pending_task != null:
				pending_task.call("cancel")
		if tex_tag > 0:
			PRELOADER_SCRIPT.cancel_prewarm(tex_tag)
		if t_runtime != null and is_instance_valid(t_runtime) and tex_tag > 0:
			t_runtime.call("untrack_prewarm", tex_tag)


## Starts an asynchronous load and returns a [DSLoadTask] handle with
## [signal DSLoadTask.progress], [signal DSLoadTask.finished],
## [signal DSLoadTask.failed], and [method DSLoadTask.cancel].
##
## [param timeout_ms] is opt-in and defaults to [code]0[/code] (disabled). When
## greater than zero, a load that makes no observable liveness progress for that
## many milliseconds is cancelled (or abandoned for the vanilla threaded path)
## and finishes with [code]null[/code] plus a non-empty [method DSLoadTask.get_error].
static func request_load(
	path: String,
	type_hint: String = "",
	cache_mode: ResourceLoader.CacheMode = ResourceLoader.CACHE_MODE_REUSE,
	timeout_ms: int = 0
) -> LOAD_TASK_SCRIPT:
	var task: LOAD_TASK_SCRIPT = LOAD_TASK_SCRIPT.new(path)
	var resolved_timeout: int = maxi(0, timeout_ms)
	task._set_prefer_gpu(get_prefer_gpu())
	var tree: SceneTree = _get_scene_tree()
	if tree == null:
		var sync_res: Resource = ResourceLoader.load(path, type_hint, cache_mode)
		if sync_res != null:
			task._complete(sync_res)
		else:
			task._complete(null, _classify_missing(path), "ResourceLoader.load returned null for '%s' (no SceneTree)" % path)
		return task

	var err: Error = load_threaded_request(path, type_hint, false, cache_mode)
	if err != OK:
		var failure: int = LOAD_TASK_SCRIPT.Failure.LOAD_FAILED
		if err == ERR_FILE_NOT_FOUND or err == ERR_CANT_OPEN:
			failure = LOAD_TASK_SCRIPT.Failure.NOT_FOUND
		elif err == ERR_UNCONFIGURED or err == ERR_UNAVAILABLE:
			failure = LOAD_TASK_SCRIPT.Failure.UNAVAILABLE
		task._complete(null, failure, "load_threaded_request failed with error %d for '%s'" % [int(err), path])
		return task

	if _active_scene_loads.has(path):
		var entry: Dictionary = _active_scene_loads[path]
		var runtime: Node = entry.get("runtime", null)
		var scene_tag: int = int(entry.get("scene_tag", 0))
		if runtime != null and is_instance_valid(runtime) and scene_tag > 0:
			var bridge := _ScenePrewarmBridge.new()
			bridge.start_listening(task, runtime, scene_tag, path, _active_scene_loads, resolved_timeout)
			return task

	if _active_texture_loads.has(path):
		var t_entry: Dictionary = _active_texture_loads[path]
		var t_runtime: Node = t_entry.get("runtime", null)
		var tex_tag: int = int(t_entry.get("tex_tag", 0))
		if t_runtime != null and is_instance_valid(t_runtime) and tex_tag > 0:
			if PRELOADER_SCRIPT.is_prewarm_complete(tex_tag):
				_active_texture_loads.erase(path)
				t_runtime.call("untrack_prewarm", tex_tag)
				var cached_res: Resource = ResourceLoader.load(path, type_hint, ResourceLoader.CACHE_MODE_REUSE)
				if cached_res != null:
					task._complete(cached_res)
				else:
					task._complete(null, _classify_missing(path), "ResourceLoader.load returned null after completed prewarm for '%s'" % path)
				return task
			var t_bridge := _TexturePrewarmBridge.new()
			t_bridge.start_listening(task, t_runtime, tex_tag, path, type_hint, _active_texture_loads, resolved_timeout)
			var pending_tasks: Array = t_entry.get("tasks", [])
			pending_tasks.append(task)
			t_entry["tasks"] = pending_tasks
			return task

	_poll_vanilla_threaded_load(task, path, tree, resolved_timeout)
	return task


## One-liner coroutine that prewarms and loads a resource without blocking the
## main thread, returning the loaded [Resource] (or [code]null[/code] on failure).
static func load_async(
	path: String,
	type_hint: String = "",
	cache_mode: ResourceLoader.CacheMode = ResourceLoader.CACHE_MODE_REUSE
) -> Resource:
	var task: LOAD_TASK_SCRIPT = request_load(path, type_hint, cache_mode)
	if task.is_done():
		return task.get_result()
	return await task.finished


## Typed convenience for texture loads: prewarms and loads [param path], then
## returns the result as [Texture]. The base class is intentional because
## layered textures resolve to [Texture2DArray] / [Texture2DArrayRD], not
## [Texture2D]. Returns [code]null[/code] when the load fails.
static func load_texture_async(path: String) -> Texture:
	var res: Resource = await load_async(path, "Texture")
	return res as Texture


## Prewarms a batch of texture paths, or every texture dependency of one or more
## scene paths, without loading or instantiating anything.
##
## [param paths] accepts engine texture paths (the source image paths the
## importer remaps, for example [code]res://art/rock.png[/code]) and
## [code].tscn[/code] / [code].scn[/code] scene paths. Scene paths expand
## through [method DSPreloader.collect_scene_textures], which uses the prebuilt
## archive scene index in exported builds. Other extensions are ignored. Each
## scene path resolves its dependencies separately, so a large batch re-opens
## the archive once per scene.
##
## [param prefer_gpu] forwards the destination preference: leave it
## [code]null[/code] to inherit the global setting, or pass [code]false[/code]
## on UMA or low-VRAM targets to stream into system RAM [ImageTexture]s instead
## of VRAM [Texture2DRD]s. A session-wide [method set_prefer_gpu] of
## [code]false[/code] is a hard gate; an explicit [code]true[/code] cannot
## re-enable GPU prewarm while the session preference is false.
##
## Returns a [DSPrewarmTask]. An empty, fully cached, unresolvable, or
## unavailable batch completes synchronously, so check
## [method DSPrewarmTask.is_done] before awaiting
## [signal DSPrewarmTask.finished]. When prewarm cannot be started,
## [method DSPrewarmTask.is_failed] is [code]true[/code] and
## [method DSPrewarmTask.get_error] explains why.
##
## Progress counts stream requests, not input paths: resident textures are
## skipped natively, so the reported total can be smaller than [param paths]
## (and zero with an empty error means nothing needed streaming).
static func prewarm(
	paths: PackedStringArray,
	chunk_size: int = 16,
	prefer_gpu: Variant = null,
	max_chunk_bytes: int = 0
) -> PREWARM_TASK_SCRIPT:
	var task: PREWARM_TASK_SCRIPT = PREWARM_TASK_SCRIPT.new()
	var wanted: PackedStringArray = _normalize_prewarm_paths(paths)
	if wanted.is_empty():
		task._complete()
		return task

	var runtime: Node = _get_runtime()
	if runtime == null or not PRELOADER_SCRIPT.is_stream_prewarm_available():
		var msg := "stream prewarm unavailable (DSRuntime autoload missing or stream driver inactive)"
		push_warning("DSGD.prewarm: %s." % msg)
		task._complete(msg)
		return task

	var use_gpu: bool = get_prefer_gpu() if prefer_gpu == null else bool(prefer_gpu)
	var tag: int = 0
	if PRELOADER_SCRIPT.is_gpu_prewarm_available():
		tag = PRELOADER_SCRIPT.prewarm_gpu_async(wanted, chunk_size, use_gpu, max_chunk_bytes)
	else:
		tag = PRELOADER_SCRIPT.prewarm_async(wanted)
	if tag <= 0:
		task._complete("prewarm could not be started (texture cache disabled or unavailable)")
		return task

	if PRELOADER_SCRIPT.is_prewarm_complete(tag):
		var final_progress: Vector2i = PRELOADER_SCRIPT.get_prewarm_progress(tag)
		if final_progress.y > 0:
			task._set_progress(final_progress)
		runtime.call("untrack_prewarm", tag)
		task._complete()
		return task

	var bridge := _PrewarmBridge.new()
	bridge.start_listening(task, runtime, tag)
	return task


## Expands scene paths into their texture dependencies, keeps engine texture
## paths as-is (resolving [code]uid://[/code] entries first), drops everything
## else, and deduplicates while preserving the caller's order.
static func _normalize_prewarm_paths(paths: PackedStringArray) -> PackedStringArray:
	var out: Dictionary = {}
	for raw in paths:
		var path: String = PRELOADER_SCRIPT._resolve_dependency_path(raw)
		if path.is_empty():
			continue
		if _is_scene_path(path):
			for dep in PRELOADER_SCRIPT.collect_scene_textures(path):
				if not dep.is_empty():
					out[dep] = true
		elif _is_texture_path(path):
			out[path] = true
	return PackedStringArray(out.keys())


## Returns a bound Engine singleton, or null when the native side is absent.
static func _get_bound_singleton(name: String) -> Object:
	if not Engine.has_singleton(name):
		return null
	return Engine.get_singleton(name)


## Reads a project setting with a fallback, for read-only capability snapshots.
static func _setting_value(key: String, fallback: Variant) -> Variant:
	if ProjectSettings.has_setting(key):
		return ProjectSettings.get_setting(key)
	return fallback


## Drops cache ownership of the given texture paths, expanding scene paths into
## their texture dependencies first (and accepting [code].dstex[/code] paths in
## addition to engine texture paths). Returns the number of cache entries removed.
##
## This never calls [method DSTextureCache.clear_unused]: freshly prewarmed
## textures for an upcoming level are unreferenced until a scene binds them, and
## a blanket unused sweep would wipe them. Releasing a texture that a live scene
## still references does not free the texture, only the cache's ownership of it.
static func release(paths: PackedStringArray) -> int:
	var cache: Object = _get_bound_singleton("DSTextureCache")
	if cache == null or paths.is_empty():
		return 0

	var targets: PackedStringArray = PackedStringArray()
	var seen: Dictionary = {}
	for raw in paths:
		var path: String = PRELOADER_SCRIPT._resolve_dependency_path(raw)
		if path.is_empty():
			continue
		var expanded: PackedStringArray = PackedStringArray()
		if _is_scene_path(path):
			expanded = PRELOADER_SCRIPT.collect_scene_textures(path)
		elif _is_texture_path(path) or path.get_extension().to_lower() == "dstex":
			expanded.append(path)
		for candidate in expanded:
			if not candidate.is_empty() and not seen.has(candidate):
				seen[candidate] = true
				targets.append(candidate)
	if targets.is_empty():
		return 0

	var before: int = int(cache.call("get_cached_count"))
	for target in targets:
		var canonical: String = str(cache.call("get_canonical_path", target))
		if canonical.is_empty():
			continue
		cache.call("evict", canonical)
	return maxi(0, before - int(cache.call("get_cached_count")))


## Explicit opt-in sweep of every unreferenced [DSTextureCache] entry. Unlike
## [method release], this drops all unheld textures, including ones prewarmed
## for a scene that has not bound them yet.
static func release_unused() -> void:
	var cache: Object = _get_bound_singleton("DSTextureCache")
	if cache == null:
		return
	cache.call("clear_unused")


## Returns a read-only residency snapshot: cache bytes and entry counts with
## their limits, plus queue-side pending/unbuilt prewarm counts (tag 0 means all
## tracked prewarms). Missing singleton yields zero-valued keys.
static func get_residency() -> Dictionary:
	var out := {
		"cached_bytes": 0,
		"cached_count": 0,
		"max_vram_mb": 0,
		"max_entries": 0,
		"pending_prewarm": 0,
		"unbuilt_prewarm": 0,
	}
	var cache: Object = _get_bound_singleton("DSTextureCache")
	if cache == null:
		return out
	out["cached_bytes"] = int(cache.call("get_cached_bytes"))
	out["cached_count"] = int(cache.call("get_cached_count"))
	out["max_vram_mb"] = int(cache.call("get_max_vram_mb"))
	out["max_entries"] = int(cache.call("get_max_entries"))
	out["pending_prewarm"] = int(cache.call("get_pending_prewarm_count", 0))
	out["unbuilt_prewarm"] = int(cache.call("get_unbuilt_prewarm_count", 0))
	return out


## Sets the runtime texture-cache byte retention budget in MiB. [code]0[/code] disables the
## byte cap. This is a retention target for ordinary evictable cache entries;
## active-scene prewarm and held entries may temporarily exceed it. This is
## session-scoped: the persistent form is the
## [code]dsgd_extension/texture_cache_max_vram_mb[/code] project setting, which is
## read only at startup during module initialization. Mutating that project
## setting at runtime after module init does not reconfigure the existing cache;
## use this method or [code]DSTextureCache.set_max_vram_mb()[/code] instead.
static func set_vram_budget_mb(mb: int) -> void:
	var cache: Object = _get_bound_singleton("DSTextureCache")
	if cache == null:
		return
	cache.call("set_max_vram_mb", maxi(0, mb))


## Returns a small, stable projection of capability and loader state suitable
## for menus, crash reports, and boot validation. This is deliberately not a
## raw dump of the native reports: keys are aligned with
## [method DSDiagnosticsSnapshot.build_data]. [code]codecs[/code] reports each
## codec's canonical execution tier as [code]"NONE"[/code],
## [code]"CPU_FALLBACK"[/code], [code]"GPU_FALLBACK"[/code], or
## [code]"GPU_OPTIMIZED"[/code] (projected from
## [code]DSContext.get_capability_report()["codecs"][codec]["label"][/code]);
## [code]zstd_gpu_available[/code] mirrors the canonical Zstd
## [code]gpu_available[/code] flag. [code]gpu_tier[/code] remains as the legacy
## GDeflate-only projection for backward compatibility (deprecated in favor of
## [code]codecs["gdeflate"][/code]) and
## [code]gpu_decompression_enabled[/code] remains the legacy GDeflate-only
## boolean. The nested [code]settings[/code] dictionary is a read-only
## snapshot; this facade exposes no second setter surface.
static func get_capabilities() -> Dictionary:
	var ctx: Object = _get_bound_singleton("DSContext")
	var cap_variant: Variant = ctx.call("get_capability_report") if ctx != null else {}
	var cap: Dictionary = cap_variant if cap_variant is Dictionary else {}
	var data: Dictionary = DSDiagnosticsSnapshot.build_data()
	var summary_variant: Variant = data.get("summary", {})
	var status_variant: Variant = data.get("status", {})
	var summary: Dictionary = summary_variant if summary_variant is Dictionary else {}
	var status: Dictionary = status_variant if status_variant is Dictionary else {}

	var enabled: bool = bool(cap.get("gpu_decompression_enabled", false))
	var tier: int = int(cap.get("gpu_decompression_tier", 0))
	var gpu_tier := "NONE"
	if enabled and tier >= 2:
		gpu_tier = "GPU_OPTIMIZED"
	elif enabled and tier >= 1:
		gpu_tier = "GPU_FALLBACK"
	elif bool(cap.get("cpu_decompression_fallback_available", false)):
		gpu_tier = "CPU_FALLBACK"

	var codecs_variant: Variant = cap.get("codecs", {})
	var codecs_cap: Dictionary = codecs_variant if codecs_variant is Dictionary else {}
	var codecs_out := {}
	for codec_key in ["gdeflate", "zstd"]:
		var entry_variant: Variant = codecs_cap.get(codec_key, {})
		var entry: Dictionary = entry_variant if entry_variant is Dictionary else {}
		codecs_out[codec_key] = str(entry.get("label", "NONE"))
	var zstd_gpu_available := bool(cap.get("zstd_gpu_available", false))
	var zstd_entry_variant: Variant = codecs_cap.get("zstd", {})
	if zstd_entry_variant is Dictionary:
		zstd_gpu_available = bool(zstd_entry_variant.get("gpu_available", false))

	var fallbacks_variant: Variant = summary.get("cpu_fallbacks", cap.get("loader_cpu_fallbacks", {}))
	var fallbacks: Dictionary = fallbacks_variant if fallbacks_variant is Dictionary else {}
	return {
		"backend": str(status.get("backend", cap.get("active_backend", "None"))),
		"codecs": codecs_out,
		"gpu_decompression_enabled": enabled,
		"gpu_tier": gpu_tier,
		"zstd_gpu_available": zstd_gpu_available,
		"is_d3d12": bool(ctx.call("is_d3d12_backend")) if ctx != null else false,
		"is_uma": bool(summary.get("is_uma", cap.get("is_uma", false))),
		"loader_gpu_loads": int(summary.get("gpu_loads", cap.get("loader_gpu_loads", 0))),
		"loader_hits": int(summary.get("loader_hits", cap.get("loader_hits", 0))),
		"loader_cpu_fallbacks": fallbacks,
		"settings": {
			"prefer_gpu": get_prefer_gpu(),
			"force_software_fallback": bool(_setting_value("dsgd_extension/force_software_fallback", false)),
			"disable_gpu_decompression": bool(_setting_value("dsgd_extension/disable_gpu_decompression", false)),
			"texture_cache_max_vram_mb": int(_setting_value("dsgd_extension/texture_cache_max_vram_mb", 0)),
			"texture_cache_max_entries": int(_setting_value("dsgd_extension/texture_cache_max_entries", 512)),
		},
	}


# Disabled: a synchronous -> Node wrapper cannot be time-sliced across frames
# and cannot beat Godot's engine-internal C++ PackedScene.instantiate(). Use
# packed.instantiate() directly for synchronous instantiation, or
# DSGD.instantiate_packed_scene_async() / DSGD.mount_scene_async() for
# frame-budgeted instantiation.
#
# static func instantiate_packed_scene(
# 	packed: PackedScene,
# 	edit_state: PackedScene.GenEditState = PackedScene.GEN_EDIT_STATE_DISABLED
# ) -> Node:
# 	if packed == null:
# 		return null
# 	return packed.instantiate(edit_state)


## Low-level time-sliced async version of [method PackedScene.instantiate] backed
## by [DSSceneSlicer]. Falls back to synchronous [method PackedScene.instantiate]
## for small scenes (< 32 nodes counted through instanced sub-scenes),
## non-disabled edit states, or missing SceneTree.
##
## Most callers should prefer [method mount_scene_async], which handles parent
## lifecycle cleanup automatically. Because this method has no parent owner and
## suspends across frames, callers must check validity / [method Node.is_inside_tree]
## after [code]await[/code] and call [method Node.queue_free] on the returned
## detached [Node] if aborting.
static func instantiate_packed_scene_async(
	packed: PackedScene,
	edit_state: PackedScene.GenEditState = PackedScene.GEN_EDIT_STATE_DISABLED,
	budget_usec: int = 4000
) -> Node:
	if packed == null:
		return null
	var tree: SceneTree = _get_scene_tree()
	var st: SceneState = packed.get_state()
	if (
		edit_state != PackedScene.GEN_EDIT_STATE_DISABLED
		or tree == null
		or st == null
		or _count_state_nodes_bounded(st, SLICE_NODE_THRESHOLD) < SLICE_NODE_THRESHOLD
	):
		return packed.instantiate(edit_state)

	var slicer: Object = _create_slicer()
	if slicer == null or not bool(slicer.call("start_instantiate_only", packed)):
		return packed.instantiate(edit_state)

	while not bool(slicer.call("is_done")) and int(slicer.call("get_phase")) != 0:
		if bool(slicer.call("tick", budget_usec)):
			break
		await tree.process_frame

	var result: Node = slicer.call("take_root") as Node
	if result == null:
		return packed.instantiate(edit_state)
	return result


## Drop-in replacement for [method Node.add_child].
## When [param parent] is in the [SceneTree], [param node] has no script
## (preserving [code]@onready[/code] guarantees), has >= 32 descendants, and
## [DSRuntime] + [DSSceneSlicer] are available, parks and attaches branches
## progressively across frames. Otherwise calls [method Node.add_child] directly.
static func add_child_to_node(
	parent: Node,
	node: Node,
	force_readable_name: bool = false,
	internal: Node.InternalMode = Node.INTERNAL_MODE_DISABLED,
	budget_usec: int = 4000,
	staged_reveal: bool = false
) -> void:
	if parent == null or node == null:
		return
	var runtime: Node = _get_runtime()
	if (
		not parent.is_inside_tree()
		or internal != Node.INTERNAL_MODE_DISABLED
		or node.get_script() != null
		or runtime == null
		or _count_nodes_bounded(node, SLICE_NODE_THRESHOLD) < SLICE_NODE_THRESHOLD
	):
		parent.add_child(node, force_readable_name, internal)
		return

	var slicer: Object = _create_slicer()
	if slicer == null or not bool(slicer.call("start_from_node", parent, node, staged_reveal)):
		parent.add_child(node, force_readable_name, internal)
		return
	runtime.call("register_scene_slicer", slicer, budget_usec)


## Awaitable version of [method add_child_to_node] that resolves once all
## sliced branches (and any staged reveal) have finished attaching.
static func add_child_to_node_async(
	parent: Node,
	node: Node,
	force_readable_name: bool = false,
	internal: Node.InternalMode = Node.INTERNAL_MODE_DISABLED,
	budget_usec: int = 4000,
	staged_reveal: bool = false
) -> void:
	if parent == null or node == null:
		return
	var tree: SceneTree = _get_scene_tree()
	if (
		tree == null
		or not parent.is_inside_tree()
		or internal != Node.INTERNAL_MODE_DISABLED
		or node.get_script() != null
		or _count_nodes_bounded(node, SLICE_NODE_THRESHOLD) < SLICE_NODE_THRESHOLD
	):
		parent.add_child(node, force_readable_name, internal)
		return

	var slicer: Object = _create_slicer()
	if slicer == null or not bool(slicer.call("start_from_node", parent, node, staged_reveal)):
		parent.add_child(node, force_readable_name, internal)
		return

	while not bool(slicer.call("is_done")) and int(slicer.call("get_phase")) != 0:
		if bool(slicer.call("tick", budget_usec)):
			break
		await tree.process_frame


## Frame-budgeted offscreen GPU pipeline/PSO warmup for one or more [PackedScene]s.
## Scans unique material/shader/vertex-format/particle permutations without
## instantiating the scenes and renders small probes across frames into an
## isolated [SubViewport] matching [param host]'s viewport flags.
static func warm_scene_pipelines_async(
	host: Node,
	scenes: Array[PackedScene],
	budget_usec: int = 4000,
	force: bool = false,
	max_probes_per_frame: int = 4,
	environment_override: Environment = null
) -> Dictionary:
	var empty_stats := {
		"ok": false,
		"permutations": 0,
		"frames": 0,
		"elapsed_ms": 0.0,
		"max_frame_ms": 0.0,
		"skipped_from_cache": false,
	}
	if host == null or not host.is_inside_tree():
		return empty_stats
	var tree: SceneTree = _get_scene_tree()
	var warmer: Object = _create_pso_warmer()
	if tree == null or warmer == null:
		return empty_stats

	var t0: int = Time.get_ticks_usec()
	warmer.set("max_probes_per_frame", clampi(max_probes_per_frame, 1, 8))
	if environment_override != null:
		warmer.set("environment_override", environment_override)
	if not bool(warmer.call("start", host, scenes, force)):
		return empty_stats

	if bool(warmer.call("is_done")):
		return {
			"ok": true,
			"permutations": int(warmer.call("get_permutation_count")),
			"frames": 0,
			"elapsed_ms": float(Time.get_ticks_usec() - t0) / 1000.0,
			"max_frame_ms": 0.0,
			"skipped_from_cache": bool(warmer.call("was_skipped_from_cache")),
		}

	var frames: int = 0
	var max_frame_ms: float = 0.0
	var prev_usec: int = Time.get_ticks_usec()
	while not bool(warmer.call("is_done")) and int(warmer.call("get_phase")) != 0:
		if not is_instance_valid(host) or not host.is_inside_tree():
			warmer.call("cancel")
			break
		var done_now: bool = bool(warmer.call("tick", budget_usec))
		if not done_now:
			await tree.process_frame
		var now_usec: int = Time.get_ticks_usec()
		var step_ms: float = float(now_usec - prev_usec) / 1000.0
		prev_usec = now_usec
		frames += 1
		max_frame_ms = maxf(max_frame_ms, step_ms)
		if done_now:
			break

	if is_instance_valid(host) and host.is_inside_tree():
		await tree.process_frame

	return {
		"ok": bool(warmer.call("is_done")),
		"permutations": int(warmer.call("get_permutation_count")),
		"frames": frames,
		"elapsed_ms": float(Time.get_ticks_usec() - t0) / 1000.0,
		"max_frame_ms": max_frame_ms,
		"skipped_from_cache": bool(warmer.call("was_skipped_from_cache")),
	}


## Loads a scene by [param scene_path] with the same off-thread prep and texture
## prewarm as [method load_async], then mounts the loaded [PackedScene] with
## [method mount_scene_async].
##
## This method owns the path and its [DSLoadTask]: it awaits prewarm completion
## and checks the task's failure code before instantiation, so a failed or
## cancelled load leaves [param parent] unchanged. There is no hidden residency
## gate inside [method mount_scene_async]; a [PackedScene] obtained elsewhere
## still has no residency guarantee.
static func load_and_mount_async(
	parent: Node,
	scene_path: String,
	options: DSMountOptions = null
) -> Node:
	if parent == null or scene_path.is_empty():
		return null
	var task: LOAD_TASK_SCRIPT = request_load(scene_path, "PackedScene")
	if not task.is_done():
		await task.finished
	if task.is_cancelled():
		return null
	var failure_code: int = int(task.get_failure_code())
	if failure_code != 0:
		push_warning("DSGD.load_and_mount_async: load failed for '%s' (code %d): %s" % [scene_path, failure_code, task.get_error()])
		return null
	var packed := task.get_result() as PackedScene
	if packed == null:
		return null
	return await mount_scene_async(parent, packed, options)


## Full 3-phase frame-budgeted mount (time-sliced instantiation, depth-aware
## progressive attach, and optional capped reveal) for a [PackedScene].
##
## [param options] carries every tuning knob. [code]null[/code] uses the
## defaults, which are identical to the historical positional defaults
## (4000 usec, no staged reveal, depth 4, 2 reveals per tick, no PSO warmup,
## previous [member SceneTree.current_scene] kept). The object is resolved into
## a clamped copy on entry, so mutating it while a mount is in flight cannot
## change the mount that already started.
##
## When [member DSMountOptions.warm_pso] is [code]true[/code], runs
## [method warm_scene_pipelines_async] first to pre-compile GPU driver pipelines
## before mounting. Falls back to synchronous instantiate + [method Node.add_child]
## when small or unsupported.
##
## When [member DSMountOptions.make_current] is [code]true[/code], the attached
## root becomes [member SceneTree.current_scene] from its
## [signal Node.tree_entered] callback, before any [method Node._ready] runs.
## That is the only usable window: [method Node.add_child] assigns the parent and
## runs _ready in one call, so setting current_scene after the mount returns is
## too late for any game code that reads [code]get_tree().current_scene[/code] in
## _ready. The parent must be [member SceneTree.root]; with another parent the
## previous current scene is kept and a warning is logged. By default the
## previous current scene is left in the tree and the caller owns its removal;
## set [member DSMountOptions.free_previous_scene] to queue_free it once the
## mounted root has become current.
##
## [b]Progressive attach ordering:[/b] Unlike [method PackedScene.instantiate]
## followed by [method Node.add_child], sliced mounting attaches branches across
## frames. A deferred call scheduled from one branch's [method Node._ready] can
## run before sibling branches have entered the tree, so code that assumes every
## branch is present at the first deferred flush (for example a singleton
## assigned in another branch's _ready) must guard the reference or defer its
## initialization until this method returns. See
## [code]docs/scene-mounting-and-progressive-attach.md[/code] for the design guide.
static func mount_scene_async(
	parent: Node,
	packed: PackedScene,
	options: DSMountOptions = null
) -> Node:
	var resolved: DSMountOptions = options.resolved() if options != null else DSMountOptions.new()
	return await _mount_scene_impl(parent, packed, resolved)


static func _mount_scene_impl(
	parent: Node,
	packed: PackedScene,
	options: DSMountOptions
) -> Node:
	if parent == null or packed == null:
		return null
	if options.free_previous_scene and not options.make_current:
		push_warning("DSGD: DSMountOptions.free_previous_scene requires make_current; the previous current scene is kept.")
	if options.warm_pso and parent.is_inside_tree():
		var warm_scenes: Array[PackedScene] = [packed]
		await warm_scene_pipelines_async(parent, warm_scenes, options.budget_usec, false)
		if not is_instance_valid(parent) or not parent.is_inside_tree():
			return null
	var tree: SceneTree = _get_scene_tree()
	var previous_current: Node = _previous_current_scene_for_mount(parent, tree, options)
	var st: SceneState = packed.get_state()
	if (
		tree == null
		or not parent.is_inside_tree()
		or st == null
		or _count_state_nodes_bounded(st, SLICE_NODE_THRESHOLD) < SLICE_NODE_THRESHOLD
	):
		return _mount_fallback(parent, packed, tree, previous_current, options)

	var slicer: Object = _create_slicer()
	if slicer == null:
		return _mount_fallback(parent, packed, tree, previous_current, options)

	slicer.set("max_slice_depth", options.max_slice_depth)
	slicer.set("max_reveals_per_tick", options.max_reveals_per_tick)
	slicer.set("slice_scripted_containers", options.slice_scripted_containers)
	slicer.set("current_scene_on_attach", options.make_current)
	if not bool(slicer.call("start", parent, packed, options.staged_reveal)):
		return _mount_fallback(parent, packed, tree, previous_current, options)

	while not bool(slicer.call("is_done")) and int(slicer.call("get_phase")) != 0:
		if bool(slicer.call("tick", options.budget_usec)):
			break
		await tree.process_frame

	var mounted_root: Node = slicer.call("get_root") as Node
	_free_previous_scene_if_replaced(tree, previous_current, mounted_root, options)
	return mounted_root


## Attaches the synchronous fallback root and applies free_previous_scene.
static func _mount_fallback(
	parent: Node,
	packed: PackedScene,
	tree: SceneTree,
	previous_current: Node,
	options: DSMountOptions
) -> Node:
	var fallback_root: Node = _attach_mounted_root(parent, packed.instantiate(), options.make_current)
	_free_previous_scene_if_replaced(tree, previous_current, fallback_root, options)
	return fallback_root


## Captures the scene that must be freed after a successful replacement mount.
static func _previous_current_scene_for_mount(parent: Node, tree: SceneTree, options: DSMountOptions) -> Node:
	if not options.make_current or not options.free_previous_scene:
		return null
	if tree == null or parent != tree.root:
		return null
	return tree.current_scene


## Queues the captured previous current scene for deletion once the mounted root
## is current, when DSMountOptions.free_previous_scene requested it.
static func _free_previous_scene_if_replaced(
	tree: SceneTree,
	previous: Node,
	mounted: Node,
	options: DSMountOptions
) -> void:
	if previous == null or mounted == null:
		return
	if not options.make_current or not options.free_previous_scene:
		return
	if tree == null or tree.current_scene != mounted:
		return
	if not is_instance_valid(previous) or previous == mounted:
		return
	previous.queue_free()


## Attaches a mounted root and, when requested, makes it the current scene from
## its [signal Node.tree_entered] callback. That callback runs after the node is
## a child of the tree root but before any [method Node._ready], which is the
## only window where [member SceneTree.current_scene] can be set in time.
static func _attach_mounted_root(parent: Node, root: Node, p_make_current: bool) -> Node:
	if root == null or parent == null:
		return root
	if p_make_current:
		var tree: SceneTree = parent.get_tree()
		if tree != null and parent == tree.root:
			root.tree_entered.connect(func() -> void: _assign_current_scene(root), CONNECT_ONE_SHOT)
		else:
			push_warning("DSGD: DSMountOptions.make_current requires the SceneTree root as parent; the previous current scene is kept.")
	parent.add_child(root)
	return root


static func _assign_current_scene(root: Node) -> void:
	if not is_instance_valid(root):
		return
	var tree: SceneTree = root.get_tree()
	if tree != null and root.get_parent() == tree.root:
		tree.current_scene = root
