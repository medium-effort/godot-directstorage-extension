# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends GutTest

const TIMING_KEYS: Array[String] = ["queued_ms", "textures_ms", "scene_ms", "mount_ms"]


func _runtime_node() -> Node:
	var root := get_tree().root
	var rt: Node = root.get_node_or_null("DSRuntime")
	if rt == null:
		rt = root.get_node_or_null("DSBatchManager")
	return rt


func test_load_task_success_has_timing_and_clean_error() -> void:
	var task := DSLoadTask.new("res://probe_scene.tscn")
	var failed_reasons: Array = []
	var finished_results: Array = []
	task.failed.connect(func(reason: String) -> void: failed_reasons.append(reason))
	task.finished.connect(func(resource: Resource) -> void: finished_results.append(resource))

	task._set_progress("textures", 0.1)
	task._set_progress("scene", 0.5)
	var marker := Image.new()
	task._complete(marker)

	assert_true(task.is_done())
	assert_false(task.is_failed())
	assert_false(task.is_cancelled())
	assert_eq(task.get_result(), marker)
	assert_eq(task.get_stage(), "done")
	assert_eq(task.get_failure_code(), DSLoadTask.Failure.NONE)
	assert_eq(task.get_error(), "")
	assert_true(failed_reasons.is_empty())
	assert_eq(finished_results, [marker])
	var stats: Dictionary = task.get_timing_stats()
	for key in TIMING_KEYS:
		assert_true(stats.has(key), "timing has " + key)
		assert_true(stats[key] is float, key + " is float")
		assert_gte(float(stats[key]), 0.0, key + " is non-negative")


func test_load_task_non_scene_reports_zero_timings() -> void:
	var task := DSLoadTask.new("res://probe_texture.png")
	task._set_progress("loading", 0.5)
	task._complete(Image.new())
	var stats: Dictionary = task.get_timing_stats()
	for key in TIMING_KEYS:
		assert_eq(float(stats[key]), 0.0, key + " is zero for a non-scene path")


func test_load_task_failure_reports_error_and_failed_signal() -> void:
	var task := DSLoadTask.new("res://missing_scene.tscn")
	var failed_reasons: Array = []
	var finished_results: Array = []
	task.failed.connect(func(reason: String) -> void: failed_reasons.append(reason))
	task.finished.connect(func(resource: Resource) -> void: finished_results.append(resource))

	task._complete(null, DSLoadTask.Failure.TIMEOUT, "timed out waiting for probe_scene")

	assert_true(task.is_done())
	assert_true(task.is_failed())
	assert_false(task.is_cancelled())
	assert_eq(task.get_result(), null)
	assert_eq(task.get_stage(), "failed")
	assert_eq(task.get_failure_code(), DSLoadTask.Failure.TIMEOUT)
	assert_ne(task.get_error(), "")
	assert_eq(failed_reasons, ["timed out waiting for probe_scene"])
	assert_eq(finished_results, [null])
	var stats: Dictionary = task.get_timing_stats()
	for key in TIMING_KEYS:
		assert_gte(float(stats[key]), 0.0, key + " is non-negative after failure")


func test_load_task_cancel_is_not_failure() -> void:
	var task := DSLoadTask.new("res://probe_scene.tscn")
	var failed_reasons: Array = []
	task.failed.connect(func(reason: String) -> void: failed_reasons.append(reason))
	task.cancel()
	task._complete(null)
	assert_true(task.is_done())
	assert_true(task.is_cancelled())
	assert_false(task.is_failed())
	assert_eq(task.get_result(), null)
	assert_eq(task.get_stage(), "cancelled")
	assert_eq(task.get_failure_code(), DSLoadTask.Failure.CANCELLED)
	assert_true(failed_reasons.is_empty())


