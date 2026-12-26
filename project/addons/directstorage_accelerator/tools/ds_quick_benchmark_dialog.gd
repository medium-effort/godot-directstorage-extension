# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Starter code executed by the extension for the purposes of
# distributing the software.

@tool
extends Window

## Quick editor benchmark for codec decompression routes, opened from
## Project > Tools > dsgd Tools... (DirectStorage) > Quick Codec Benchmark...
##
## Thin UI over DSContext's native benchmark probe: collects options, polls
## one iteration per frame, renders native legs and recommendations without
## recomputing margin rules, and copies/saves the native result. It never
## changes routing, caches, or project settings.

signal target_dir_changed(dir: String)

const LOG_PREFIX: String = "[dsgd Extension] "
const DIALOG_SIZE := Vector2i(1200, 830)
const DEFAULT_TEMP_DIR: String = "res://.godot/dsgd"
const CODEC_ORDER: Array[String] = ["none", "gdeflate", "zstd"]
const TREE_HEADERS: Array[String] = [
	"Codec / Route", "Tier", "Stored (Ratio)", "Median (ms)", "Range (ms)", "MiB/s", "Status", "Note",
]
const TREE_COL_WIDTHS: Array[int] = [215, 96, 118, 98, 128, 86, 68, 180]
const REPORT_TITLES: Array[String] = [
	"Codec", "Route", "Tier", "Payload (MiB)", "Median (ms)", "Range (ms)", "MiB/s", "Status", "Note",
]
const DEFAULT_DETAIL_NOTE: String = "Caveat: DS CPU decompresses on CPU threads; by default its timing includes CPU-side chunk stitching and RenderingDevice::texture_update() submission (not a GPU DMA completion fence). SF CPU is an isolated FallbackBackend using buffered OS page-cached reads. DS GPU writes directly to VRAM (Texture2DRD). Zstd tier 2 (GPU_FALLBACK) can be slower than DS CPU on older GPUs."

