# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends GutTest

## Deterministic coverage for DSGD.prewarm batching, DSPrewarmTask error/signal
## contracts, and DSGD.request_load missing-scene classification.

const PreloaderScript := preload("uid://h8ts55gju2q4")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")
const PROBE_DIR := "res://gut_tmp_dsgd_cancel_load/"
const TEX_W := 64
const TEX_H := 64
const MAX_PUMP_FRAMES := 600

var _runtime_was_processing: bool = true
var _alias_was_processing: bool = true
var _saved_prefer_gpu: bool = true


func before_each() -> void:
	Helpers.ensure_clean_dir(PROBE_DIR)
	_saved_prefer_gpu = DSGD.get_prefer_gpu()


func after_each() -> void:
	DSGD.set_prefer_gpu(_saved_prefer_gpu)
	DSGD._active_texture_loads.clear()
	var root := get_tree().root
	var rt: Node = root.get_node_or_null("DSRuntime")
	if rt == null:
		rt = root.get_node_or_null("DSBatchManager")
	if rt != null:
		rt.set_process(_runtime_was_processing)
	var alias := root.get_node_or_null("DSBatchManager")
	if alias != null:
		alias.set_process(_alias_was_processing)
	if Engine.has_singleton("DSTextureCache"):
		Engine.get_singleton("DSTextureCache").clear()
	if Engine.has_singleton("DSContext"):
		var ctx := Engine.get_singleton("DSContext")
		if ctx != null and ctx.is_initialized():
			ctx.shutdown_ds()
	Helpers.rm_dir_recursive(PROBE_DIR)


## Minimal stand-in for the DSRuntime signals the prewarm bridge listens to.
class FakeRuntime extends Node:
	signal prewarm_progress(tag: int, done: int, total: int)
	signal prewarm_finished(tag: int)
	var untracked: Array[int] = []

	func untrack_prewarm(tag: int) -> void:
		untracked.append(tag)


func test_prewarm_empty_batch_completes_synchronously() -> void:
	var task: DSPrewarmTask = DSGD.prewarm(PackedStringArray())
	assert_true(task.is_done())
	assert_false(task.is_cancelled())
	assert_false(task.is_failed())
	assert_eq(task.get_error(), "")
	assert_eq(task.get_progress(), Vector2i.ZERO)


func test_prewarm_task_error_marks_failed_not_cancelled() -> void:
	var task := DSPrewarmTask.new()
	var finished_events: Array = []
	task.finished.connect(func(completed: int, total: int, cancelled: bool) -> void:
		finished_events.append([completed, total, cancelled])
	)
	task._complete("stream prewarm unavailable")
	assert_true(task.is_done())
	assert_true(task.is_failed())
	assert_false(task.is_cancelled())
	assert_eq(task.get_error(), "stream prewarm unavailable")
	assert_eq(finished_events, [[0, 0, false]])


func test_prewarm_expansion_drops_other_extensions_and_dedupes() -> void:
	var input := PackedStringArray([
		"res://script.gd",
		"res://art/rock.png",
		"res://art/rock.png",
		"res://audio/hit.ogg",
		"uid://fakeid::Texture2D::res://art/crate.png",
	])
	var out: PackedStringArray = DSGD._normalize_prewarm_paths(input)
	assert_eq(out.size(), 2)
	assert_eq(out[0], "res://art/rock.png")
	assert_eq(out[1], "res://art/crate.png")


func test_prewarm_bridge_forwards_progress_and_finishes_without_duplicate() -> void:
	var task := DSPrewarmTask.new()
	var runtime := FakeRuntime.new()
	autofree(runtime)
	var progress_events: Array = []
	var finished_events: Array = []
	task.progress.connect(func(done: int, total: int) -> void:
		progress_events.append([done, total])
	)
	task.finished.connect(func(completed: int, total: int, cancelled: bool) -> void:
		finished_events.append([completed, total, cancelled])
	)
	var bridge: RefCounted = DSGD._PrewarmBridge.new()
	bridge.start_listening(task, runtime, 424242)
	runtime.prewarm_progress.emit(424242, 3, 7)
	assert_eq(task.get_progress(), Vector2i(3, 7))
	runtime.prewarm_finished.emit(424242)
	assert_true(task.is_done())
	assert_false(task.is_cancelled())
	assert_false(task.is_failed())
	assert_eq(task.get_error(), "")
	assert_eq(task.get_progress(), Vector2i(3, 7))
	assert_eq(progress_events, [[3, 7]])
	assert_eq(finished_events, [[3, 7, false]])
	assert_true(runtime.untracked.has(424242))


