# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends GutTest

const DIALOG = preload("res://addons/directstorage_accelerator/tools/ds_quick_benchmark_dialog.gd")
const DIALOG_SCENE = preload("res://addons/directstorage_accelerator/tools/ds_quick_benchmark_dialog.tscn")


func _leg(route: String, median_ms: float, status: String = "done", io_median_ms: float = -1.0, upload_ms: float = 0.0) -> Dictionary:
	return {
		"codec": "zstd",
		"route": route,
		"tier": 2,
		"status": status,
		"error": "",
		"median_ms": median_ms,
		"min_ms": median_ms * 0.9,
		"max_ms": median_ms * 1.1,
		"io_median_ms": median_ms if io_median_ms < 0.0 else io_median_ms,
		"upload_ms": upload_ms,
		"payload_bytes": 16 * 1024 * 1024,
		"compressed_bytes": 8 * 1024 * 1024,
		"throughput_mibps": 16000.0 / median_ms,
		"iterations_done": 3,
	}


func test_fastest_routes_picks_lowest_median() -> void:
	var legs: Array = [_leg("gpu", 120.0), _leg("cpu", 80.0), _leg("software_fallback", 200.0)]
	var fastest: Dictionary = DIALOG.fastest_routes(legs)
	assert_eq(String(fastest.get("zstd", "")), "cpu")


func test_fastest_routes_ignores_failed_legs() -> void:
	var legs: Array = [_leg("gpu", 10.0, "failed"), _leg("cpu", 80.0)]
	var fastest: Dictionary = DIALOG.fastest_routes(legs)
	assert_eq(String(fastest.get("zstd", "")), "cpu")


func test_format_report_includes_caveats_and_recommendations() -> void:
	var results := {
		"status": "done",
		"fingerprint": {
			"active_backend": "Win32DirectStorage",
			"runtime_version": "1.4.2611.2305",
			"cpu_name": "Test CPU",
			"cpu_count": 8,
			"adapter_name": "Test GPU",
			"dedicated_vram_mb": 4096,
			"is_uma": false,
			"target_dir": "res://.godot/dsgd",
			"drive": {"drive": "D:\\"},
			"fixtures_reused": true,
			"fixture_settle_ms": 0.0,
			"payload_mb": 16,
			"iterations": 3,
			"include_vram_upload": true,
		},
		"warnings": ["warm_cache_probe"],
		"legs": [_leg("gpu", 120.0), _leg("cpu", 80.0, "done", 70.0, 10.0), _leg("software_fallback", 40.0, "done", 32.0, 8.0)],
		"recommendations": {
			"zstd": {"route": "cpu", "speedup_ratio": 1.5, "margin_met": true},
		},
	}
	var report: String = DIALOG.format_report(results)
	assert_true(report.contains("# dsgd Quick Codec Benchmark"))
	assert_true(report.contains("template_debug"))
	assert_true(report.contains("- Target dir: res://.godot/dsgd | Drive: D:\\ | Payload: 16 MiB x 3 iterations"))
	assert_true(report.contains("- Fixtures reused: true | Fixture settle: 0.0 ms | Include VRAM upload: true"))
	assert_true(report.contains("warm_cache_probe"))
	assert_true(report.contains("| zstd | cpu |"))
	assert_true(report.contains("| zstd | software_fallback |"))
	assert_true(report.contains("zstd: cpu was fastest"))
	assert_true(report.contains("CPU / SF CPU timing splits:"))
	assert_true(report.contains("- zstd CPU: 70.0 ms decode + 10.0 ms upload (median 80.0 ms)"))
	assert_true(report.contains("- zstd SF CPU: 32.0 ms decode + 8.0 ms upload (median 40.0 ms); buffered OS page-cached reads"))
	assert_true(report.contains("texture_update() submission"))
	assert_true(report.contains("nothing was applied"))
	assert_true(report.contains("GPU_FALLBACK"))


func test_format_report_omitted_upload_caveat() -> void:
	var results := {
		"status": "done",
		"fingerprint": {"include_vram_upload": false},
		"legs": [_leg("gpu", 120.0), _leg("cpu", 80.0)],
		"recommendations": {
			"zstd": {"route": "gpu", "speedup_ratio": 1.5, "margin_met": true},
		},
	}
	var report: String = DIALOG.format_report(results)
	assert_true(report.contains("- Fixtures reused: ? | Fixture settle: ? ms | Include VRAM upload: false"))
	assert_false(report.contains("CPU timing splits:"))
	assert_true(report.contains("omits RAM-to-VRAM upload"))
	assert_true(report.contains("not timed"))