const _STATE_STYLES := {
	"ok": {
		"bg": Color(0.11, 0.19, 0.13, 0.95),
		"border": Color(0.32, 0.74, 0.42, 0.9),
	},
	"info": {
		"bg": Color(0.13, 0.15, 0.19, 0.95),
		"border": Color(0.36, 0.44, 0.56, 0.85),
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

const COLOR_OK := Color(0.50, 0.92, 0.62)
const COLOR_INFO := Color(0.66, 0.82, 1.0)
const COLOR_WARN := Color(0.95, 0.76, 0.34)
const COLOR_ERROR := Color(0.96, 0.48, 0.48)
const COLOR_MUTED := Color(0.65, 0.70, 0.76)
const COLOR_GROUP_BG := Color(0.15, 0.17, 0.21, 0.9)
const COLOR_GROUP_TEXT := Color(0.86, 0.90, 0.96)
const COLOR_WINNER_BG := Color(0.11, 0.20, 0.14, 0.65)

@onready var _cpu_chip: PanelContainer = %CpuChip
@onready var _cpu_label: Label = %CpuLabel
@onready var _gpu_chip: PanelContainer = %GpuChip
@onready var _gpu_label: Label = %GpuLabel
@onready var _runtime_chip: PanelContainer = %RuntimeChip
@onready var _runtime_label: Label = %RuntimeLabel
@onready var _codecs_chip: PanelContainer = %CodecsChip
@onready var _codecs_label: Label = %CodecsLabel

@onready var _path_edit: LineEdit = %PathEdit
@onready var _browse_button: Button = %BrowseButton
@onready var _reset_path_button: Button = %ResetPathButton
@onready var _drive_chip: PanelContainer = %DriveChip
@onready var _drive_chip_label: Label = %DriveChipLabel
@onready var _drive_banner: PanelContainer = %DriveBanner
@onready var _drive_warn_label: Label = %DriveWarnLabel
@onready var _workload_option: OptionButton = %WorkloadOption
@onready var _fallback_check: CheckBox = %FallbackCheck
@onready var _per_codec_bars_check: CheckBox = %PerCodecBarsCheck
@onready var _include_vram_upload_check: CheckBox = %IncludeVramUploadCheck

@onready var _progress_bar: ProgressBar = %ProgressBar
@onready var _status_label: Label = %StatusLabel
@onready var _step_label: Label = %StepLabel

@onready var _results_tree: Tree = %ResultsTree
@onready var _empty_state_label: Label = %EmptyStateLabel
@onready var _detail_note_label: Label = %DetailNoteLabel

@onready var _run_button: Button = %RunButton
@onready var _cancel_button: Button = %CancelButton
@onready var _copy_button: Button = %CopyButton
@onready var _save_button: Button = %SaveButton
@onready var _close_button: Button = %CloseButton

var _summary_cards: Dictionary = {}
var _group_items: Dictionary = {}
var _leg_items: Dictionary = {}
var _leg_notes: Dictionary = {}
var _mono_font: Font = null
var _job_id: int = 0
var _running: bool = false
var _cancel_requested: bool = false
var _results: Dictionary = {}
var _file_dialog: EditorFileDialog = null
var _save_dialog: EditorFileDialog = null


func _ready() -> void:
	close_requested.connect(_on_close_requested)
	_run_button.pressed.connect(_on_run_pressed)
	_cancel_button.pressed.connect(_on_cancel_pressed)
	_copy_button.pressed.connect(_on_copy_pressed)
	_save_button.pressed.connect(_on_save_pressed)
	_close_button.pressed.connect(_on_close_requested)
	_browse_button.pressed.connect(_on_browse_pressed)
	_reset_path_button.pressed.connect(_on_reset_path_pressed)
	_path_edit.text_submitted.connect(_on_path_submitted)
	_path_edit.focus_exited.connect(_on_path_focus_exited)
	_results_tree.item_selected.connect(_on_tree_item_selected)
	_results_tree.nothing_selected.connect(_on_tree_nothing_selected)
	_per_codec_bars_check.toggled.connect(_on_bar_scale_toggled)

	_path_edit.text = DEFAULT_TEMP_DIR
	_path_edit.placeholder_text = DEFAULT_TEMP_DIR
	_reset_path_button.tooltip_text = "Reset temp folder to " + DEFAULT_TEMP_DIR
	_bind_summary_cards()
	if _workload_option.selected < 0 and _workload_option.item_count > 0:
		_workload_option.select(0)
	if Engine.is_editor_hint():
		var editor_theme := EditorInterface.get_editor_theme()
		if editor_theme != null and editor_theme.has_font("output_source", "EditorFonts"):
			_mono_font = editor_theme.get_font("output_source", "EditorFonts")
	_setup_tree()
	_progress_bar.value = 0.0
	_reset_summary_cards()
	_set_running_ui(false)
	set_process(false)


func _bind_summary_cards() -> void:
	_summary_cards = {
		"none": {
			"card": %SummaryRawCard,
			"tier": %SummaryRawTier,
			"verdict": %SummaryRawVerdict,
			"bars": %SummaryRawBars,
			"gpu_bar": %SummaryRawGpuBar,
			"gpu_val": %SummaryRawGpuVal,
			"ram_bar": %SummaryRawRamBar,
			"ram_val": %SummaryRawRamVal,
			"fb_row": %SummaryRawFbRow,
			"fb_bar": %SummaryRawFbBar,
			"fb_val": %SummaryRawFbVal,
			"hint": %SummaryRawHint,
		},
		"gdeflate": {
			"card": %SummaryGDeflateCard,
			"tier": %SummaryGDeflateTier,
			"verdict": %SummaryGDeflateVerdict,
			"bars": %SummaryGDeflateBars,
			"gpu_bar": %SummaryGDeflateGpuBar,
			"gpu_val": %SummaryGDeflateGpuVal,
			"ram_bar": %SummaryGDeflateRamBar,
			"ram_val": %SummaryGDeflateRamVal,
			"fb_row": %SummaryGDeflateFbRow,
			"fb_bar": %SummaryGDeflateFbBar,
			"fb_val": %SummaryGDeflateFbVal,
			"hint": %SummaryGDeflateHint,
		},
		"zstd": {
			"card": %SummaryZstdCard,
			"tier": %SummaryZstdTier,
			"verdict": %SummaryZstdVerdict,
			"bars": %SummaryZstdBars,
			"gpu_bar": %SummaryZstdGpuBar,
			"gpu_val": %SummaryZstdGpuVal,
			"ram_bar": %SummaryZstdRamBar,
			"ram_val": %SummaryZstdRamVal,
			"fb_row": %SummaryZstdFbRow,
			"fb_bar": %SummaryZstdFbBar,
			"fb_val": %SummaryZstdFbVal,
			"hint": %SummaryZstdHint,
		},
	}


func open(initial_dir: String = "") -> void:
	if not is_node_ready():
		await ready
	_apply_dialog_size()
	var dir_to_use := initial_dir.strip_edges()
	_path_edit.text = DEFAULT_TEMP_DIR if dir_to_use.is_empty() else dir_to_use
	if _workload_option.selected < 0 and _workload_option.item_count > 0:
		_workload_option.select(0)
	_refresh_header()
	_update_drive_warning()
	_update_reset_button()
	show()
	call_deferred("_center_in_editor")


func _exit_tree() -> void:
	_cancel_native_job()


func _unhandled_key_input(event: InputEvent) -> void:
	if not visible:
		return
	var key := event as InputEventKey
	if key == null or not key.pressed or key.echo:
		return
	if key.keycode == KEY_ESCAPE:
		_on_close_requested()
		get_viewport().set_input_as_handled()


# --- Native probe plumbing -------------------------------------------------

func _context() -> Variant:
	return Engine.get_singleton("DSContext") if Engine.has_singleton("DSContext") else null


func _on_run_pressed() -> void:
	if _running:
		return
	var ctx: Variant = _context()
	if ctx == null:
		_status_label.text = "DSContext singleton is unavailable."
		return
	if bool(ctx.call("has_stream_pending")):
		_status_label.text = "Busy: streaming/prewarm work is in flight. Try again when idle."
		return
	_cancel_requested = false
	var selected_dir := _selected_dir()
	target_dir_changed.emit(selected_dir)
	_update_drive_warning()
	_update_reset_button()
	var thorough := _workload_option.selected == 1
	var options := {
		"target_dir": selected_dir,
		"payload_mb": 64 if thorough else 16,
		"iterations": 3,
		"include_fallback": _fallback_check.button_pressed,
		"include_vram_upload": _include_vram_upload_check.button_pressed,
	}
	_clear_results_view()
	_status_label.text = "Preparing fixtures (first run settles fresh writes for 2-5 s)..."
	_step_label.text = "Starting"
	_progress_bar.value = 0.0
	# Defer so the status above renders before native fixture setup runs.
	call_deferred("_begin_job", ctx, options)


func _begin_job(ctx: Variant, options: Dictionary) -> void:
	if not is_instance_valid(ctx):
		return
	_job_id = int(ctx.call("start_codec_benchmark", options))
	if _job_id <= 0:
		_status_label.text = "Benchmark unavailable or busy (in-flight requests, another job, or stream work)."
		_step_label.text = "Blocked"
		_set_running_ui(false)
		return
	_results = {}
	_running = true
	set_process(true)
	_status_label.text = "Running..."
	_set_running_ui(true)
	_poll_once()


func _process(_delta: float) -> void:
	if _running:
		_poll_once()


func _poll_once() -> void:
	var ctx: Variant = _context()
	if ctx == null or _job_id <= 0:
		_finish_ui("DSContext unavailable.", "Error")
		return
	var snapshot: Dictionary = ctx.call("poll_codec_benchmark", _job_id)
	apply_snapshot(snapshot)
	var status := str(snapshot.get("status", "unknown"))
	if status == "done":
		_finish_ui("Complete. Copy Report or Save JSON to share.", "Done")
	elif status == "cancelled":
		_finish_ui("Cancelled. Temporary fixtures removed.", "Cancelled")
	elif status == "running":
		var current_leg := str(snapshot.get("current_leg", ""))
		if _cancel_requested:
			_status_label.text = "Cancelling (draining in-flight work)..."
		else:
			_status_label.text = ("Running: " + current_leg) if not current_leg.is_empty() else "Running..."
	else:
		_finish_ui("Benchmark ended unexpectedly (status: " + status + ").", "Error")


func apply_snapshot(snapshot: Dictionary) -> void:
	_results = snapshot
	var progress := clampf(float(snapshot.get("progress", 0.0)), 0.0, 1.0)
	_progress_bar.value = progress * 100.0
	var legs: Array = snapshot.get("legs", []) as Array
	var done_count := 0
	for leg_value in legs:
		var leg: Dictionary = leg_value
		var st := str(leg.get("status", ""))
		if st == "done" or st == "skipped" or st == "failed":
			done_count += 1
	if str(snapshot.get("status", "")) == "running" and not legs.is_empty():
		_step_label.text = "%d / %d legs" % [done_count, legs.size()]
	_update_results_tree(legs, snapshot.get("recommendations", {}) as Dictionary)
	_update_summary_cards(snapshot)


func _on_cancel_pressed() -> void:
	_cancel_native_job()
	_poll_once()


func _cancel_native_job() -> void:
	if _job_id <= 0 or not _running:
		return
	var ctx: Variant = _context()
	if ctx != null:
		_cancel_requested = true
		ctx.call("cancel_codec_benchmark", _job_id)


func _finish_ui(message: String, step_text: String) -> void:
	_running = false
	_cancel_requested = false
	set_process(false)
	_status_label.text = message
	_step_label.text = step_text
	_set_running_ui(false)


func _set_running_ui(running: bool) -> void:
	_run_button.disabled = running
	_browse_button.disabled = running
	_path_edit.editable = not running
	_workload_option.disabled = running
	_fallback_check.disabled = running
	_include_vram_upload_check.disabled = running
	_cancel_button.disabled = not running
	_update_reset_button()
	var has_results := not _results.is_empty() and String(_results.get("status", "")) == "done"
	_copy_button.disabled = not has_results
	_save_button.disabled = not has_results


func _update_reset_button() -> void:
	_reset_path_button.disabled = _running or _selected_dir() == DEFAULT_TEMP_DIR


func _on_close_requested() -> void:
	if _running:
		_cancel_native_job()
	hide()


# --- Header chips / drive status -------------------------------------------

func _selected_dir() -> String:
	var text := _path_edit.text.strip_edges()
	return DEFAULT_TEMP_DIR if text.is_empty() else text


func _apply_panel_state(panel: PanelContainer, state: String) -> void:
	var palette: Dictionary = _STATE_STYLES.get(state, _STATE_STYLES["info"])
	var base := panel.get_theme_stylebox("panel")
	var style: StyleBoxFlat = base.duplicate() as StyleBoxFlat if base is StyleBoxFlat else StyleBoxFlat.new()
	style.bg_color = palette["bg"]
	style.border_color = palette["border"]
	panel.add_theme_stylebox_override("panel", style)


func _refresh_header() -> void:
	var raw_cpu := OS.get_processor_name()
	var threads := OS.get_processor_count()
	_cpu_label.text = "%s · %dT" % [short_cpu_name(raw_cpu), threads]
	_cpu_chip.tooltip_text = wrap_tooltip("%s (%d logical threads)" % [raw_cpu, threads])
	_apply_panel_state(_cpu_chip, "info")

	var ctx: Variant = _context()
	if ctx == null:
		_gpu_label.text = "Unavailable"
		_gpu_chip.tooltip_text = "DSContext singleton is unavailable."
		_apply_panel_state(_gpu_chip, "error")
		_runtime_label.text = "Unavailable"
		_runtime_chip.tooltip_text = "DSContext singleton is unavailable."
		_apply_panel_state(_runtime_chip, "error")
		_codecs_label.text = "Unavailable"
		_codecs_chip.tooltip_text = "DSContext singleton is unavailable."
		_apply_panel_state(_codecs_chip, "error")
		return

	var report: Dictionary = ctx.call("get_capability_report")
	var adapter := str(report.get("adapter_name", "unknown"))
	var vendor := str(report.get("adapter_vendor", "unknown"))
	var vram_mb := int(report.get("dedicated_vram_mb", 0))
	var shared_mb := int(report.get("shared_system_mb", 0))
	var is_uma := bool(report.get("is_uma", false))
	var uma_tag := " · UMA" if is_uma else ""
	_gpu_label.text = "%s · %s%s" % [short_gpu_name(adapter), format_vram_mb(vram_mb), uma_tag]
	_gpu_chip.tooltip_text = wrap_tooltip("%s (%s)\nDedicated VRAM: %d MiB | Shared: %d MiB | UMA: %s" % [
		adapter, vendor, vram_mb, shared_mb, str(is_uma),
	])
	_apply_panel_state(_gpu_chip, "warn" if bool(report.get("software_adapter", false)) else "info")

	var backend := str(report.get("active_backend", "unknown"))
	var rt_ver := str(report.get("runtime_version", "Unavailable"))
	var sdk_ver := str(report.get("directstorage_version", "Unavailable"))
	if rt_ver != "Unavailable" and not rt_ver.is_empty():
		_runtime_label.text = "DirectStorage " + rt_ver
	else:
		_runtime_label.text = backend
	_runtime_chip.tooltip_text = wrap_tooltip("Backend: %s\nDirectStorage runtime: %s | SDK: %s" % [backend, rt_ver, sdk_ver])
	var rt_state := "ok" if backend == "Win32DirectStorage" else ("warn" if backend == "SoftwareFallback" else "error")
	_apply_panel_state(_runtime_chip, rt_state)

	var codecs: Dictionary = report.get("codecs", {})
	var gd: Dictionary = codecs.get("gdeflate", {})
	var zs: Dictionary = codecs.get("zstd", {})
	var gd_tier := int(gd.get("tier", 0))
	var zs_tier := int(zs.get("tier", 0))
	_codecs_label.text = "GDeflate T%d · Zstd T%d" % [gd_tier, zs_tier]
	_codecs_chip.tooltip_text = wrap_tooltip("GDeflate: tier %d (%s, queue %s)\nZstd: tier %d (%s, queue %s)" % [
		gd_tier, str(gd.get("label", "?")), str(gd.get("queue_type", "?")),
		zs_tier, str(zs.get("label", "?")), str(zs.get("queue_type", "?")),
	])
	var codec_state := "ok"
	if gd_tier < 2 and zs_tier < 2:
		codec_state = "error"
	elif zs_tier == 2 or gd_tier < 3:
		codec_state = "warn"
	_apply_panel_state(_codecs_chip, codec_state)

	_update_summary_tier_label("gdeflate", gd_tier)
	_update_summary_tier_label("zstd", zs_tier)


func _update_summary_tier_label(codec: String, tier: int) -> void:
	if not _summary_cards.has(codec):
		return
	var card_refs: Dictionary = _summary_cards[codec]
	var tier_label: Label = card_refs["tier"]
	tier_label.text = format_tier_short(tier)
	if codec == "zstd" and tier == 2:
		tier_label.add_theme_color_override("font_color", COLOR_WARN)
	elif tier >= 3:
		tier_label.add_theme_color_override("font_color", COLOR_OK)
	else:
		tier_label.add_theme_color_override("font_color", COLOR_MUTED)


func _update_drive_warning() -> void:
	var selected := _selected_dir()
	var needs_gdignore := false
	if selected.begins_with("res://") and not selected.begins_with("res://.godot/"):
		var ignore_path := selected.path_join(".gdignore")
		needs_gdignore = not DirAccess.dir_exists_absolute(selected) or not FileAccess.file_exists(ignore_path)
	var ctx: Variant = _context()
	var drive: Dictionary = ctx.call("get_drive_info", selected) if ctx != null else {}
	var summary := format_drive_summary(drive, needs_gdignore)
	_drive_chip_label.text = String(summary["chip_text"])
	_drive_chip.tooltip_text = wrap_tooltip(String(summary["tooltip"]))
	_apply_panel_state(_drive_chip, String(summary["state"]))
	var warning := String(summary["warning"])
	if warning.is_empty():
		_drive_banner.visible = false
		_drive_warn_label.text = ""
	else:
		_drive_warn_label.text = warning
		_drive_banner.visible = true
		_apply_panel_state(_drive_banner, "error" if String(summary["state"]) == "error" else "warn")


func _on_path_submitted(_text: String) -> void:
	_commit_target_dir(_selected_dir())


func _on_path_focus_exited() -> void:
	_commit_target_dir(_selected_dir())


func _on_dir_selected(dir: String) -> void:
	_path_edit.text = dir
	_commit_target_dir(dir)


func _on_reset_path_pressed() -> void:
	_path_edit.text = DEFAULT_TEMP_DIR
	_commit_target_dir(DEFAULT_TEMP_DIR)


func _commit_target_dir(dir: String) -> void:
	var normalized := DEFAULT_TEMP_DIR if dir.strip_edges().is_empty() else dir.strip_edges()
	target_dir_changed.emit(normalized)
	_update_drive_warning()
	_update_reset_button()


func _on_browse_pressed() -> void:
	if _file_dialog == null:
		_file_dialog = EditorFileDialog.new()
		_file_dialog.file_mode = EditorFileDialog.FILE_MODE_OPEN_DIR
		_file_dialog.access = EditorFileDialog.ACCESS_FILESYSTEM
		_file_dialog.title = "Choose benchmark temp folder"
		_file_dialog.dir_selected.connect(_on_dir_selected)
		add_child(_file_dialog)
	var current := _selected_dir()
	if current.begins_with("res://") or current.begins_with("user://"):
		_file_dialog.current_dir = ProjectSettings.globalize_path(current)
	elif DirAccess.dir_exists_absolute(current):
		_file_dialog.current_dir = current
	_popup_dialog(_file_dialog)


func _popup_dialog(dialog: EditorFileDialog) -> void:
	if dialog.has_method("popup_file_dialog"):
		dialog.call("popup_file_dialog")
	else:
		dialog.popup_centered(Vector2i(760, 480))


# --- Results tree & summary cards ------------------------------------------

func _setup_tree() -> void:
	_results_tree.columns = TREE_HEADERS.size()
	_results_tree.column_titles_visible = true
	for i in TREE_HEADERS.size():
		_results_tree.set_column_title(i, TREE_HEADERS[i])
		_results_tree.set_column_custom_minimum_width(i, TREE_COL_WIDTHS[i])
		_results_tree.set_column_expand(i, i == TREE_HEADERS.size() - 1)


func _clear_results_view() -> void:
	_results_tree.clear()
	_group_items.clear()
	_leg_items.clear()
	_leg_notes.clear()
	_empty_state_label.visible = true
	_detail_note_label.text = DEFAULT_DETAIL_NOTE
	_reset_summary_cards()


func _reset_summary_cards() -> void:
	for codec in CODEC_ORDER:
		var refs: Dictionary = _summary_cards[codec]
		var card: PanelContainer = refs["card"]
		var verdict: Label = refs["verdict"]
		var bars: VBoxContainer = refs["bars"]
		var fb_row: HBoxContainer = refs["fb_row"]
		var hint: Label = refs["hint"]
		verdict.text = "Run benchmark to compare"
		verdict.add_theme_color_override("font_color", COLOR_MUTED)
		bars.visible = false
		fb_row.visible = false
		hint.visible = false
		hint.text = ""
		_apply_panel_state(card, "info")


func _update_results_tree(legs: Array, recommendations: Dictionary) -> void:
	_empty_state_label.visible = legs.is_empty()
	if legs.is_empty():
		return
	var root := _results_tree.get_root()
	if root == null:
		root = _results_tree.create_item()

	var group_payload: Dictionary = {}
	for leg_value in legs:
		var leg: Dictionary = leg_value
		var codec := str(leg.get("codec", ""))
		if not _group_items.has(codec):
			var group_item := _results_tree.create_item(root)
			group_item.collapsed = false
			group_item.set_text(0, format_codec_label(codec))
			group_item.set_custom_color(0, COLOR_GROUP_TEXT)
			for col in TREE_HEADERS.size():
				group_item.set_custom_bg_color(col, COLOR_GROUP_BG)
			_group_items[codec] = group_item

		var payload_bytes := int(leg.get("payload_bytes", 0))
		var compressed_bytes := int(leg.get("compressed_bytes", 0))
		if payload_bytes > 0 and not group_payload.has(codec):
			group_payload[codec] = { "payload": payload_bytes, "compressed": compressed_bytes }

		var route := str(leg.get("route", ""))
		var key := codec + ":" + route
		var item: TreeItem
		if _leg_items.has(key):
			item = _leg_items[key]
		else:
			item = _results_tree.create_item(_group_items[codec])
			_leg_items[key] = item

		var tier := int(leg.get("tier", 0))
		var status := str(leg.get("status", "pending"))
		var median_ms := float(leg.get("median_ms", 0.0))
		var min_ms := float(leg.get("min_ms", 0.0))
		var max_ms := float(leg.get("max_ms", 0.0))
		var throughput := float(leg.get("throughput_mibps", 0.0))
		var error_text := str(leg.get("error", ""))
		var io_median_ms := float(leg.get("io_median_ms", median_ms))
		var upload_ms := float(leg.get("upload_ms", 0.0))
		var note := format_leg_note(codec, route, tier, status, error_text, io_median_ms, upload_ms)
		_leg_notes[item.get_instance_id()] = "%s / %s: %s" % [format_codec_label(codec), format_route_label(route), note]

		var rec: Dictionary = recommendations.get(codec, {})
		var rec_route := str(rec.get("route", "unavailable"))
		var margin_met := bool(rec.get("margin_met", false))
		var is_rec_winner := status == "done" and rec_route == route and margin_met
		var is_close_leader := status == "done" and rec_route == route and not margin_met

		var route_label := format_route_label(route)
		if is_rec_winner:
			route_label = "* " + route_label

		item.set_text(0, route_label)
		item.set_text(1, format_tier_short(tier))
		item.set_text(2, format_size_ratio(payload_bytes, compressed_bytes) if payload_bytes > 0 else "-")
		item.set_text(3, String.num(median_ms, 1) if median_ms > 0.0 else "-")
		item.set_text(4, ("%s - %s" % [String.num(min_ms, 1), String.num(max_ms, 1)]) if median_ms > 0.0 else "-")
		item.set_text(5, String.num(throughput, 1) if throughput > 0.0 else "-")
		item.set_text(6, status.capitalize())
		item.set_text(7, note)

		item.set_tooltip_text(0, wrap_tooltip("%s (%s)" % [format_codec_label(codec), route_label]))
		item.set_tooltip_text(1, "Support tier %d" % tier)
		if payload_bytes > 0:
			item.set_tooltip_text(2, "Payload: %.2f MiB | Stored: %.2f MiB" % [
				float(payload_bytes) / 1048576.0, float(compressed_bytes) / 1048576.0,
			])
		item.set_tooltip_text(7, wrap_tooltip(note))

		for col in [2, 3, 4, 5]:
			item.set_text_alignment(col, HORIZONTAL_ALIGNMENT_RIGHT)
			if _mono_font != null:
				item.set_custom_font(col, _mono_font)

		var status_color := COLOR_MUTED
		if status == "done":
			status_color = COLOR_OK
		elif status == "running":
			status_color = COLOR_INFO
		elif status == "skipped":
			status_color = COLOR_WARN
		elif status == "failed":
			status_color = COLOR_ERROR
		item.set_custom_color(6, status_color)

		if is_rec_winner:
			for col in TREE_HEADERS.size():
				item.set_custom_bg_color(col, COLOR_WINNER_BG)
			item.set_custom_color(0, COLOR_OK)
			item.set_custom_color(5, COLOR_OK)
		elif is_close_leader:
			for col in TREE_HEADERS.size():
				item.clear_custom_bg_color(col)
			item.set_custom_color(0, COLOR_INFO)
			item.set_custom_color(5, COLOR_INFO)
		else:
			for col in TREE_HEADERS.size():
				item.clear_custom_bg_color(col)
			item.clear_custom_color(0)
			item.clear_custom_color(5)

		if status == "skipped":
			item.set_custom_color(7, COLOR_WARN)
		elif status == "failed":
			item.set_custom_color(7, COLOR_ERROR)
		else:
			item.set_custom_color(7, COLOR_MUTED)

	for codec in group_payload.keys():
		var group_item: TreeItem = _group_items[codec]
		var sizes: Dictionary = group_payload[codec]
		group_item.set_text(2, format_size_ratio(int(sizes["payload"]), int(sizes["compressed"])))
		group_item.set_text_alignment(2, HORIZONTAL_ALIGNMENT_RIGHT)
		if _mono_font != null:
			group_item.set_custom_font(2, _mono_font)


func _update_summary_cards(snapshot: Dictionary) -> void:
	var legs: Array = snapshot.get("legs", []) as Array
	var recommendations: Dictionary = snapshot.get("recommendations", {}) as Dictionary
	var overall_status := str(snapshot.get("status", ""))
	var by_codec: Dictionary = {}
	var global_max_tp: float = 0.0
	for leg_value in legs:
		var leg: Dictionary = leg_value
		var codec := str(leg.get("codec", ""))
		if not by_codec.has(codec):
			by_codec[codec] = {}
		by_codec[codec][str(leg.get("route", ""))] = leg
		if str(leg.get("status", "")) == "done":
			global_max_tp = maxf(global_max_tp, float(leg.get("throughput_mibps", 0.0)))

	var use_per_codec := _per_codec_bars_check.button_pressed
	for codec in CODEC_ORDER:
		var refs: Dictionary = _summary_cards[codec]
		var card: PanelContainer = refs["card"]
		var verdict: Label = refs["verdict"]
		var bars: VBoxContainer = refs["bars"]
		var gpu_bar: ProgressBar = refs["gpu_bar"]
		var gpu_val: Label = refs["gpu_val"]
		var ram_bar: ProgressBar = refs["ram_bar"]
		var ram_val: Label = refs["ram_val"]
		var fb_row: HBoxContainer = refs["fb_row"]
		var fb_bar: ProgressBar = refs["fb_bar"]
		var fb_val: Label = refs["fb_val"]
		var hint: Label = refs["hint"]

		if not by_codec.has(codec):
			continue
		var routes: Dictionary = by_codec[codec]
		var gpu_leg: Dictionary = routes.get("gpu", {})
		var ram_leg: Dictionary = routes.get("cpu", {})
		var fb_leg: Dictionary = routes.get("software_fallback", {})
		var gpu_tp := float(gpu_leg.get("throughput_mibps", 0.0)) if str(gpu_leg.get("status", "")) == "done" else 0.0
		var ram_tp := float(ram_leg.get("throughput_mibps", 0.0)) if str(ram_leg.get("status", "")) == "done" else 0.0
		var fb_tp := float(fb_leg.get("throughput_mibps", 0.0)) if str(fb_leg.get("status", "")) == "done" else 0.0
		var local_max_tp := maxf(maxf(gpu_tp, ram_tp), fb_tp)
		var bar_scale := local_max_tp if use_per_codec else global_max_tp

		bars.visible = local_max_tp > 0.0
		if local_max_tp > 0.0 and bar_scale > 0.0:
			gpu_bar.value = gpu_tp / bar_scale
			gpu_val.text = (String.num(gpu_tp, 0) + " MiB/s") if gpu_tp > 0.0 else str(gpu_leg.get("status", "-")).capitalize()
			ram_bar.value = ram_tp / bar_scale
			ram_val.text = (String.num(ram_tp, 0) + " MiB/s") if ram_tp > 0.0 else str(ram_leg.get("status", "-")).capitalize()
			fb_row.visible = not fb_leg.is_empty()
			if not fb_leg.is_empty():
				var fb_status := str(fb_leg.get("status", "-"))
				var fb_err := str(fb_leg.get("error", ""))
				fb_bar.value = fb_tp / bar_scale
				if fb_tp > 0.0:
					fb_val.text = String.num(fb_tp, 0) + " MiB/s"
				elif codec == "none" and fb_status == "skipped":
					fb_val.text = "N/A"
				else:
					fb_val.text = fb_status.capitalize()
				if fb_status == "done":
					fb_row.tooltip_text = wrap_tooltip("SF CPU uses buffered OS page-cached reads; upload timing matches DS CPU when enabled.")
				elif not fb_err.is_empty():
					fb_row.tooltip_text = wrap_tooltip(fb_err)
				else:
					fb_row.tooltip_text = ""

		var gpu_tier := int(gpu_leg.get("tier", ram_leg.get("tier", 0)))
		if codec != "none":
			_update_summary_tier_label(codec, gpu_tier)

		var card_state := "info"
		if overall_status == "done":
			var rec: Dictionary = recommendations.get(codec, {})
			var rec_route := str(rec.get("route", "unavailable"))
			var ratio := float(rec.get("speedup_ratio", 0.0))
			var margin_met := bool(rec.get("margin_met", false))
			if rec_route == "unavailable":
				verdict.text = "DS GPU/DS CPU pair incomplete"
				verdict.add_theme_color_override("font_color", COLOR_WARN)
				card_state = "warn"
			elif margin_met:
				verdict.text = "%s %.2fx faster" % [format_route_short(rec_route), ratio]
				verdict.add_theme_color_override("font_color", COLOR_OK)
				card_state = "ok"
			else:
				verdict.text = "Close (%s %.2fx < 1.15x)" % [format_route_short(rec_route), ratio]
				verdict.add_theme_color_override("font_color", COLOR_INFO)
				card_state = "info"
		elif overall_status == "running":
			verdict.text = "Measuring..."
			verdict.add_theme_color_override("font_color", COLOR_INFO)
		elif overall_status == "cancelled":
			verdict.text = "Cancelled"
			verdict.add_theme_color_override("font_color", COLOR_WARN)

		if codec == "zstd" and gpu_tier == 2:
			hint.visible = true
			hint.text = "GPU_FALLBACK: re-test after DirectStorage updates"
			if card_state != "ok":
				card_state = "warn"
		elif codec == "none" and not fb_leg.is_empty() and str(fb_leg.get("status", "")) == "skipped":
			hint.visible = true
			hint.text = "SF CPU skipped: buffered read hits OS page cache (RAM memcpy, not disk)"
		else:
			hint.visible = false
			hint.text = ""

		_apply_panel_state(card, card_state)


func _on_bar_scale_toggled(_enabled: bool) -> void:
	if not _results.is_empty():
		_update_summary_cards(_results)


func _on_tree_item_selected() -> void:
	var selected := _results_tree.get_selected()
	if selected == null:
		_detail_note_label.text = DEFAULT_DETAIL_NOTE
		return
	var id := selected.get_instance_id()
	if _leg_notes.has(id):
		_detail_note_label.text = String(_leg_notes[id])
	else:
		_detail_note_label.text = DEFAULT_DETAIL_NOTE


func _on_tree_nothing_selected() -> void:
	_detail_note_label.text = DEFAULT_DETAIL_NOTE


# --- Static display formatters (unit-tested) -------------------------------

static func format_codec_label(codec_id: String) -> String:
	match codec_id:
		"none":
			return "Raw (Uncompressed)"
		"gdeflate":
			return "GDeflate"
		"zstd":
			return "Zstd"
		_:
			return codec_id


static func format_route_label(route_id: String) -> String:
	match route_id:
		"gpu":
			return "DS GPU"
		"cpu":
			return "DS CPU"
		"software_fallback":
			return "SF CPU"
		_:
			return route_id


static func format_route_short(route_id: String) -> String:
	match route_id:
		"gpu":
			return "DS GPU"
		"cpu":
			return "DS CPU"
		"software_fallback":
			return "SF CPU"
		_:
			return route_id


static func format_tier_short(tier: int) -> String:
	match tier:
		3:
			return "T3 Opt"
		2:
			return "T2 Fallback"
		1:
			return "T1 CPU"
		0:
			return "T0 None"
		_:
			return "T%d" % tier


static func format_size_ratio(payload_bytes: int, compressed_bytes: int) -> String:
	if payload_bytes <= 0:
		return "-"
	var payload_mib := float(payload_bytes) / 1048576.0
	if compressed_bytes <= 0 or compressed_bytes >= payload_bytes:
		return "%.1f MiB" % payload_mib
	var stored_mib := float(compressed_bytes) / 1048576.0
	var ratio := float(payload_bytes) / float(compressed_bytes)
	return "%.1f (%.1fx)" % [stored_mib, ratio]


static func format_vram_mb(vram_mb: int) -> String:
	if vram_mb >= 1024:
		return "%.1f GiB" % (float(vram_mb) / 1024.0)
	return "%d MiB" % vram_mb


static func short_cpu_name(raw_name: String) -> String:
	var clean := raw_name.strip_edges()
	clean = clean.replace("(R)", "").replace("(TM)", "").replace("(r)", "").replace("(tm)", "")
	clean = clean.replace("Intel Core ", "").replace("AMD Ryzen ", "Ryzen ")
	clean = clean.replace(" Processor", "").replace("12th Gen ", "").replace("13th Gen ", "").replace("14th Gen ", "")
	while clean.contains("  "):
		clean = clean.replace("  ", " ")
	return clean.strip_edges()


static func short_gpu_name(raw_name: String) -> String:
	var clean := raw_name.strip_edges()
	for prefix in ["NVIDIA GeForce ", "AMD Radeon ", "Intel(R) ", "Intel "]:
		if clean.begins_with(prefix):
			clean = clean.substr(prefix.length())
			break
	return clean.strip_edges()


static func wrap_tooltip(text: String, max_chars: int = 58) -> String:
	var cleaned := text.strip_edges()
	if cleaned.is_empty() or max_chars <= 0:
		return cleaned
	var wrapped_lines: Array[String] = []
	for paragraph in cleaned.split("\n"):
		if paragraph.length() <= max_chars:
			wrapped_lines.append(paragraph)
			continue
		var current := ""
		for word in paragraph.split(" ", false):
			if current.is_empty():
				current = word
			elif current.length() + 1 + word.length() <= max_chars:
				current += " " + word
			else:
				wrapped_lines.append(current)
				current = word
		if not current.is_empty():
			wrapped_lines.append(current)
	return "\n".join(wrapped_lines)


static func format_leg_note(codec: String, route: String, tier: int, status: String, error_text: String, io_ms: float = 0.0, upload_ms: float = 0.0) -> String:
	if not error_text.is_empty():
		return error_text
	if status == "pending":
		return "Queued"
	if status == "running":
		return "Measuring..."
	if status == "skipped":
		return "Skipped"
	if status == "failed":
		return "Failed"
	if route == "gpu" and codec == "zstd" and tier == 2:
		return "Tier 2 GPU_FALLBACK (may trail DS CPU)"
	if route == "gpu":
		return "Direct VRAM (Texture2DRD)"
	if route == "cpu":
		if upload_ms > 0.0:
			return "RAM + texture upload (%.1f + %.1f ms)" % [io_ms, upload_ms]
		return "DirectStorage CPU decode (VRAM upload not timed)"
	if route == "software_fallback":
		if upload_ms > 0.0:
			return "RAM + texture upload (%.1f + %.1f ms); SF CPU uses buffered OS page-cached reads" % [io_ms, upload_ms]
		return "RAM-only (upload not timed); SF CPU uses buffered OS page-cached reads"
	return ""


static func format_drive_summary(drive: Dictionary, needs_gdignore: bool = false) -> Dictionary:
	var warnings: Array[String] = []
	if needs_gdignore:
		warnings.append("Folder is inside res:// without a .gdignore, so the editor importer may scan temp files. Prefer res://.godot/dsgd or a folder outside the project.")
	if drive.is_empty():
		return {
			"chip_text": "Drive unknown",
			"state": "warn" if needs_gdignore else "info",
			"tooltip": "Drive capability metadata is unavailable.",
			"warning": "\n".join(warnings),
		}

	var drive_name := str(drive.get("drive", "")).trim_suffix("\\")
	var bus := str(drive.get("bus_type", "Unknown"))
	var fs := str(drive.get("file_system", "Unknown"))
	var media := str(drive.get("media_type", "Unknown"))
	var bypass_state := str(drive.get("bypassio_state", "Unsupported"))
	var bypass_ok := bool(drive.get("bypassio_supported", false))
	var ds_ok := bool(drive.get("directstorage_supported", false))
	var rotational := bool(drive.get("rotational", false))
	var force_buffered := bool(drive.get("force_file_buffering", false))
	var failing_driver := str(drive.get("bypassio_failing_driver", ""))
	var failure_reason := str(drive.get("bypassio_failure_reason", ""))
	var reason := str(drive.get("reason", ""))

	var tooltip_lines: Array[String] = [
		"Drive: %s" % (drive_name if not drive_name.is_empty() else "Unknown"),
		"Bus: %s | Filesystem: %s | Media: %s" % [bus, fs, media],
		"DirectStorage: %s | BypassIO: %s" % ["Supported" if ds_ok else "Unsupported", bypass_state],
		"Rotational: %s | TRIM: %s | Seek penalty: %s" % [
			str(rotational), str(drive.get("trim", "Unknown")), str(drive.get("seek_penalty", "Unknown")),
		],
	]
	if force_buffered:
		tooltip_lines.append("Force file buffering: true")
	if not failing_driver.is_empty():
		tooltip_lines.append("BypassIO failing driver: " + failing_driver)
	if not failure_reason.is_empty():
		tooltip_lines.append("BypassIO failure: " + failure_reason)
	if not reason.is_empty():
		tooltip_lines.append("Reason: " + reason)

	var state := "ok"
	var short_parts: Array[String] = []
	if not drive_name.is_empty():
		short_parts.append(drive_name if drive_name.length() <= 6 else bus)
	if bus != "Unknown" and (short_parts.is_empty() or short_parts[0] != bus):
		short_parts.append(bus)

	if bus == "Network" or not ds_ok:
		state = "error"
		short_parts.append("No DirectStorage")
		warnings.append(reason if not reason.is_empty() else "Selected volume does not support DirectStorage acceleration.")
	elif not bypass_ok:
		state = "warn"
		short_parts.append("No BypassIO")
		var detail := "BypassIO is %s on this volume." % bypass_state
		if not failing_driver.is_empty():
			detail += " Blocking driver: %s." % failing_driver
		if not failure_reason.is_empty():
			detail += " " + failure_reason
		elif not reason.is_empty():
			detail += " " + reason
		warnings.append(detail)
	elif rotational:
		state = "warn"
		short_parts.append("HDD")
		warnings.append("Rotational HDD selected: cold reads and BypassIO gains will be limited.")
	else:
		short_parts.append("BypassIO")

	if force_buffered:
		if state == "ok":
			state = "warn"
		warnings.append("File buffering is forced on this volume.")
	if needs_gdignore and state == "ok":
		state = "warn"

	return {
		"chip_text": " · ".join(short_parts),
		"state": state,
		"tooltip": "\n".join(tooltip_lines),
		"warning": "\n".join(warnings),
	}


# --- Report / JSON (contracts preserved for GUT & copy output) -------------

static func leg_display_row(leg: Dictionary) -> Array[String]:
	var payload_mib := float(leg.get("payload_bytes", 0)) / 1048576.0
	var median_ms := float(leg.get("median_ms", 0.0))
	var range_text := ""
	if median_ms > 0.0:
		range_text = "%s - %s" % [
			String.num(float(leg.get("min_ms", 0.0)), 1),
			String.num(float(leg.get("max_ms", 0.0)), 1),
		]
	return [
		str(leg.get("codec", "")),
		str(leg.get("route", "")),
		str(leg.get("tier", "")),
		String.num(payload_mib, 1) if payload_mib > 0.0 else "-",
		String.num(median_ms, 1) if median_ms > 0.0 else "-",
		range_text,
		String.num(float(leg.get("throughput_mibps", 0.0)), 1) if float(leg.get("throughput_mibps", 0.0)) > 0.0 else "-",
		str(leg.get("status", "")),
		str(leg.get("error", "")),
	]


static func fastest_routes(legs: Array) -> Dictionary:
	var best: Dictionary = {}
	for leg_value in legs:
		var leg: Dictionary = leg_value
		if str(leg.get("status", "")) != "done":
			continue
		var codec := str(leg.get("codec", ""))
		var median_ms := float(leg.get("median_ms", 0.0))
		if median_ms <= 0.0:
			continue
		if not best.has(codec) or median_ms < float(best[codec].get("median_ms", 0.0)):
			best[codec] = leg
	var routes: Dictionary = {}
	for codec in best.keys():
		routes[codec] = String(best[codec].get("route", ""))
	return routes


static func format_report(results: Dictionary) -> String:
	var lines: Array[String] = []
	lines.append("# dsgd Quick Codec Benchmark")
	lines.append("")
	lines.append("Note: editor (template_debug) build on this machine; numbers are directional for route choice, not exported-release absolutes. Warm-cache probe (decompression + queue path), not cold-drive bandwidth.")
	lines.append("")
	var fingerprint: Dictionary = results.get("fingerprint", {})
	if not fingerprint.is_empty():
		lines.append("- Backend: %s | DirectStorage runtime: %s" % [
			str(fingerprint.get("active_backend", "unknown")),
			str(fingerprint.get("runtime_version", "Unavailable")),
		])
		lines.append("- CPU: %s (%s threads) | GPU: %s (%s MiB VRAM, UMA=%s)" % [
			str(fingerprint.get("cpu_name", "?")),
			str(fingerprint.get("cpu_count", "?")),
			str(fingerprint.get("adapter_name", "unknown")),
			str(fingerprint.get("dedicated_vram_mb", "?")),
			str(fingerprint.get("is_uma", false)),
		])
		var drive_info: Dictionary = {}
		var drive_raw: Variant = fingerprint.get("drive", {})
		if drive_raw is Dictionary:
			drive_info = drive_raw as Dictionary
		lines.append("- Target dir: %s | Drive: %s | Payload: %s MiB x %s iterations" % [
			str(fingerprint.get("target_dir", "?")),
			str(drive_info.get("drive", "?")),
			str(fingerprint.get("payload_mb", "?")),
			str(fingerprint.get("iterations", "?")),
		])
		lines.append("- Fixtures reused: %s | Fixture settle: %s ms | Include VRAM upload: %s" % [
			str(fingerprint.get("fixtures_reused", "?")),
			str(fingerprint.get("fixture_settle_ms", "?")),
			str(fingerprint.get("include_vram_upload", "?")),
		])
		lines.append("")
	var warnings: Array = results.get("warnings", [])
	if not warnings.is_empty():
		var warning_texts: Array[String] = []
		for warning in warnings:
			warning_texts.append(String(warning))
		lines.append("Warnings: " + ", ".join(warning_texts))
		lines.append("")
	lines.append("| " + " | ".join(REPORT_TITLES) + " |")
	lines.append("|---|---|---|---|---|---|---|---|---|")
	var split_lines: Array[String] = []
	for leg_value in results.get("legs", []):
		var leg: Dictionary = leg_value
		var row := leg_display_row(leg)
		lines.append("| " + " | ".join(row) + " |")
		var route := str(leg.get("route", ""))
		var upload_ms := float(leg.get("upload_ms", 0.0))
		if route == "cpu" and upload_ms > 0.0:
			split_lines.append("- %s CPU: %.1f ms decode + %.1f ms upload (median %.1f ms)" % [
				str(leg.get("codec", "")),
				float(leg.get("io_median_ms", 0.0)),
				upload_ms,
				float(leg.get("median_ms", 0.0)),
			])
		elif route == "software_fallback":
			if upload_ms > 0.0:
				split_lines.append("- %s SF CPU: %.1f ms decode + %.1f ms upload (median %.1f ms); buffered OS page-cached reads" % [
					str(leg.get("codec", "")),
					float(leg.get("io_median_ms", 0.0)),
					upload_ms,
					float(leg.get("median_ms", 0.0)),
				])
			else:
				split_lines.append("- %s SF CPU: RAM-only (upload not timed); buffered OS page-cached reads" % str(leg.get("codec", "")))
	lines.append("")
	if not split_lines.is_empty():
		lines.append("CPU / SF CPU timing splits:")
		for split in split_lines:
			lines.append(split)
		lines.append("")
	var recommendations: Dictionary = results.get("recommendations", {})
	if not recommendations.is_empty():
		lines.append("Recommendations (measured only; nothing was applied):")
		for codec in recommendations.keys():
			var rec: Dictionary = recommendations[codec]
			var route := str(rec.get("route", "unavailable"))
			if route == "unavailable":
				lines.append("- %s: no GPU/CPU pair completed." % String(codec))
			else:
				lines.append("- %s: %s was fastest (%.2fx, margin_met=%s)." % [
					String(codec), route, float(rec.get("speedup_ratio", 0.0)), str(rec.get("margin_met", false)),
				])
		lines.append("")
	var upload_timed := bool(fingerprint.get("include_vram_upload", false))
	if upload_timed:
		lines.append("Caveat: DS CPU and SF CPU medians include CPU-side chunk stitching and RenderingDevice::texture_update() submission (not a GPU DMA completion fence); SF CPU uses buffered OS page-cached reads; DS GPU writes directly to VRAM and frees CPU threads. Zstd on GPU tier 2 (GPU_FALLBACK) can be slower than DS CPU on older GPUs; re-test after DirectStorage runtime or driver updates.")
	else:
		lines.append("Caveat: DS CPU/SF CPU median omits RAM-to-VRAM upload (RenderingDevice::texture_update() submission was not timed); SF CPU uses buffered OS page-cached reads; DS GPU writes directly to VRAM and frees CPU threads. Zstd on GPU tier 2 (GPU_FALLBACK) can be slower than DS CPU on older GPUs; re-test after DirectStorage runtime or driver updates.")
	return "\n".join(lines) + "\n"


func _on_copy_pressed() -> void:
	if _results.is_empty():
		return
	DisplayServer.clipboard_set(format_report(_results))
	_status_label.text = "Report copied to clipboard."
	_copy_button.text = "Copied!"
	await get_tree().create_timer(1.5).timeout
	if is_instance_valid(self) and is_instance_valid(_copy_button):
		_copy_button.text = "Copy Report"


func _on_save_pressed() -> void:
	if _save_dialog == null:
		_save_dialog = EditorFileDialog.new()
		_save_dialog.file_mode = EditorFileDialog.FILE_MODE_SAVE_FILE
		_save_dialog.access = EditorFileDialog.ACCESS_FILESYSTEM
		_save_dialog.title = "Save benchmark JSON"
		_save_dialog.filters = PackedStringArray(["*.json ; JSON"])
		_save_dialog.current_file = "dsgd_codec_benchmark.json"
		_save_dialog.file_selected.connect(_on_save_file_selected)
		add_child(_save_dialog)
	_popup_dialog(_save_dialog)


func _on_save_file_selected(path: String) -> void:
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		_status_label.text = "Could not save JSON to " + path
		return
	file.store_string(JSON.stringify(_results, "\t"))
	file.close()
	_status_label.text = "Saved JSON to " + path


# --- Sizing / centering ----------------------------------------------------

func _apply_dialog_size() -> void:
	var target := DIALOG_SIZE
	if Engine.is_editor_hint():
		var scale := EditorInterface.get_editor_scale()
		if not is_equal_approx(scale, 1.0):
			target = Vector2i(Vector2(target) * scale)
	var usable := DisplayServer.screen_get_usable_rect(current_screen)
	target.x = mini(target.x, maxi(360, usable.size.x - 32))
	target.y = mini(target.y, maxi(200, usable.size.y - 48))
	size = target
	_center_in_editor()


func _center_in_editor() -> void:
	var usable := DisplayServer.screen_get_usable_rect(current_screen)
	var anchor_rect := usable
	if Engine.is_editor_hint():
		var base := EditorInterface.get_base_control()
		if base != null and base.get_window() != null:
			var ed_win := base.get_window()
			anchor_rect = Rect2i(ed_win.position, ed_win.size)
	var centered := anchor_rect.position + (anchor_rect.size - size) / 2
	var max_x := usable.position.x + maxi(0, usable.size.x - size.x)
	var max_y := usable.position.y + maxi(0, usable.size.y - size.y)
	position = Vector2i(
		clampi(centered.x, usable.position.x, max_x),
		clampi(centered.y, usable.position.y, max_y)
	)