func test_prewarm_bridge_cancel_marks_cancelled_and_untracks() -> void:
	var task := DSPrewarmTask.new()
	var runtime := FakeRuntime.new()
	autofree(runtime)
	var finished_events: Array = []
	task.finished.connect(func(completed: int, total: int, cancelled: bool) -> void:
		finished_events.append([completed, total, cancelled])
	)
	var bridge: RefCounted = DSGD._PrewarmBridge.new()
	bridge.start_listening(task, runtime, 434343)
	task.cancel()
	assert_true(task.is_done())
	assert_true(task.is_cancelled())
	assert_false(task.is_failed())
	assert_eq(task.get_error(), "")
	assert_eq(finished_events, [[0, 0, true]])
	assert_true(runtime.untracked.has(434343))


func test_prewarm_unresolvable_texture_completes_synchronously() -> void:
	var task: DSPrewarmTask = DSGD.prewarm(PackedStringArray(["res://gut_dsgd_missing_texture.png"]))
	for err in get_errors():
		err.handled = true
	assert_true(task.is_done())
	assert_false(task.is_cancelled())
	assert_eq(task.get_progress(), Vector2i.ZERO)


func test_missing_scene_reports_not_found() -> void:
	# The engine logs load errors for the intentionally missing scene; the
	# assertion is on how DSGD classifies them. Mark those expected engine
	# errors handled so GUT does not fail the test for them.
	var task: DSLoadTask = DSGD.request_load("res://gut_dsgd_missing_scene.tscn")
	var frames := 0
	while not task.is_done() and frames < 600:
		await get_tree().process_frame
		frames += 1
	for err in get_errors():
		err.handled = true
	assert_true(task.is_done(), "load task did not finish within 600 frames")
	assert_null(task.get_result())
	assert_false(task.is_cancelled())
	assert_eq(task.get_failure_code(), DSLoadTask.Failure.NOT_FOUND)
	assert_ne(task.get_error(), "")