func test_format_report_software_fallback_ram_only_note() -> void:
	var results := {
		"status": "done",
		"fingerprint": {"include_vram_upload": false},
		"legs": [_leg("gpu", 120.0), _leg("cpu", 80.0), _leg("software_fallback", 60.0)],
		"recommendations": {
			"zstd": {"route": "gpu", "speedup_ratio": 1.5, "margin_met": true},
		},
	}
	var report: String = DIALOG.format_report(results)
	assert_true(report.contains("CPU / SF CPU timing splits:"))
	assert_true(report.contains("- zstd SF CPU: RAM-only (upload not timed); buffered OS page-cached reads"))
	assert_true(report.contains("SF CPU uses buffered OS page-cached reads"))


func test_display_label_formatters() -> void:
	assert_eq(DIALOG.format_codec_label("none"), "Raw (Uncompressed)")
	assert_eq(DIALOG.format_codec_label("gdeflate"), "GDeflate")
	assert_eq(DIALOG.format_codec_label("zstd"), "Zstd")
	assert_eq(DIALOG.format_route_label("gpu"), "DS GPU")
	assert_eq(DIALOG.format_route_label("cpu"), "DS CPU")
	assert_eq(DIALOG.format_route_label("software_fallback"), "SF CPU")
	assert_eq(DIALOG.format_route_short("cpu"), "DS CPU")
	assert_eq(DIALOG.format_tier_short(3), "T3 Opt")
	assert_eq(DIALOG.format_tier_short(2), "T2 Fallback")
	assert_eq(DIALOG.format_tier_short(1), "T1 CPU")
	assert_eq(DIALOG.format_tier_short(0), "T0 None")
	assert_eq(DIALOG.format_vram_mb(4096), "4.0 GiB")
	assert_eq(DIALOG.format_vram_mb(512), "512 MiB")
	assert_eq(DIALOG.format_size_ratio(16 * 1048576, 16 * 1048576), "16.0 MiB")
	assert_eq(DIALOG.format_size_ratio(16 * 1048576, 8 * 1048576), "8.0 (2.0x)")
	assert_eq(DIALOG.short_cpu_name("12th Gen Intel(R) Core(TM) i3-12100F"), "i3-12100F")
	assert_eq(DIALOG.short_gpu_name("NVIDIA GeForce GTX 1050 Ti"), "GTX 1050 Ti")


func test_format_drive_summary_states() -> void:
	var nvme := {
		"drive": "D:\\",
		"bus_type": "NVMe",
		"file_system": "NTFS",
		"media_type": "SSD",
		"bypassio_state": "Enabled",
		"bypassio_supported": true,
		"directstorage_supported": true,
		"rotational": false,
		"force_file_buffering": false,
		"trim": "Enabled",
		"seek_penalty": "False",
	}
	var ok_summary: Dictionary = DIALOG.format_drive_summary(nvme, false)
	assert_eq(String(ok_summary["state"]), "ok")
	assert_eq(String(ok_summary["chip_text"]), "D: · NVMe · BypassIO")
	assert_eq(String(ok_summary["warning"]), "")
	assert_true(String(ok_summary["tooltip"]).contains("NTFS"))

	var gdignore_summary: Dictionary = DIALOG.format_drive_summary(nvme, true)
	assert_eq(String(gdignore_summary["state"]), "warn")
	assert_true(String(gdignore_summary["warning"]).contains(".gdignore"))
	assert_true(String(gdignore_summary["warning"]).contains("res://.godot/dsgd"))

	var blocked := nvme.duplicate()
	blocked["bypassio_supported"] = false
	blocked["bypassio_state"] = "Disabled"
	blocked["bypassio_failing_driver"] = "filter.sys"
	var blocked_summary: Dictionary = DIALOG.format_drive_summary(blocked, false)
	assert_eq(String(blocked_summary["state"]), "warn")
	assert_true(String(blocked_summary["warning"]).contains("filter.sys"))

	var smb := {
		"drive": "\\\\server\\share",
		"bus_type": "Network",
		"file_system": "SMB",
		"bypassio_state": "Unsupported",
		"bypassio_supported": false,
		"directstorage_supported": false,
		"reason": "Network shares are unsupported.",
	}
	var smb_summary: Dictionary = DIALOG.format_drive_summary(smb, false)
	assert_eq(String(smb_summary["state"]), "error")
	assert_true(String(smb_summary["warning"]).contains("Network shares"))

	var hdd := nvme.duplicate()
	hdd["rotational"] = true
	var hdd_summary: Dictionary = DIALOG.format_drive_summary(hdd, false)
	assert_eq(String(hdd_summary["state"]), "warn")
	assert_true(String(hdd_summary["chip_text"]).contains("HDD"))


