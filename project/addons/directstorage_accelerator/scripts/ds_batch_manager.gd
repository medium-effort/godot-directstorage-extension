# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MIT
#
# Licensed under the MIT License. See LICENSE-MIT in the repository/addon root.

extends Node

## DirectStorage Legacy Compatibility Shim
##
## Author: MediumEffort
## Description: Backward-compatible name and UID (uid://c3w3tb6oorh1f) for
## projects or scripts that still query /root/DSBatchManager. This node no longer
## inherits DSRuntime: forwarding keeps one authoritative native-backed runtime,
## so no AIMD, capability or task state is duplicated on the alias. DSRuntime
## creates this node in-tree when the legacy name is queried.

signal prewarm_progress(tag: int, done: int, total: int)
signal prewarm_finished(tag: int)
signal scene_prewarm_progress(scene_tag: int, stage: String, progress: float)
signal scene_prewarm_finished(scene_tag: int, scene_path: String, packed: PackedScene)
signal streaming_pressure_changed(label: String, ema_ms: float)

var _target: Node = null


func _ready() -> void:
	# The alias never runs the coordinator; DSRuntime already does.
	set_process(false)
	_target = _resolve_target()
	if _target == null:
		return
	_target.prewarm_progress.connect(_on_prewarm_progress)
	_target.prewarm_finished.connect(_on_prewarm_finished)
	_target.scene_prewarm_progress.connect(_on_scene_prewarm_progress)
	_target.scene_prewarm_finished.connect(_on_scene_prewarm_finished)
	_target.streaming_pressure_changed.connect(_on_streaming_pressure_changed)


func _exit_tree() -> void:
	if _target == null:
		return
	if _target.prewarm_progress.is_connected(_on_prewarm_progress):
		_target.prewarm_progress.disconnect(_on_prewarm_progress)
	if _target.prewarm_finished.is_connected(_on_prewarm_finished):
		_target.prewarm_finished.disconnect(_on_prewarm_finished)
	if _target.scene_prewarm_progress.is_connected(_on_scene_prewarm_progress):
		_target.scene_prewarm_progress.disconnect(_on_scene_prewarm_progress)
	if _target.scene_prewarm_finished.is_connected(_on_scene_prewarm_finished):
		_target.scene_prewarm_finished.disconnect(_on_scene_prewarm_finished)
	if _target.streaming_pressure_changed.is_connected(_on_streaming_pressure_changed):
		_target.streaming_pressure_changed.disconnect(_on_streaming_pressure_changed)


func _resolve_target() -> Node:
	if name == "DSRuntime":
		return null
	var tree := get_tree()
	if tree == null or tree.root == null:
		return null
	var primary: Node = tree.root.get_node_or_null("DSRuntime")
	if primary != null and primary != self:
		return primary
	return null


func _target_node() -> Node:
	if _target == null:
		_target = _resolve_target()
	return _target


func _forward(p_method: StringName, p_args: Array = []) -> Variant:
	var target := _target_node()
	if target == null:
		return null
	return target.callv(p_method, p_args)


func _get(p_property: StringName) -> Variant:
	var target := _target_node()
	if target == null:
		return null
	return target.get(p_property)


func _set(p_property: StringName, p_value: Variant) -> bool:
	var target := _target_node()
	if target == null:
		return false
	target.set(p_property, p_value)
	return true


func _on_prewarm_progress(tag: int, done: int, total: int) -> void:
	prewarm_progress.emit(tag, done, total)


func _on_prewarm_finished(tag: int) -> void:
	prewarm_finished.emit(tag)


func _on_scene_prewarm_progress(scene_tag: int, stage: String, progress: float) -> void:
	scene_prewarm_progress.emit(scene_tag, stage, progress)


func _on_scene_prewarm_finished(scene_tag: int, scene_path: String, packed: PackedScene) -> void:
	scene_prewarm_finished.emit(scene_tag, scene_path, packed)


func _on_streaming_pressure_changed(label: String, ema_ms: float) -> void:
	streaming_pressure_changed.emit(label, ema_ms)


func track_prewarm(tag: int) -> void:
	_forward("track_prewarm", [tag])


func untrack_prewarm(tag: int) -> void:
	_forward("untrack_prewarm", [tag])


func is_tracking_prewarm(tag: int) -> bool:
	return bool(_forward("is_tracking_prewarm", [tag]))


func set_slice_debug(enabled: bool) -> void:
	_forward("set_slice_debug", [enabled])


func reset_slice_stats() -> void:
	_forward("reset_slice_stats")


func get_slice_stats() -> Dictionary:
	return _forward("get_slice_stats")


func get_streaming_health() -> Dictionary:
	return _forward("get_streaming_health")


func get_streaming_profile() -> int:
	return int(_forward("get_streaming_profile"))


func set_pacing_config(config: Dictionary) -> void:
	_forward("set_pacing_config", [config])


func get_pacing_config() -> Dictionary:
	return _forward("get_pacing_config")


func apply_streaming_profile(profile: int) -> void:
	_forward("apply_streaming_profile", [profile])


func set_background_pacing(enabled: bool) -> void:
	_forward("set_background_pacing", [enabled])


func is_background_pacing() -> bool:
	return bool(_forward("is_background_pacing"))


func start_scene_prewarm(scene_path: String, deps: PackedStringArray = PackedStringArray(), chunk_size: int = 16, prefer_gpu: bool = true, max_chunk_bytes: int = 0, precollected_deps: PackedStringArray = PackedStringArray()) -> int:
	return int(_forward("start_scene_prewarm", [scene_path, deps, chunk_size, prefer_gpu, max_chunk_bytes, precollected_deps]))


func cancel_scene_prewarm(scene_tag: int) -> void:
	_forward("cancel_scene_prewarm", [scene_tag])
