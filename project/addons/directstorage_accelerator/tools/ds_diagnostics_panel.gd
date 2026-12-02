# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends VBoxContainer

## Reusable diagnostics UI panel. Hosted inside EditorDock on Godot 4.7+ or
## inside DSDiagnosticsDialog (Window) on older versions.

signal close_requested
signal dock_toggle_requested

const _MIB: float = 1048576.0
const _STATE_STYLES := {
	"ok": {
		"bg": Color(0.11, 0.19, 0.13, 0.95),
		"border": Color(0.32, 0.74, 0.42, 0.9),
	},
	"info": {
		"bg": Color(0.13, 0.15, 0.19, 0.95),
		"border": Color(0.38, 0.45, 0.56, 0.85),
	},
	"warn": {
		"bg": Color(0.20, 0.16, 0.09, 0.95),
		"border": Color(0.92, 0.68, 0.24, 0.95),
	},
	"error": {
		"bg": Color(0.22, 0.10, 0.11, 0.95),
		"border": Color(0.92, 0.34, 0.34, 0.95),
	},
}

@onready var _timestamp_label: Label = %TimestampLabel
@onready var _refresh_button: Button = %RefreshButton
@onready var _baseline_button: Button = %BaselineButton
@onready var _copy_button: Button = %CopyButton
@onready var _clear_error_button: Button = %ClearErrorButton
@onready var _dock_right_button: Button = %DockRightButton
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
@onready var _adapter_value_label: Label = %AdapterValueLabel
@onready var _versions_value_label: Label = %VersionsValueLabel
@onready var _drive_value_label: Label = %DriveValueLabel
@onready var _queue_value_label: Label = %QueueValueLabel
@onready var _frame_value_label: Label = %FrameValueLabel
@onready var _slices_value_label: Label = %SlicesValueLabel
@onready var _baseline_status_label: Label = %BaselineStatusLabel
@onready var _gpu_loads_value_label: Label = %GpuLoadsValueLabel
@onready var _cache_hits_value_label: Label = %CacheHitsValueLabel
@onready var _cpu_fallbacks_value_label: Label = %CpuFallbacksValueLabel
@onready var _report_label: RichTextLabel = %ReportLabel

var _raw_report: String = ""
var _last_data: Dictionary = {}
var _baseline: Dictionary = {}
var _show_close: bool = true
var _show_dock_right: bool = false
var _is_docked: bool = false


func _ready() -> void:
	_refresh_button.pressed.connect(refresh)
	_baseline_button.pressed.connect(_toggle_baseline)
	_copy_button.pressed.connect(_copy_report)
	_clear_error_button.pressed.connect(_clear_error)
	_dock_right_button.pressed.connect(func(): dock_toggle_requested.emit())
	_close_button.pressed.connect(func(): close_requested.emit())
	_dock_right_button.visible = _show_dock_right
	_close_button.visible = _show_close
	_sync_dock_button()
	if Engine.is_editor_hint():
		var editor_theme := EditorInterface.get_editor_theme()
		if editor_theme != null and editor_theme.has_font("output_source", "EditorFonts"):
			_report_label.add_theme_font_override("normal_font", editor_theme.get_font("output_source", "EditorFonts"))
	refresh()


func set_close_visible(show_close: bool) -> void:
	_show_close = show_close
	if is_node_ready():
		_close_button.visible = show_close


func set_dock_right_visible(show_dock_right: bool) -> void:
	_show_dock_right = show_dock_right
	if is_node_ready():
		_dock_right_button.visible = show_dock_right


func set_is_docked(docked: bool) -> void:
	_is_docked = docked
	if is_node_ready():
		_sync_dock_button()


func _sync_dock_button() -> void:
	if _is_docked:
		_dock_right_button.text = "Make Floating"
		_dock_right_button.tooltip_text = "Pop this panel out into a floating window"
	else:
		_dock_right_button.text = "Dock to Right"
		_dock_right_button.tooltip_text = "Dock this panel to the right editor sidebar"


func _unhandled_key_input(event: InputEvent) -> void:
	if not is_visible_in_tree():
		return
	var key := event as InputEventKey
	if key == null or not key.pressed or key.echo:
		return
	if key.keycode == KEY_F5 or (key.keycode == KEY_R and key.ctrl_pressed):
		refresh()
		get_viewport().set_input_as_handled()


