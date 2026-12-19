# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MIT
#
# Licensed under the MIT License. See LICENSE-MIT in the repository/addon root.

class_name DSPrewarmTask
extends RefCounted

## Handle for an asynchronous texture prewarm started by [method DSGD.prewarm].
##
## Unlike [DSLoadTask], a prewarm produces no [Resource]: it only reports how
## many stream requests were enqueued and how many finished. [signal finished]
## carries the counts because a caller may connect after the task already
## completed (an empty, fully cached, or unavailable batch resolves synchronously).
## Always check [method is_done] before awaiting. When the task finishes with
## [code](0, 0)[/code], check [method is_failed] / [method get_error] to
## distinguish "nothing needed streaming" from an unavailable prewarm.

## Emitted when the completed/total request counts advance.
signal progress(done: int, total: int)

## Emitted once when every enqueued request is terminal, or on cancellation.
signal finished(completed: int, total: int, cancelled: bool)

var _progress: Vector2i = Vector2i.ZERO
var _done: bool = false
var _cancelled: bool = false
var _error: String = ""
var _cancel_cb: Callable = Callable()


## Returns [code]Vector2i(done, total)[/code]. [code](0, 0)[/code] with an empty
## [method get_error] means nothing needed streaming (empty input or every path
## was already resident). If prewarm could not be started, [method is_failed] is
## [code]true[/code] and [method get_error] explains why.
func get_progress() -> Vector2i:
	return _progress


## Returns [code]true[/code] once the task finished or was cancelled.
func is_done() -> bool:
	return _done


## Returns [code]true[/code] if [method cancel] was called.
func is_cancelled() -> bool:
	return _cancelled


## Returns [code]true[/code] if the prewarm could not be started and was not
## cancelled. Empty or already-cached batches are not failures.
func is_failed() -> bool:
	return _done and not _cancelled and not _error.is_empty()


## Returns a human-readable error message when [method is_failed] is
## [code]true[/code], or an empty string otherwise.
func get_error() -> String:
	return _error


## Cancels the underlying prewarm tag and completes this task. Requests already
## in flight are cancelled by the stream coordinator; this does not wait.
func cancel() -> void:
	if _done or _cancelled:
		return
	_cancelled = true
	if _cancel_cb.is_valid():
		_cancel_cb.call()


func _set_cancel_callback(cb: Callable) -> void:
	_cancel_cb = cb


func _set_progress(p_progress: Vector2i) -> void:
	if _done:
		return
	_progress = Vector2i(maxi(0, p_progress.x), maxi(0, p_progress.y))
	progress.emit(_progress.x, _progress.y)


func _complete(p_error: String = "") -> void:
	if _done:
		return
	_done = true
	_cancel_cb = Callable()
	if not _cancelled and not p_error.is_empty():
		_error = p_error
	finished.emit(_progress.x, _progress.y, _cancelled)