func test_format_leg_note_caveats_and_errors() -> void:
	assert_true(DIALOG.format_leg_note("zstd", "gpu", 2, "done", "").contains("GPU_FALLBACK"))
	assert_true(DIALOG.format_leg_note("gdeflate", "cpu", 3, "done", "", 80.0, 10.0).contains("RAM + texture upload (80.0 + 10.0 ms)"))
	assert_true(DIALOG.format_leg_note("gdeflate", "cpu", 3, "done", "").contains("upload not timed"))
	assert_true(DIALOG.format_leg_note("gdeflate", "gpu", 3, "done", "").contains("Texture2DRD"))
	assert_true(DIALOG.format_leg_note("gdeflate", "software_fallback", 1, "done", "", 32.0, 8.0).contains("RAM + texture upload (32.0 + 8.0 ms); SF CPU uses buffered OS page-cached reads"))
	assert_true(DIALOG.format_leg_note("gdeflate", "software_fallback", 1, "done", "").contains("RAM-only (upload not timed); SF CPU uses buffered OS page-cached reads"))
	assert_eq(DIALOG.format_leg_note("zstd", "gpu", 2, "failed", "boom"), "boom")


func test_wrap_tooltip_wraps_long_lines_and_preserves_newlines() -> void:
	var msg := "Win32Backend queue capacity (256 operations) exceeded for active batch slot; a batch may stage at most 254 requests plus its signal and event."
	var wrapped: String = DIALOG.wrap_tooltip(msg, 58)
	var lines := wrapped.split("\n")
	assert_gt(lines.size(), 2)
	for line in lines:
		assert_lte(line.length(), 58)
	assert_eq(wrapped.replace("\n", " "), msg)
	var multi: String = DIALOG.wrap_tooltip("Line one\nLine two", 58)
	assert_eq(multi, "Line one\nLine two")


