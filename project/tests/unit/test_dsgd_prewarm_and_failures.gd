# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends GutTest

## Deterministic coverage for DSGD.prewarm batching, DSPrewarmTask error/signal
## contracts, and DSGD.request_load missing-scene classification.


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