func test_runtime_retains_final_scene_prewarm_timings_and_bounds_records() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var tag := 900000001
	var entry := {
		"scene_path": "res://probe_scene.tscn",
		"tex_tag": 7,
		"prep_task_id": -1,
		"stage": 1,
		"stage_name": "scene",
		"last_stage": "scene",
		"last_progress": 0.5,
		"cancelled": false,
		"created_msec": 100,
		"textures_started_msec": 100,
		"textures_done_msec": 160,
		"scene_started_msec": 160,
		"scene_done_msec": -1,
	}
	var unknown_state: Dictionary = rt.call("get_scene_prewarm_state", tag)
	assert_false(bool(unknown_state.get("active", true)))
	assert_eq(float(unknown_state.get("timings", {}).get("textures_ms", -1.0)), 0.0)

	var prewarms: Dictionary = rt.get("_scene_prewarms")
	prewarms[tag] = entry
	rt.set("_scene_prewarms", prewarms)
	var live_state: Dictionary = rt.call("get_scene_prewarm_state", tag)
	assert_true(bool(live_state.get("active", false)))
	assert_true(live_state.has("timings"), "active state includes timings")
	assert_eq(float(live_state.get("timings", {}).get("textures_ms", -1.0)), 60.0, "active textures timing is computed")
	rt.call("_finish_scene_prewarm", tag, "res://probe_scene.tscn", null)
	var state: Dictionary = rt.call("get_scene_prewarm_state", tag)
	assert_false(bool(state.get("active", true)))
	assert_true(bool(state.get("complete", false)))
	assert_eq(String(state.get("scene_path", "")), "res://probe_scene.tscn")
	assert_true(state.has("timings"), "finished state includes final timings")
	var timings: Dictionary = state.get("timings", {})
	for key in TIMING_KEYS:
		assert_true(timings.has(key), "final timing has " + key)
		assert_gte(float(timings[key]), 0.0, "final " + key + " is non-negative")
	assert_eq(float(timings["textures_ms"]), 60.0)
	assert_eq(float(timings["queued_ms"]), 0.0)


func test_runtime_completed_scene_prewarm_records_are_bounded() -> void:
	var rt: Node = _runtime_node()
	assert_not_null(rt, "DSRuntime autoload present")
	if rt == null:
		return
	var limit: int = int(rt.MAX_COMPLETED_SCENE_PREWARM_RECORDS)
	var base := 900100000
	for i in range(limit + 3):
		rt.call("_remember_completed_scene_prewarm", base + i, {
			"scene_path": "res://probe_%d.tscn" % i,
			"complete": false,
			"cancelled": false,
			"tex_tag": 0,
			"timings": {
				"queued_ms": 0.0,
				"textures_ms": 0.0,
				"scene_ms": 0.0,
				"mount_ms": 0.0,
			},
		})
	var records: Dictionary = rt.get("_scene_prewarm_done")
	assert_true(records.size() <= limit, "completed record map stays bounded")
	assert_true(records.has(base + limit + 2), "latest completed record is retained")
	assert_false(records.has(base), "oldest completed record is pruned")


func test_diagnostics_exposes_observable_loader_split() -> void:
	var data: Dictionary = DSDiagnosticsSnapshot.build_data()
	var summary: Dictionary = data.get("summary", {})
	assert_true(summary.has("loader_hits"), "summary exposes loader_hits")
	assert_true(summary.has("double_loads"), "summary exposes double_loads")
	assert_eq(int(summary.get("prewarm_origin_served", 0)), -1, "prewarm_origin_served is marked unavailable")
	assert_true(summary.has("startup_total_ms"), "summary exposes startup_total_ms")
	assert_true(summary.has("zstd_support_tier"), "summary exposes zstd_support_tier")
	assert_true(summary.has("zstd_gpu_available"), "summary exposes zstd_gpu_available")
	assert_true(summary.has("codecs"), "summary exposes canonical codecs")
	assert_true(summary["codecs"] is Dictionary, "summary codecs is a dictionary")
	assert_true(summary.has("prewarm_skipped_unsupported_codec"), "summary exposes prewarm_skipped_unsupported_codec")
	var compact: String = DSDiagnosticsSnapshot.build_compact_report()
	assert_true(compact.find("double") != -1, "compact report shows double-load counts")
	var report: String = DSDiagnosticsSnapshot.build_report()
	assert_true(report.find("[7. Startup timings]") != -1, "report shows the startup timings section")
	assert_true(report.find("codec.gdeflate:") != -1, "report shows canonical gdeflate capability")
	assert_true(report.find("codec.zstd:") != -1, "report shows canonical zstd capability")