func refresh() -> void:
	if not is_node_ready():
		return
	var data := DSDiagnosticsSnapshot.build_data(self)
	_last_data = data
	_timestamp_label.text = "Snapshot: %s" % Time.get_time_string_from_system()

	var status: Variant = data.get("status", {})
	var summary: Dictionary = data.get("summary", {})
	if status is Dictionary:
		_apply_status(status, summary)

	var warnings: Variant = data.get("warnings", PackedStringArray())
	if warnings is PackedStringArray:
		_apply_warnings(warnings, bool(summary.get("has_error", false)))

	var gauges: Variant = data.get("gauges", {})
	if gauges is Dictionary:
		_apply_gauges(gauges)

	_apply_summary(summary, gauges if gauges is Dictionary else {})

	_clear_error_button.disabled = not bool(summary.get("has_error", false))
	_raw_report = str(data.get("report", ""))
	_report_label.text = _format_report_bbcode(_raw_report)


func _apply_status(status: Dictionary, summary: Dictionary) -> void:
	_apply_chip(
		_backend_chip,
		_backend_label,
		str(status.get("backend", "unavailable")),
		str(status.get("backend_state", "info")),
		"Init status: %s" % str(summary.get("init_status_name", "UNKNOWN"))
	)
	_apply_chip(
		_gpu_chip,
		_gpu_label,
		str(status.get("gpu", "unavailable")),
		str(status.get("gpu_state", "info")),
		"DirectStorage GPU decompression state"
	)
	_apply_chip(
		_io_chip,
		_io_label,
		str(status.get("io", "unavailable")),
		str(status.get("io_state", "info")),
		"Storage I/O path for res://"
	)
	_apply_chip(
		_cache_chip,
		_cache_label,
		str(status.get("cache", "unavailable")),
		str(status.get("cache_state", "info")),
		"Resident texture cache usage"
	)


func _apply_chip(panel: PanelContainer, label: Label, text: String, state: String, tooltip: String) -> void:
	label.text = text
	panel.tooltip_text = tooltip
	_apply_panel_state(panel, state)


func _apply_panel_state(panel: PanelContainer, state: String) -> void:
	var palette: Dictionary = _STATE_STYLES.get(state, _STATE_STYLES["info"])
	var base := panel.get_theme_stylebox("panel")
	var style: StyleBoxFlat = base.duplicate() as StyleBoxFlat if base is StyleBoxFlat else StyleBoxFlat.new()
	style.bg_color = palette["bg"]
	style.border_color = palette["border"]
	panel.add_theme_stylebox_override("panel", style)


func _apply_warnings(warnings: PackedStringArray, has_error: bool) -> void:
	if warnings.is_empty():
		_warnings_label.text = "No issues detected"
		_apply_panel_state(_warnings_panel, "ok")
		return
	var lines := PackedStringArray()
	for warning in warnings:
		lines.append("- " + str(warning))
	_warnings_label.text = "\n".join(lines)
	_apply_panel_state(_warnings_panel, "error" if has_error else "warn")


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
		var pct := (float(cached_bytes) / float(max_vram)) * 100.0
		_cache_bytes_label.text = "Cache bytes: %s / %s (%.0f%%)" % [_fmt_mib(cached_bytes), _fmt_mib(max_vram), pct]

	var max_entries := int(gauges.get("max_entries", 0))
	var cached_count := int(gauges.get("cached_count", 0))
	if max_entries <= 0:
		_entry_count_bar.max_value = 1.0
		_entry_count_bar.value = 0.0
		_entry_count_label.text = "Cache entries: %d (no limit)" % cached_count
	else:
		_entry_count_bar.max_value = float(max_entries)
		_entry_count_bar.value = float(clampi(cached_count, 0, max_entries))
		var pct := (float(cached_count) / float(max_entries)) * 100.0
		_entry_count_label.text = "Cache entries: %d / %d (%.0f%%)" % [cached_count, max_entries, pct]