func test_cancel_load_completes_all_pending_texture_tasks() -> void:
	var ctx := Engine.get_singleton("DSContext")
	var cache := Engine.get_singleton("DSTextureCache")
	assert_not_null(ctx, "DSContext singleton present")
	assert_not_null(cache, "DSTextureCache singleton present")
	if ctx == null or cache == null:
		return
	assert_true(ctx.initialize_ds(), "DSContext initializes")

	var root := get_tree().root
	var runtime: Node = root.get_node_or_null("DSRuntime")
	if runtime == null:
		runtime = root.get_node_or_null("DSBatchManager")
	assert_not_null(runtime, "DSRuntime autoload present")
	if runtime == null:
		return
	_runtime_was_processing = runtime.is_processing()
	var alias := root.get_node_or_null("DSBatchManager")
	if alias != null:
		_alias_was_processing = alias.is_processing()
		alias.set_process(false)
	runtime.set_process(false)
	DSGD.set_prefer_gpu(false)

	# Cancelled leg: two request_load tasks share one in-flight texture prewarm.
	var cancel_path := _stage_pair("cancel_a")
	assert_true(PreloaderScript.is_stream_prewarm_available(), "stream prewarm is available")
	var task_a: DSLoadTask = DSGD.request_load(cancel_path, "Texture")
	var task_b: DSLoadTask = DSGD.request_load(cancel_path, "Texture")
	assert_not_null(task_a, "task A exists")
	assert_not_null(task_b, "task B exists")
	assert_ne(task_a, task_b, "duplicate request_load creates distinct tasks")
	assert_false(task_a.is_done(), "task A is pending before cancel")
	assert_false(task_b.is_done(), "task B is pending before cancel")
	assert_true(DSGD._active_texture_loads.has(cancel_path), "active texture entry exists")
	var entry: Dictionary = DSGD._active_texture_loads.get(cancel_path, {})
	var tex_tag: int = int(entry.get("tex_tag", 0))
	assert_gt(tex_tag, 0, "active entry has a positive tag")
	assert_true(bool(runtime.call("is_tracking_prewarm", tex_tag)), "tag is tracked before cancel")

	var finished_a: Array = []
	var finished_b: Array = []
	var failed_a: Array = []
	var failed_b: Array = []
	task_a.finished.connect(func(res: Resource) -> void: finished_a.append(res))
	task_b.finished.connect(func(res: Resource) -> void: finished_b.append(res))
	task_a.failed.connect(func(reason: String) -> void: failed_a.append(reason))
	task_b.failed.connect(func(reason: String) -> void: failed_b.append(reason))

	DSGD.cancel_load(cancel_path)
	var frames: int = 0
	while (not task_a.is_done() or not task_b.is_done()) and frames < 5:
		await get_tree().process_frame
		frames += 1

	assert_true(task_a.is_done(), "task A is done within 5 frames of cancel_load")
	assert_true(task_b.is_done(), "task B is done within 5 frames of cancel_load")
	assert_true(task_a.is_cancelled(), "task A is cancelled")
	assert_true(task_b.is_cancelled(), "task B is cancelled")
	assert_eq(int(task_a.get_failure_code()), int(DSLoadTask.Failure.CANCELLED), "task A failure is CANCELLED")
	assert_eq(int(task_b.get_failure_code()), int(DSLoadTask.Failure.CANCELLED), "task B failure is CANCELLED")
	assert_null(task_a.get_result(), "task A result is null")
	assert_null(task_b.get_result(), "task B result is null")
	assert_false(task_a.is_failed(), "task A is not a failure")
	assert_false(task_b.is_failed(), "task B is not a failure")
	assert_eq(finished_a.size(), 1, "task A emits finished exactly once")
	assert_eq(finished_b.size(), 1, "task B emits finished exactly once")
	if finished_a.size() == 1:
		assert_null(finished_a[0], "task A finishes with null")
	if finished_b.size() == 1:
		assert_null(finished_b[0], "task B finishes with null")
	assert_eq(failed_a.size(), 0, "task A never emits failed")
	assert_eq(failed_b.size(), 0, "task B never emits failed")
	assert_false(DSGD._active_texture_loads.has(cancel_path), "cancelled entry is erased")
	assert_false(bool(runtime.call("is_tracking_prewarm", tex_tag)), "cancelled tag is untracked")

	if not task_a.is_done():
		task_a.cancel()
	if not task_b.is_done():
		task_b.cancel()
	assert_true(task_a.is_done(), "task A is done after cleanup cancel")
	assert_true(task_b.is_done(), "task B is done after cleanup cancel")

	# Control leg: same fixture shape without cancel_load completes normally.
	var ok_path := _stage_pair("cancel_ok")
	var control_task: DSLoadTask = DSGD.request_load(ok_path, "Texture")
	assert_not_null(control_task, "control task exists")
	assert_false(control_task.is_done(), "control task is pending before pump")
	var control_entry: Dictionary = DSGD._active_texture_loads.get(ok_path, {})
	var control_tag: int = int(control_entry.get("tex_tag", 0))
	assert_gt(control_tag, 0, "control entry has a positive tag")
	var control_finished: Array = []
	var control_failed: Array = []
	control_task.finished.connect(func(res: Resource) -> void: control_finished.append(res))
	control_task.failed.connect(func(reason: String) -> void: control_failed.append(reason))

	var pump_frames: int = 0
	while not PreloaderScript.is_prewarm_complete(control_tag) and pump_frames < MAX_PUMP_FRAMES:
		if bool(ctx.is_batch_complete()) and bool(ctx.has_pending_results()):
			ctx.collect_completed_results()
		if bool(ctx.has_stream_pending()):
			ctx.flush_stream_async()
		cache.poll_completed(control_tag, 0, 0)
		await get_tree().process_frame
		pump_frames += 1
	assert_true(PreloaderScript.is_prewarm_complete(control_tag), "control prewarm completed within bound")
	runtime.call("_poll_prewarm_progress", ctx)
	var wait_frames: int = 0
	while not control_task.is_done() and wait_frames < 10:
		await get_tree().process_frame
		wait_frames += 1

	assert_true(control_task.is_done(), "control task completes without cancel_load")
	assert_false(control_task.is_cancelled(), "control task is not cancelled")
	assert_false(control_task.is_failed(), "control task is not a failure")
	assert_eq(int(control_task.get_failure_code()), int(DSLoadTask.Failure.NONE), "control failure code is NONE")
	assert_not_null(control_task.get_result(), "control task returns a resource")
	assert_true(control_task.get_result() is Texture, "control result is a Texture")
	assert_eq(control_finished.size(), 1, "control task emits finished exactly once")
	assert_eq(control_failed.size(), 0, "control task never emits failed")


func _stage_pair(key: String) -> String:
	var dstex_path: String = PROBE_DIR + key + ".dstex"
	var png_path: String = PROBE_DIR + key + ".png"
	var payload := PackedByteArray()
	payload.resize(TEX_W * TEX_H * 4)
	payload.fill(128)
	var dstex := DSTex.new()
	assert_eq(dstex.write_to_file(dstex_path, payload, TEX_W, TEX_H, Image.FORMAT_RGBA8, 1, 1), OK)
	var img := Image.create(TEX_W, TEX_H, false, Image.FORMAT_RGBA8)
	assert_eq(img.save_png(ProjectSettings.globalize_path(png_path)), OK)
	var imp := FileAccess.open(png_path + ".import", FileAccess.WRITE)
	assert_not_null(imp)
	if imp != null:
		imp.store_string("[remap]\n\npath=\"" + dstex_path + "\"\n")
		imp.close()
	return png_path