func test_dialog_scene_layout_and_snapshot_render() -> void:
	var dialog: Window = DIALOG_SCENE.instantiate() as Window
	assert_not_null(dialog)
	add_child_autofree(dialog)

	var workload: OptionButton = dialog.get_node("%WorkloadOption") as OptionButton
	assert_eq(workload.item_count, 2)
	assert_eq(workload.selected, 0)
	assert_eq(DIALOG.DEFAULT_TEMP_DIR, "res://.godot/dsgd")
	var path_before_open: LineEdit = dialog.get_node("%PathEdit") as LineEdit
	assert_eq(path_before_open.text, DIALOG.DEFAULT_TEMP_DIR)
	var include_upload: CheckBox = dialog.get_node("%IncludeVramUploadCheck") as CheckBox
	assert_not_null(include_upload)
	assert_false(include_upload.visible)
	assert_true(include_upload.button_pressed)

	var tree: Tree = dialog.get_node("%ResultsTree") as Tree
	assert_eq(tree.columns, 8)
	assert_true(tree.column_titles_visible)
	assert_true(tree.hide_root)

	for btn_name in ["%RunButton", "%CancelButton", "%CopyButton", "%SaveButton", "%CloseButton"]:
		var btn: Button = dialog.get_node(btn_name) as Button
		assert_not_null(btn)
		assert_true(btn.visible, btn_name + " should be visible")

	var empty_label: Label = dialog.get_node("%EmptyStateLabel") as Label
	assert_true(empty_label.visible)

	var snapshot := {
		"status": "done",
		"progress": 1.0,
		"fingerprint": {"include_vram_upload": true},
		"legs": [
			{"codec": "none", "route": "gpu", "tier": 0, "status": "done", "error": "", "median_ms": 12.0, "min_ms": 11.0, "max_ms": 13.0, "io_median_ms": 12.0, "upload_ms": 0.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 16 * 1048576, "throughput_mibps": 1333.3},
			{"codec": "none", "route": "cpu", "tier": 0, "status": "done", "error": "", "median_ms": 12.5, "min_ms": 12.0, "max_ms": 13.0, "io_median_ms": 12.5, "upload_ms": 0.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 16 * 1048576, "throughput_mibps": 1280.0},
			{"codec": "none", "route": "software_fallback", "tier": 1, "status": "skipped", "error": "Unmeasurable: buffered OS page-cache read (measures RAM memcpy, not disk)", "median_ms": 0.0, "min_ms": 0.0, "max_ms": 0.0, "io_median_ms": 0.0, "upload_ms": 0.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 16 * 1048576, "throughput_mibps": 0.0},
			{"codec": "gdeflate", "route": "gpu", "tier": 3, "status": "done", "error": "", "median_ms": 8.0, "min_ms": 7.5, "max_ms": 8.5, "io_median_ms": 8.0, "upload_ms": 0.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 6 * 1048576, "throughput_mibps": 2000.0},
			{"codec": "gdeflate", "route": "cpu", "tier": 3, "status": "done", "error": "", "median_ms": 20.0, "min_ms": 19.0, "max_ms": 21.0, "io_median_ms": 18.0, "upload_ms": 2.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 6 * 1048576, "throughput_mibps": 800.0},
			{"codec": "zstd", "route": "gpu", "tier": 2, "status": "done", "error": "", "median_ms": 24.0, "min_ms": 23.0, "max_ms": 25.0, "io_median_ms": 24.0, "upload_ms": 0.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 5 * 1048576, "throughput_mibps": 666.7},
			{"codec": "zstd", "route": "cpu", "tier": 2, "status": "done", "error": "", "median_ms": 10.0, "min_ms": 9.5, "max_ms": 10.5, "io_median_ms": 9.0, "upload_ms": 1.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 5 * 1048576, "throughput_mibps": 1600.0},
			{"codec": "zstd", "route": "software_fallback", "tier": 1, "status": "done", "error": "", "median_ms": 40.0, "min_ms": 38.0, "max_ms": 42.0, "io_median_ms": 32.0, "upload_ms": 8.0, "payload_bytes": 16 * 1048576, "compressed_bytes": 5 * 1048576, "throughput_mibps": 400.0},
		],
		"recommendations": {
			"none": {"route": "gpu", "speedup_ratio": 1.04, "margin_met": false},
			"gdeflate": {"route": "gpu", "speedup_ratio": 2.5, "margin_met": true},
			"zstd": {"route": "cpu", "speedup_ratio": 2.4, "margin_met": true},
		},
	}
	dialog.call("apply_snapshot", snapshot)
	assert_false(empty_label.visible)

	var root := tree.get_root()
	assert_not_null(root)
	assert_eq(root.get_child_count(), 3)

	var raw_verdict: Label = dialog.get_node("%SummaryRawVerdict") as Label
	var gd_verdict: Label = dialog.get_node("%SummaryGDeflateVerdict") as Label
	var zstd_verdict: Label = dialog.get_node("%SummaryZstdVerdict") as Label
	var zstd_hint: Label = dialog.get_node("%SummaryZstdHint") as Label
	var zstd_fb_row: HBoxContainer = dialog.get_node("%SummaryZstdFbRow") as HBoxContainer
	var raw_hint: Label = dialog.get_node("%SummaryRawHint") as Label
	var raw_fb_row: HBoxContainer = dialog.get_node("%SummaryRawFbRow") as HBoxContainer
	var raw_fb_val: Label = dialog.get_node("%SummaryRawFbVal") as Label
	assert_true(raw_verdict.text.contains("Close"))
	assert_true(raw_fb_row.visible)
	assert_eq(raw_fb_val.text, "N/A")
	assert_true(raw_hint.visible)
	assert_true(raw_hint.text.contains("OS page cache"))
	assert_true(gd_verdict.text.contains("DS GPU 2.50x faster"))
	assert_true(zstd_verdict.text.contains("DS CPU 2.40x faster"))
	assert_true(zstd_hint.visible)
	assert_true(zstd_fb_row.visible)
	assert_true(zstd_fb_row.tooltip_text.contains("OS page-cached"))

	# Default global bar scale: only the fastest leg overall (gdeflate/gpu at 2000 MiB/s) hits 1.0.
	var gd_gpu_bar: ProgressBar = dialog.get_node("%SummaryGDeflateGpuBar") as ProgressBar
	var zstd_ram_bar: ProgressBar = dialog.get_node("%SummaryZstdRamBar") as ProgressBar
	var raw_gpu_bar: ProgressBar = dialog.get_node("%SummaryRawGpuBar") as ProgressBar
	var per_codec_check: CheckBox = dialog.get_node("%PerCodecBarsCheck") as CheckBox
	assert_false(per_codec_check.button_pressed)
	assert_almost_eq(gd_gpu_bar.value, 1.0, 0.001)
	assert_almost_eq(zstd_ram_bar.value, 0.8, 0.001)
	# ProgressBar defaults to step = 0.01, so 1333.3 / 2000.0 (0.66665) snaps to 0.67.
	assert_almost_eq(raw_gpu_bar.value, 1333.3 / 2000.0, 0.006)
	per_codec_check.button_pressed = true
	assert_almost_eq(zstd_ram_bar.value, 1.0, 0.001)
	assert_almost_eq(raw_gpu_bar.value, 1.0, 0.001)

	var emitted := []
	dialog.connect("target_dir_changed", func(dir: String) -> void: emitted.append(dir))
	dialog.call("open", "D:/bench_tmp")
	var path_edit: LineEdit = dialog.get_node("%PathEdit") as LineEdit
	assert_eq(path_edit.text, "D:/bench_tmp")
	var reset_btn: Button = dialog.get_node("%ResetPathButton") as Button
	assert_false(reset_btn.disabled)
	reset_btn.emit_signal("pressed")
	assert_eq(path_edit.text, DIALOG.DEFAULT_TEMP_DIR)
	assert_true(emitted.has(DIALOG.DEFAULT_TEMP_DIR))