func _apply_summary(summary: Dictionary, gauges: Dictionary) -> void:
	var adapter := str(summary.get("adapter_name", "unavailable"))
	var vendor := str(summary.get("adapter_vendor", ""))
	var vram_mb := int(summary.get("dedicated_vram_mb", 0))
	var uma_tag := " | UMA" if bool(summary.get("is_uma", false)) else ""
	_adapter_value_label.text = "%s (%s, %d MiB VRAM%s)" % [adapter, vendor, vram_mb, uma_tag]

	var sdk_ver := str(summary.get("sdk_version", "unavailable"))
	var rt_ver := str(summary.get("runtime_version", "unavailable"))
	var rt_loaded := bool(summary.get("runtime_loaded", false))
	_versions_value_label.text = "SDK %s | Runtime %s (%s)" % [sdk_ver, rt_ver, "loaded" if rt_loaded else "not loaded"]

	var drive_name := str(summary.get("drive_name", ""))
	var bus := str(summary.get("drive_bus", "unknown"))
	var fs := str(summary.get("drive_fs", "unknown"))
	_drive_value_label.text = "%s (%s, %s)" % [drive_name if drive_name != "" else "N/A", bus, fs]

	_queue_value_label.text = "Depth %d (cap %d) | Staging %d MiB | %.1f MB/s" % [
		int(summary.get("queue_depth", 0)),
		int(summary.get("queue_capacity", 0)),
		int(summary.get("staging_mb", 0)),
		float(summary.get("throughput_mbps", 0.0)),
	]

	_frame_value_label.text = "During %.2f ms | Idle %.2f ms | %d window(s)" % [
		float(summary.get("frame_during_ms", 0.0)),
		float(summary.get("frame_before_ms", 0.0)),
		int(summary.get("frame_windows", 0)),
	]

	var slices: Dictionary = summary.get("slice_stats", {})
	if slices.is_empty():
		_slices_value_label.text = "DSRuntime unavailable"
	else:
		_slices_value_label.text = "warm: %d | mild: %d | heavy: %d (%s)" % [
			int(slices.get("warm", 0)),
			int(slices.get("mild", 0)),
			int(slices.get("heavy", 0)),
			str(slices.get("label", "")),
		]

	var gpu_loads := int(summary.get("gpu_loads", 0))
	var cache_hits := int(summary.get("cache_hits", 0))
	var fallback_total := int(summary.get("cpu_fallback_total", 0))
	var has_baseline := not _baseline.is_empty()
	_gpu_loads_value_label.text = _fmt_counter(gpu_loads, int(_baseline.get("gpu_loads", 0)), has_baseline)
	_cache_hits_value_label.text = _fmt_counter(cache_hits, int(_baseline.get("cache_hits", 0)), has_baseline)

	var fallback_text := _fmt_counter(fallback_total, int(_baseline.get("cpu_fallback_total", 0)), has_baseline)
	var fallbacks: Dictionary = summary.get("cpu_fallbacks", {})
	var reasons := PackedStringArray()
	for key in fallbacks.keys():
		if int(fallbacks[key]) > 0:
			reasons.append("%s: %d" % [str(key), int(fallbacks[key])])
	if not reasons.is_empty():
		fallback_text += " (" + ", ".join(reasons) + ")"
	_cpu_fallbacks_value_label.text = fallback_text

	if has_baseline:
		var delta_bytes := int(gauges.get("cache_bytes", 0)) - int(_baseline.get("cache_bytes", 0))
		_baseline_status_label.text = "Baseline @ %s (cache %+0.1f MiB)" % [
			str(_baseline.get("time", "")),
			float(delta_bytes) / _MIB,
		]
	else:
		_baseline_status_label.text = "No baseline marked"


func _fmt_counter(current: int, base: int, has_baseline: bool) -> String:
	if not has_baseline:
		return str(current)
	var delta := current - base
	return "%d (%+d)" % [current, delta]


func _toggle_baseline() -> void:
	if _last_data.is_empty():
		return
	if _baseline.is_empty():
		var summary: Dictionary = _last_data.get("summary", {})
		var gauges: Dictionary = _last_data.get("gauges", {})
		_baseline = {
			"time": Time.get_time_string_from_system(),
			"gpu_loads": int(summary.get("gpu_loads", 0)),
			"cache_hits": int(summary.get("cache_hits", 0)),
			"cpu_fallback_total": int(summary.get("cpu_fallback_total", 0)),
			"cache_bytes": int(gauges.get("cache_bytes", 0)),
		}
		_baseline_button.text = "Clear baseline"
	else:
		_baseline.clear()
		_baseline_button.text = "Mark baseline"
	_apply_summary(_last_data.get("summary", {}), _last_data.get("gauges", {}))


func _format_report_bbcode(raw: String) -> String:
	var out := PackedStringArray()
	for line in raw.split("\n"):
		var escaped := line.replace("[", "[lb]")
		if line.begins_with("[") and line.ends_with("]"):
			out.append("[b][color=#9ecbff]" + escaped + "[/color][/b]")
		elif line.begins_with("  note:") or line.begins_with("note:"):
			out.append("[color=#a6b0bd]" + escaped + "[/color]")
		else:
			out.append(escaped)
	return "\n".join(out)


func _fmt_mib(value: int) -> String:
	return "%.1f MiB" % (float(value) / _MIB)


func _copy_report() -> void:
	DisplayServer.clipboard_set(_raw_report)
	_copy_button.text = "Copied!"
	await get_tree().create_timer(1.5).timeout
	if is_instance_valid(self) and is_instance_valid(_copy_button):
		_copy_button.text = "Copy report"


func _clear_error() -> void:
	if Engine.has_singleton("DSErrorHandler"):
		var errors := Engine.get_singleton("DSErrorHandler")
		if errors != null and errors.has_method("clear_error"):
			errors.call("clear_error")
	refresh()
