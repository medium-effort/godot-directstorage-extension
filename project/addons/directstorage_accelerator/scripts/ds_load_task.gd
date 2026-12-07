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

## Emitted when the load stage or completion ratio advances.
signal progress(stage: String, ratio: float)

## Emitted once when the load finishes, is cancelled, or fails.
## [param resource] is [code]null[/code] on failure or cancellation.
signal finished(resource: Resource)

var _path: String = ""
var _stage: String = "queued"
var _progress: float = 0.0
var _done: bool = false
var _cancelled: bool = false
var _result: Resource = null
var _cancel_cb: Callable = Callable()
var _prefer_gpu: bool = true


func _init(p_path: String = "") -> void:
	_path = p_path


## Returns the resource path passed to [method DSGD.request_load].
func get_path() -> String:
	return _path


## Returns the current stage label ([code]"queued"[/code], [code]"textures"[/code],
## [code]"scene"[/code], [code]"loading"[/code], [code]"cancelling"[/code], or [code]"done"[/code]).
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


func _set_progress(stage: String, ratio: float) -> void:
	if _done:
		return
	_stage = stage
	_progress = clampf(ratio, 0.0, 1.0)
	progress.emit(_stage, _progress)


func _complete(resource: Resource) -> void:
	if _done:
		return
	_done = true
	_result = null if _cancelled else resource
	_stage = "cancelled" if _cancelled else "done"
	_progress = 1.0 if _result != null else _progress
	_cancel_cb = Callable()
	finished.emit(_result)
