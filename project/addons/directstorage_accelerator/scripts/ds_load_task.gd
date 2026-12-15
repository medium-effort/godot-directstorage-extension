# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MIT
#
# Licensed under the MIT License. See LICENSE-MIT in the repository/addon root.

class_name DSLoadTask
extends RefCounted

## Handle for an asynchronous load started by [method DSGD.request_load].
##
## Owns per-request [signal progress] and [signal finished] signals so callers
## can monitor or await a specific load and cancel it cleanly via [method cancel].
## A null result is never ambiguous: read [method get_error] and
## [method get_failure_code] after the task finishes to learn why.

## Emitted when the load stage or completion ratio advances.
signal progress(stage: String, ratio: float)

## Emitted once when the load finishes, is cancelled, or fails.
## [param resource] is [code]null[/code] on failure or cancellation.
signal finished(resource: Resource)

## Emitted before [signal finished] when a task fails without a resource.
signal failed(reason: String)

## Why a finished task produced a null result.
enum Failure {
	## No failure: the task produced a resource or is still running.
	NONE = 0,
	## [method cancel] was called.
	CANCELLED,
	## The path does not resolve to a resource (missing file or archive entry).
	NOT_FOUND,
	## The accelerated path and its fallback are both unavailable.
	UNAVAILABLE,
	## The path exists but the loader produced no resource.
	LOAD_FAILED,
	## The caller's timeout elapsed without progress.
	TIMEOUT,
}

var _path: String = ""
var _stage: String = "queued"
var _progress: float = 0.0
var _done: bool = false
var _cancelled: bool = false
var _result: Resource = null
var _cancel_cb: Callable = Callable()
var _prefer_gpu: bool = true
var _failure: Failure = Failure.NONE
var _error: String = ""
var _is_scene: bool = false
var _phase: String = "queued"
var _phase_tick_usec: int = 0
var _queued_ms: float = 0.0
var _textures_ms: float = 0.0
var _scene_ms: float = 0.0
var _mount_ms: float = 0.0
var _timing_finalized: bool = false


func _init(p_path: String = "") -> void:
	_path = p_path
	var ext: String = _path.get_extension().to_lower()
	_is_scene = ext == "tscn" or ext == "scn"
	_phase_tick_usec = Time.get_ticks_usec()


## Returns the resource path passed to [method DSGD.request_load].
func get_path() -> String:
	return _path


## Returns the current stage label ([code]"queued"[/code], [code]"textures"[/code],
## [code]"scene"[/code], [code]"loading"[/code], [code]"cancelling"[/code],
## [code]"done"[/code], [code]"failed"[/code], or [code]"cancelled"[/code]).
func get_stage() -> String:
	return _stage


## Returns the most recent normalized completion ratio in [code][0.0, 1.0][/code].
func get_progress() -> float:
	return _progress


## Returns [code]true[/code] once the task has finished, failed, or been cancelled.
func is_done() -> bool:
	return _done


## Returns [code]true[/code] if [method cancel] was called.
func is_cancelled() -> bool:
	return _cancelled


## Returns the loaded [Resource], or [code]null[/code] if still loading, failed, or cancelled.
func get_result() -> Resource:
	return _result


## Returns the failure code for a finished task. [constant Failure.NONE] when the
## task succeeded or is still running.
func get_failure_code() -> Failure:
	return _failure


## Returns a human-readable failure detail for a finished task, or an empty
## string when there is nothing to report. Empty on success.
func get_error() -> String:
	return _error


## Returns [code]true[/code] when the task finished without a resource and was
## not cancelled. Use [method get_failure_code] to distinguish the causes.
func is_failed() -> bool:
	return _done and not _cancelled and _result == null


## Returns phase timings in milliseconds: [code]queued_ms[/code],
## [code]textures_ms[/code], [code]scene_ms[/code], and [code]mount_ms[/code].
## Non-scene loads report all zeros. [code]mount_ms[/code] stays zero unless a
## caller measures mounting separately.
func get_timing_stats() -> Dictionary:
	if not _is_scene:
		return {
			"queued_ms": 0.0,
			"textures_ms": 0.0,
			"scene_ms": 0.0,
			"mount_ms": 0.0,
		}
	var queued := _queued_ms
	var textures := _textures_ms
	var scene := _scene_ms
	if not _timing_finalized and _phase != "done":
		var elapsed_ms: float = float(maxi(0, Time.get_ticks_usec() - _phase_tick_usec)) / 1000.0
		if _phase == "queued":
			queued += elapsed_ms
		elif _phase == "textures":
			textures += elapsed_ms
		elif _phase == "scene":
			scene += elapsed_ms
	return {
		"queued_ms": queued,
		"textures_ms": textures,
		"scene_ms": scene,
		"mount_ms": _mount_ms,
	}


## Returns the [method DSGD.get_debug_prefer_gpu] route active when this task was created.
func get_prefer_gpu() -> bool:
	return _prefer_gpu


## Cancels the underlying load and drains any background [ResourceLoader] state
## so strong references are not retained.
func cancel() -> void:
	if _done or _cancelled:
		return
	_cancelled = true
	_stage = "cancelling"
	if _cancel_cb.is_valid():
		_cancel_cb.call()


func _set_cancel_callback(cb: Callable) -> void:
	_cancel_cb = cb


func _set_prefer_gpu(prefer_gpu: bool) -> void:
	_prefer_gpu = prefer_gpu


func _advance_timing_phase(stage: String) -> void:
	if not _is_scene:
		return
	var now: int = Time.get_ticks_usec()
	var elapsed_ms: float = float(maxi(0, now - _phase_tick_usec)) / 1000.0
	if stage == "textures" and _phase == "queued":
		_queued_ms += elapsed_ms
		_phase = "textures"
		_phase_tick_usec = now
	elif stage == "scene" and _phase == "queued":
		_queued_ms += elapsed_ms
		_phase = "scene"
		_phase_tick_usec = now
	elif stage == "scene" and _phase == "textures":
		_textures_ms += elapsed_ms
		_phase = "scene"
		_phase_tick_usec = now


func _finalize_timing() -> void:
	if not _is_scene or _timing_finalized:
		return
	_timing_finalized = true
	var now: int = Time.get_ticks_usec()
	var elapsed_ms: float = float(maxi(0, now - _phase_tick_usec)) / 1000.0
	if _phase == "queued":
		_queued_ms += elapsed_ms
	elif _phase == "textures":
		_textures_ms += elapsed_ms
	elif _phase == "scene":
		_scene_ms += elapsed_ms
	_phase = "done"


func _set_progress(stage: String, ratio: float) -> void:
	if _done:
		return
	_advance_timing_phase(stage)
	_stage = stage
	_progress = clampf(ratio, 0.0, 1.0)
	progress.emit(_stage, _progress)


func _complete(resource: Resource, failure: Failure = Failure.NONE, message: String = "") -> void:
	if _done:
		return
	_finalize_timing()
	_done = true
	_cancel_cb = Callable()
	if _cancelled:
		_result = null
		_stage = "cancelled"
		_failure = Failure.CANCELLED
		_error = "cancelled"
		finished.emit(_result)
		return
	if resource != null:
		_result = resource
		_stage = "done"
		_progress = 1.0
		_failure = Failure.NONE
		_error = ""
		finished.emit(_result)
		return
	_result = null
	_stage = "failed"
	_failure = failure if failure != Failure.NONE else Failure.LOAD_FAILED
	_error = message if not message.is_empty() else "load failed for '%s'" % _path
	failed.emit(_error)
	finished.emit(_result)