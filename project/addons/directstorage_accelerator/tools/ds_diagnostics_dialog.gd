# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends Window

## Visual diagnostics window. Status chips and warnings come from the structured
## DSDiagnosticsSnapshot.build_data() view; the Details tab keeps the plain-text
## report so Copy report output is unchanged.

const _MIB: float = 1048576.0
const _OK_TINT: Color = Color(0.55, 1.0, 0.6)
const _WARN_TINT: Color = Color(1.0, 0.78, 0.40)

@onready var _refresh_button: Button = %RefreshButton
@onready var _copy_button: Button = %CopyButton
@onready var _clear_error_button: Button = %ClearErrorButton
@onready var _close_button: Button = %CloseButton
@onready var _backend_chip: PanelContainer = %BackendChip
@onready var _backend_label: Label = %BackendLabel
@onready var _gpu_chip: PanelContainer = %GpuChip
@onready var _gpu_label: Label = %GpuLabel
@onready var _io_chip: PanelContainer = %IoChip
@onready var _io_label: Label = %IoLabel
@onready var _cache_chip: PanelContainer = %CacheChip
@onready var _cache_label: Label = %CacheLabel
@onready var _warnings_panel: PanelContainer = %WarningsPanel
@onready var _warnings_label: Label = %WarningsLabel
@onready var _cache_bytes_bar: ProgressBar = %CacheBytesBar
@onready var _cache_bytes_label: Label = %CacheBytesLabel
@onready var _entry_count_bar: ProgressBar = %EntryCountBar
@onready var _entry_count_label: Label = %EntryCountLabel
@onready var _report_label: RichTextLabel = %ReportLabel


func _ready() -> void:
	close_requested.connect(hide)
	_refresh_button.pressed.connect(_refresh)
	_copy_button.pressed.connect(_copy_report)
	_clear_error_button.pressed.connect(_clear_error)
	_close_button.pressed.connect(hide)


func open() -> void:
	# A Window root becomes ready on the next frame after add_child().
	if not is_node_ready():
		await ready
	_refresh()
	popup_centered()


func _refresh() -> void:
	var data := DSDiagnosticsSnapshot.build_data(self)
	var status: Variant = data.get("status", {})
	if status is Dictionary:
		_apply_status(status)
	var warnings: Variant = data.get("warnings", PackedStringArray())
	if warnings is PackedStringArray:
		_apply_warnings(warnings)
	var gauges: Variant = data.get("gauges", {})
	if gauges is Dictionary:
		_apply_gauges(gauges)
	_report_label.text = str(data.get("report", ""))


func _apply_status(status: Dictionary) -> void:
	_apply_chip(_backend_chip, _backend_label, str(status.get("backend", "unavailable")), bool(status.get("backend_ok", false)))
	_apply_chip(_gpu_chip, _gpu_label, str(status.get("gpu", "unavailable")), bool(status.get("gpu_ok", false)))
	_apply_chip(_io_chip, _io_label, str(status.get("io", "unavailable")), bool(status.get("io_ok", false)))
	_apply_chip(_cache_chip, _cache_label, str(status.get("cache", "unavailable")), bool(status.get("cache_ok", false)))


func _apply_chip(panel: PanelContainer, label: Label, text: String, ok: bool) -> void:
	label.text = text
	panel.modulate = _OK_TINT if ok else _WARN_TINT


func _apply_warnings(warnings: PackedStringArray) -> void:
	if warnings.is_empty():
		_warnings_label.text = "No issues detected"
		_warnings_panel.modulate = _OK_TINT
		return
	var text := ""
	for warning in warnings:
		text += "- " + str(warning) + "\n"
	_warnings_label.text = text
	_warnings_panel.modulate = _WARN_TINT


func _apply_gauges(gauges: Dictionary) -> void:
	var max_vram := int(gauges.get("max_vram_bytes", 0))
	var cached_bytes := int(gauges.get("cache_bytes", 0))
	if max_vram <= 0:
		_cache_bytes_bar.max_value = 1.0
		_cache_bytes_bar.value = 0.0
		_cache_bytes_label.text = "Cache bytes: %s (no byte budget)" % _fmt_mib(cached_bytes)
	else:
		_cache_bytes_bar.max_value = float(max_vram)
		_cache_bytes_bar.value = float(clampi(cached_bytes, 0, max_vram))
		_cache_bytes_label.text = "Cache bytes: %s / %s" % [_fmt_mib(cached_bytes), _fmt_mib(max_vram)]

	var max_entries := int(gauges.get("max_entries", 0))
	var cached_count := int(gauges.get("cached_count", 0))
	if max_entries <= 0:
		_entry_count_bar.max_value = 1.0
		_entry_count_bar.value = 0.0
		_entry_count_label.text = "Cache entries: %d (no limit)" % cached_count
	else:
		_entry_count_bar.max_value = float(max_entries)
		_entry_count_bar.value = float(clampi(cached_count, 0, max_entries))
		_entry_count_label.text = "Cache entries: %d / %d" % [cached_count, max_entries]


func _fmt_mib(value: int) -> String:
	return "%.1f MiB" % (float(value) / _MIB)


func _copy_report() -> void:
	DisplayServer.clipboard_set(_report_label.text)


func _clear_error() -> void:
	if Engine.has_singleton("DSErrorHandler"):
		var errors := Engine.get_singleton("DSErrorHandler")
		if errors != null and errors.has_method("clear_error"):
			errors.call("clear_error")
	_refresh()
