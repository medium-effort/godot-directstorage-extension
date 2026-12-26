# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends RefCounted
class_name DSDiagnosticsSnapshot

## Builds diagnostics for the editor dialog and the runtime overlay. Only bound
## Engine singletons are used, so --check-only works before the extension has
## been imported into a fresh project. build_report() stays the plain-text form
## used by Copy report; build_data() adds the structured view used by the UI.

const _DSRUNTIME_PATH: String = "/root/DSRuntime"
const _MIB: float = 1048576.0
const _SINGLETON_NAMES: Array[String] = ["DSContext", "DSProfiler", "DSTextureCache", "DSErrorHandler"]


## Returns the structured view behind the editor diagnostics UI. The report key
## holds the same plain text as build_report; status holds chip labels and health
## flags for backend, GPU, I/O and cache; warnings lists actionable
## misconfigurations; gauges holds cache byte and entry counts with their limits;
## and sections holds the titled text sections. Pass a Node so the optional
## /root/DSRuntime autoload's slice stats appear when available.
static func build_data(node: Node = null) -> Dictionary:
	var singletons := _get_singletons()
	var ctx: Object = singletons.get("DSContext", null)
	var profiler: Object = singletons.get("DSProfiler", null)
	var cache: Object = singletons.get("DSTextureCache", null)
	var errors: Object = singletons.get("DSErrorHandler", null)
	var runtime_node := _runtime_node(node)

	var cap: Dictionary = _get_capability_report(ctx)
	var drive: Dictionary = _get_drive_info(ctx)
	var startup_variant: Variant = cap.get("startup_timings", {})
	var startup: Dictionary = startup_variant if startup_variant is Dictionary else {}
	var report := _build_report_from(singletons, cap, drive, runtime_node)

	var sections: Array[Dictionary] = []
	var current_title := ""
	var current_lines := PackedStringArray()
	for line in report.split("\n"):
		if line.begins_with("["):
			if current_title != "":
				sections.append({"title": current_title, "lines": current_lines})
			current_title = line.trim_prefix("[").trim_suffix("]")
			current_lines = PackedStringArray()
		elif current_title != "":
			current_lines.append(line)
	if current_title != "":
		sections.append({"title": current_title, "lines": current_lines})

	var warnings := PackedStringArray()
	var status := int(_call(ctx, "get_init_status", -1))
	var backend := str(cap.get("active_backend", "None"))
	var backend_ok := status == 1
	var backend_state := "ok"
	if status == 1:
		backend_state = "ok"
	elif status == 2:
		backend_state = "warn"
	else:
		backend_state = "error"
		if status == 0:
			warnings.append("DirectStorage is not initialized")
		elif status == 3:
			warnings.append("DirectStorage initialization failed")
		elif ctx == null:
			warnings.append("DSContext singleton unavailable")

	var gpu_available := bool(cap.get("gpu_decompression_available", false))
	var gpu_enabled := bool(cap.get("gpu_decompression_enabled", false))
	var gpu_tier := int(cap.get("gpu_decompression_tier", 0))
	var gpu_label := "CPU"
	var gpu_ok := false
	var gpu_state := "info"
	if gpu_available and gpu_enabled:
		# Tier 2 is DirectStorage's optimized GPU path; tier 1 is the shader
		# path. The Details tab keeps the raw tier and queue type.
		if gpu_tier >= 2:
			gpu_label = "GPU optimized"
		elif gpu_tier == 1:
			gpu_label = "GPU (shader path)"
		else:
			gpu_label = "GPU active"
		gpu_ok = true
		gpu_state = "ok"
	elif gpu_available:
		gpu_label = "GPU off"
		gpu_state = "warn"
		warnings.append("GPU decompression is available but disabled")

	var is_windows := OS.has_feature("windows")
	var bypass := bool(drive.get("bypassio_supported", false))
	var forced := bool(drive.get("force_file_buffering", false))
	var ds_supported := bool(drive.get("directstorage_supported", false))
	var io_label := "Non-Windows"
	var io_ok := not is_windows
	var io_state := "info"
	if is_windows:
		io_ok = bypass and not forced
		if forced:
			io_label = "Buffered"
			io_state = "warn"
			warnings.append("Forced file buffering disables unbuffered DMA on res://")
		elif bypass:
			io_label = "BypassIO"
			io_state = "ok"
		elif ds_supported:
			io_label = "No BypassIO"
			io_state = "warn"
			warnings.append("DirectStorage is supported but BypassIO is unavailable")
		else:
			io_label = "Standard I/O"
			io_state = "warn"

	var max_vram_mb := int(_call(cache, "get_max_vram_mb", 0))
	var max_vram_bytes := max_vram_mb * 1024 * 1024
	var cached_bytes := int(_call(cache, "get_cached_bytes", 0))
	var max_entries := int(_call(cache, "get_max_entries", 0))
	var cached_count := int(_call(cache, "get_cached_count", 0))
	var byte_near_full := max_vram_bytes > 0 and float(cached_bytes) >= float(max_vram_bytes) * 0.9
	var entry_near_full := max_entries > 0 and float(cached_count) >= float(max_entries) * 0.9
	if byte_near_full:
		warnings.append("Texture cache byte budget is nearly full")
	if entry_near_full:
		warnings.append("Texture cache entry limit is nearly full")

	var cache_label := ""
	var cache_ok := not byte_near_full and not entry_near_full
	var cache_state := "info"
	if max_vram_bytes > 0:
		cache_label = "%.0f / %.0f MiB" % [float(cached_bytes) / _MIB, float(max_vram_bytes) / _MIB]
		cache_state = "warn" if (byte_near_full or entry_near_full) else "ok"
	elif max_entries > 0:
		cache_label = "%d / %d entries" % [cached_count, max_entries]
		cache_state = "warn" if entry_near_full else "info"
	else:
		cache_label = "%d entries (no limit)" % cached_count
		cache_state = "info"

	var has_error := bool(_call(errors, "has_error", false))
	var last_error := str(_call(errors, "get_last_error", ""))
	if has_error:
		warnings.append("DirectStorage error pending: " + last_error)

	var fallbacks_variant: Variant = cap.get("loader_cpu_fallbacks", {})
	var fallbacks: Dictionary = fallbacks_variant if fallbacks_variant is Dictionary else {}
	var fallback_total := 0
	for key in fallbacks.keys():
		fallback_total += int(fallbacks[key])
	if fallback_total > 0:
		warnings.append("%d CPU fallback load(s) recorded since start" % fallback_total)

	var frame_variant: Variant = _call(profiler, "get_frame_window_stats", {})
	var frame: Dictionary = frame_variant if frame_variant is Dictionary else {}
	var slice_stats: Dictionary = {}
	if runtime_node != null and runtime_node.has_method("get_slice_stats"):
		var slice_variant: Variant = runtime_node.call("get_slice_stats")
		if slice_variant is Dictionary:
			slice_stats = slice_variant

	var status_data := {
		"backend": backend,
		"backend_ok": backend_ok,
		"backend_state": backend_state,
		"gpu": gpu_label,
		"gpu_ok": gpu_ok,
		"gpu_state": gpu_state,
		"io": io_label,
		"io_ok": io_ok,
		"io_state": io_state,
		"cache": cache_label,
		"cache_ok": cache_ok,
		"cache_state": cache_state,
	}
	var gauges := {
		"cache_bytes": cached_bytes,
		"max_vram_bytes": max_vram_bytes,
		"cached_count": cached_count,
		"max_entries": max_entries,
	}
	var codecs_variant: Variant = cap.get("codecs", {})
	var codecs_summary: Dictionary = codecs_variant if codecs_variant is Dictionary else {}
	var summary := {
		"init_status": status,
		"init_status_name": _init_status_name(status),
		"adapter_name": str(cap.get("adapter_name", "unavailable")),
		"adapter_vendor": str(cap.get("adapter_vendor", "unavailable")),
		"dedicated_vram_mb": int(cap.get("dedicated_vram_mb", 0)),
		"shared_system_mb": int(cap.get("shared_system_mb", 0)),
		"is_uma": bool(cap.get("is_uma", false)),
		"sdk_version": str(cap.get("directstorage_version", "unavailable")),
		"runtime_version": str(cap.get("runtime_version", "unavailable")),
		"runtime_loaded": bool(cap.get("runtime_loaded", false)),
		"zstd_support_tier": int(cap.get("zstd_support_tier", 0)),
		"zstd_gpu_available": bool(cap.get("zstd_gpu_available", false)),
		"codecs": codecs_summary,
		"prewarm_skipped_unsupported_codec": int(cap.get("prewarm_skipped_unsupported_codec", 0)),
		"drive_name": str(drive.get("drive", "")),
		"drive_bus": str(drive.get("bus_type", "unknown")),
		"drive_fs": str(drive.get("file_system", "unknown")),
		"staging_mb": int(_call(ctx, "get_staging_buffer_size_mb", 0)),
		"queue_capacity": int(_setting("dsgd_extension/queue_capacity", 0)),
		"queue_depth": int(_call(profiler, "get_queue_depth", 0)),
		"throughput_mbps": float(_call(profiler, "get_last_throughput_mbps", 0.0)),
		"frame_active": bool(frame.get("active", false)),
		"frame_before_ms": float(frame.get("mean_frame_before_usec", 0.0)) / 1000.0,
		"frame_during_ms": float(frame.get("mean_frame_during_usec", 0.0)) / 1000.0,
		"frame_windows": int(frame.get("completed_windows", 0)),
		"slice_stats": slice_stats,
		"gpu_loads": int(cap.get("loader_gpu_loads", 0)),
		"cache_hits": int(cap.get("loader_cache_hits", 0)),
		"loader_hits": int(cap.get("loader_cache_hits", 0)),
		"double_loads": int(cap.get("loader_double_loads", 0)),
		"prewarm_origin_served": -1,
		"prewarm_source": str(_call(cache, "get_last_prewarm_source", "")),
		"cpu_fallback_total": fallback_total,
		"cpu_fallbacks": fallbacks,
		"startup_total_ms": float(int(startup.get("total_usec", 0))) / 1000.0,
		"startup_timings": startup,
		"has_error": has_error,
		"last_error": last_error,
	}
	return {
		"report": report,
		"status": status_data,
		"warnings": warnings,
		"gauges": gauges,
		"summary": summary,
		"sections": sections,
	}


## Returns the short HUD summary used by the runtime overlay: the active backend,
## GPU and I/O path; cached bytes and entry counts with their limits; queue depth
## and capacity, staging size and throughput; frame time with optional DSRuntime
## slice counters; loader GPU, cache-hit and CPU-fallback counts; and the first
## actionable warning when any exist. Pass a Node so its DSRuntime slice stats
## appear when available. Use build_report for the full multi-section text.
static func build_compact_report(node: Node = null) -> String:
	var data := build_data(node)
	var status: Dictionary = data.get("status", {})
	var gauges: Dictionary = data.get("gauges", {})
	var summary: Dictionary = data.get("summary", {})
	var warnings: PackedStringArray = data.get("warnings", PackedStringArray())

	var lines := PackedStringArray()
	lines.append("Path: %s | %s | I/O: %s" % [
		str(status.get("backend", "None")),
		str(status.get("gpu", "CPU")),
		str(status.get("io", "unknown")),
	])

	var cached_mib := float(gauges.get("cache_bytes", 0)) / _MIB
	var max_vram_bytes := int(gauges.get("max_vram_bytes", 0))
	var bytes_text := "%.1f MiB" % cached_mib
	if max_vram_bytes > 0:
		bytes_text += " / %.0f MiB" % (float(max_vram_bytes) / _MIB)
	var cached_count := int(gauges.get("cached_count", 0))
	var max_entries := int(gauges.get("max_entries", 0))
	var count_text := "%d" % cached_count if max_entries <= 0 else "%d/%d" % [cached_count, max_entries]
	lines.append("Cache: %s | %s entries" % [bytes_text, count_text])

	lines.append("Queue: %d (cap %d) | Staging: %d MiB | %.1f MB/s" % [
		int(summary.get("queue_depth", 0)),
		int(summary.get("queue_capacity", 0)),
		int(summary.get("staging_mb", 0)),
		float(summary.get("throughput_mbps", 0.0)),
	])

	var frame_text := "Frame: %.2f ms (idle %.2f ms)" % [
		float(summary.get("frame_during_ms", 0.0)),
		float(summary.get("frame_before_ms", 0.0)),
	]
	var slice_stats: Dictionary = summary.get("slice_stats", {})
	if not slice_stats.is_empty():
		frame_text += " | Slices W:%d M:%d H:%d" % [
			int(slice_stats.get("warm", 0)),
			int(slice_stats.get("mild", 0)),
			int(slice_stats.get("heavy", 0)),
		]
	lines.append(frame_text)

	lines.append("Loads: %d GPU | %d hits | %d double | %d fallback" % [
		int(summary.get("gpu_loads", 0)),
		int(summary.get("loader_hits", summary.get("cache_hits", 0))),
		int(summary.get("double_loads", 0)),
		int(summary.get("cpu_fallback_total", 0)),
	])

	if not warnings.is_empty():
		lines.append("Alert (%d): %s" % [warnings.size(), str(warnings[0])])
	return "\n".join(lines) + "\n"


static func _get_capability_report(ctx: Object) -> Dictionary:
	var cap_variant: Variant = _call(ctx, "get_capability_report", {})
	if cap_variant is Dictionary:
		return cap_variant
	return {}


static func _get_drive_info(ctx: Object) -> Dictionary:
	if ctx != null and ctx.has_method("get_drive_info"):
		var drive_variant: Variant = ctx.call("get_drive_info", "res://")
		if drive_variant is Dictionary:
			return drive_variant
	return {}


static func _get_singletons() -> Dictionary:
	var found := {}
	for singleton_name in _SINGLETON_NAMES:
		if Engine.has_singleton(singleton_name):
			found[singleton_name] = Engine.get_singleton(singleton_name)
		else:
			found[singleton_name] = null
	return found


static func _fmt_bytes(value: int) -> String:
	if value <= 0:
		return "0 B (0.00 MiB)"
	return "%d B (%.2f MiB)" % [value, float(value) / _MIB]


static func _fmt_msec(usec: float) -> String:
	return "%.2f ms" % (usec / 1000.0)


## Returns a newline-separated snapshot of backend and runtime version, adapter
## and drive status, texture cache byte residency and auto-tune, queue pacing,
## loader outcome counters, and the last DirectStorage error. Pass a Node so the
## optional /root/DSRuntime autoload's slice stats appear when available. Missing
## singletons are rendered as unavailable instead of raising errors.
static func build_report(node: Node = null) -> String:
	var singletons := _get_singletons()
	var ctx: Object = singletons.get("DSContext", null)
	var cap: Dictionary = _get_capability_report(ctx)
	var drive: Dictionary = _get_drive_info(ctx)
	var runtime_node := _runtime_node(node)
	return _build_report_from(singletons, cap, drive, runtime_node)


static func _build_report_from(singletons: Dictionary, report: Dictionary, drive: Dictionary, runtime_node: Node) -> String:
	var lines := PackedStringArray()
	var ctx: Object = singletons.get("DSContext", null)
	var profiler: Object = singletons.get("DSProfiler", null)
	var cache: Object = singletons.get("DSTextureCache", null)
	var errors: Object = singletons.get("DSErrorHandler", null)

	_section(lines, "1. Backend and runtime")
	if ctx == null:
		_add(lines, "DSContext singleton unavailable")
	else:
		if not report.is_empty():
			_add(lines, "active_backend: %s" % str(report.get("active_backend", "unavailable")))
			var status := int(_call(ctx, "get_init_status", -1))
			_add(lines, "init_status: %s (%d)" % [_init_status_name(status), status])
			_add(lines, "sdk_version (built against): %s" % str(report.get("directstorage_version", "unavailable")))
			_add(lines, "runtime_version (installed): %s" % str(report.get("runtime_version", "unavailable")))
			_add(lines, "runtime_loaded: %s" % str(report.get("runtime_loaded", false)))
			_add(lines, "gpu_decompression_available: %s" % str(report.get("gpu_decompression_available", false)))
			_add(lines, "gpu_decompression_enabled: %s" % str(report.get("gpu_decompression_enabled", false)))
			_add(lines, "gpu_decompression_tier: %s" % str(report.get("gpu_decompression_tier", 0)))
			_add(lines, "gpu_decompression_queue_type: %s" % str(report.get("gpu_decompression_queue_type", "none")))
			_add(lines, "cpu_decompression_fallback_available: %s" % str(report.get("cpu_decompression_fallback_available", false)))
			_add(lines, "zstd_support_tier: %s" % str(report.get("zstd_support_tier", 0)))
			_add(lines, "zstd_gpu_available: %s" % str(report.get("zstd_gpu_available", false)))
			var codecs_report: Dictionary = {}
			var codecs_report_variant: Variant = report.get("codecs", {})
			if codecs_report_variant is Dictionary:
				codecs_report = codecs_report_variant
			var codec_route_names := {0: "default", 1: "gpu", 2: "cpu"}
			for codec_key in ["gdeflate", "zstd"]:
				var entry_variant: Variant = codecs_report.get(codec_key, {})
				if entry_variant is Dictionary:
					var entry: Dictionary = entry_variant
					_add(lines, "codec.%s: tier=%s label=%s gpu_available=%s enabled=%s route=%s effective_route=%s queue_type=%s backend=%s" % [
						codec_key,
						str(entry.get("tier", 0)),
						str(entry.get("label", "NONE")),
						str(entry.get("gpu_available", false)),
						str(entry.get("enabled", false)),
						str(codec_route_names.get(int(entry.get("route", 0)), "default")),
						str(codec_route_names.get(int(entry.get("effective_route", 0)), "default")),
						str(entry.get("queue_type", "none")),
						str(entry.get("backend", "None")),
					])
			_add(lines, "supported_destination_types: %s" % str(report.get("supported_destination_types", [])))
			if report.has("destination_handoff"):
				_add(lines, "destination_handoff: %s" % str(report.get("destination_handoff", {})))
		else:
			_add(lines, "capability report unavailable")
		_add(lines, "setting force_software_fallback: %s" % str(_setting("dsgd_extension/force_software_fallback", false)))
		_add(lines, "setting disable_gpu_decompression: %s" % str(_setting("dsgd_extension/disable_gpu_decompression", false)))
		_add(lines, "setting enable_zstd_gpu_queues: %s" % str(_setting("dsgd_extension/enable_zstd_gpu_queues", true)))
		_add(lines, "setting use_gpu_zstd_decompression: %s" % str(_setting("dsgd_extension/use_gpu_zstd_decompression", true)))
		_add(lines, "setting codec_route_gdeflate: %s" % str(_setting("dsgd_extension/codec_route_gdeflate", "default")))
		_add(lines, "setting codec_route_zstd: %s" % str(_setting("dsgd_extension/codec_route_zstd", "default")))

	_section(lines, "2. Adapter, UMA and drives")
	if ctx == null:
		_add(lines, "DSContext singleton unavailable")
	else:
		if not report.is_empty():
			_add(lines, "adapter: %s (%s)" % [str(report.get("adapter_name", "unavailable")), str(report.get("adapter_vendor", "unavailable"))])
			_add(lines, "dedicated_vram: %s" % _fmt_bytes(int(report.get("dedicated_vram_mb", 0)) * 1024 * 1024))
			_add(lines, "shared_system: %s" % _fmt_bytes(int(report.get("shared_system_mb", 0)) * 1024 * 1024))
			_add(lines, "is_uma: %s" % str(report.get("is_uma", false)))
			_add(lines, "is_cache_coherent_uma: %s" % str(report.get("is_cache_coherent_uma", false)))
			_add(lines, "integrated_gpu_guess: %s" % str(report.get("integrated_gpu_guess", false)))
			_add(lines, "software_adapter: %s" % str(report.get("software_adapter", false)))
		if not drive.is_empty():
			_add(lines, "res:// drive: %s (%s, %s)" % [str(drive.get("drive", "")), str(drive.get("bus_type", "unknown")), str(drive.get("file_system", "unknown"))])
			_add(lines, "directstorage_supported: %s" % str(drive.get("directstorage_supported", false)))
			_add(lines, "bypassio_supported: %s" % str(drive.get("bypassio_supported", false)))
			_add(lines, "force_file_buffering: %s" % str(drive.get("force_file_buffering", false)))
			if bool(drive.get("force_file_buffering", false)):
				_add(lines, "  note: buffered I/O is forced; unbuffered DMA is unavailable on this path")
			if not bool(drive.get("bypassio_supported", false)) and bool(drive.get("directstorage_supported", false)):
				_add(lines, "  note: DirectStorage is supported but BypassIO is not")
			if drive.has("reason"):
				_add(lines, "  reason: %s" % str(drive.get("reason", "")))

	_section(lines, "3. Texture cache and auto-tune")
	_add(lines, "setting auto_tune_for_integrated_gpu: %s" % str(_setting("dsgd_extension/auto_tune_for_integrated_gpu", true)))
	_add(lines, "setting auto_tune_for_low_vram_gpu: %s" % str(_setting("dsgd_extension/auto_tune_for_low_vram_gpu", true)))
	_add(lines, "setting auto_tune_texture_cache_vram_budget: %s" % str(_setting("dsgd_extension/auto_tune_texture_cache_vram_budget", true)))
	_add(lines, "setting texture_cache_max_entries: %s" % str(_setting("dsgd_extension/texture_cache_max_entries", 512)))
	_add(lines, "setting texture_cache_max_vram_mb (0 = auto on 4-6 GB tier when enabled; positive = explicit): %s" % str(_setting("dsgd_extension/texture_cache_max_vram_mb", 0)))
	if cache == null:
		_add(lines, "DSTextureCache singleton unavailable")
	else:
		_add(lines, "effective max_entries: %s" % str(_call(cache, "get_max_entries", -1)))
		_add(lines, "effective max_vram_mb: %s" % str(_call(cache, "get_max_vram_mb", 0)))
		_add(lines, "cached_count: %s" % str(_call(cache, "get_cached_count", 0)))
		_add(lines, "cached_bytes: %s" % _fmt_bytes(int(_call(cache, "get_cached_bytes", 0))))
	if profiler != null:
		_add(lines, "DSProfiler cached_texture_bytes: %s" % _fmt_bytes(int(_call(profiler, "get_cached_texture_bytes", 0))))
	_add(lines, "note: the byte budget uses the same unheld LRU rule as max_entries")
	_add(lines, "note: the byte budget is a retention target for ordinary evictable entries; active prewarm and held entries may exceed it")
	_add(lines, "note: startup auto-tune caps max_entries and derives a 1280 MiB retention byte budget on 4-6 GB discrete GPUs when texture_cache_max_vram_mb=0; explicit or runtime values win")

	_section(lines, "4. Queues and pacing")
	if ctx != null:
		_add(lines, "effective staging_buffer_size_mb: %s" % str(_call(ctx, "get_staging_buffer_size_mb", 0)))
	_add(lines, "setting queue_capacity: %s" % str(_setting("dsgd_extension/queue_capacity", 0)))
	if profiler != null:
		_add(lines, "queue_depth: %s" % str(_call(profiler, "get_queue_depth", 0)))
		_add(lines, "last_throughput_mbps: %s" % str(_call(profiler, "get_last_throughput_mbps", 0.0)))
		var frame: Variant = _call(profiler, "get_frame_window_stats", {})
		if frame is Dictionary:
			_add(lines, "frame_window.active: %s" % str(frame.get("active", false)))
			_add(lines, "frame_window.mean_before: %s" % _fmt_msec(float(frame.get("mean_frame_before_usec", 0.0))))
			_add(lines, "frame_window.mean_during: %s" % _fmt_msec(float(frame.get("mean_frame_during_usec", 0.0))))
			_add(lines, "frame_window.frame_count: %s" % str(frame.get("frame_count", 0)))
			_add(lines, "frame_window.completed_windows: %s" % str(frame.get("completed_windows", 0)))
	if runtime_node != null and runtime_node.has_method("get_slice_stats"):
		_add(lines, "DSRuntime slice_stats: %s" % str(runtime_node.call("get_slice_stats")))
	else:
		_add(lines, "DSRuntime slice_stats: unavailable")

	_section(lines, "5. Loader outcomes")
	if ctx == null:
		_add(lines, "DSContext singleton unavailable")
	else:
		_add(lines, "prewarm_source: %s" % str(_call(cache, "get_last_prewarm_source", "")))
		if not report.is_empty():
			_add(lines, "loader_gpu_loads: %s" % str(report.get("loader_gpu_loads", 0)))
			_add(lines, "loader_hits: %s" % str(report.get("loader_cache_hits", 0)))
			_add(lines, "loader_cache_hits: %s" % str(report.get("loader_cache_hits", 0)))
			_add(lines, "loader_double_loads: %s" % str(report.get("loader_double_loads", 0)))
			_add(lines, "prewarm_skipped_unsupported_codec: %s" % str(report.get("prewarm_skipped_unsupported_codec", 0)))
			_add(lines, "loader_prewarm_origin_served: unavailable (first prewarm consumption increments loader_hits through the loader cache-hit path; later ResourceCache hits bypass loader callbacks; use loader_hits and loader_double_loads)")
			_add(lines, "loader_cpu_fallbacks: %s" % str(report.get("loader_cpu_fallbacks", {})))
			var fallbacks: Variant = report.get("loader_cpu_fallbacks", {})
			if fallbacks is Dictionary:
				var keys: Array = fallbacks.keys()
				keys.sort()
				for key in keys:
					if int(fallbacks[key]) > 0:
						_add(lines, "  %s: %d" % [str(key), int(fallbacks[key])])
			_add(lines, "note: these counters are process-lifetime; diff them around a scene load")
		else:
			_add(lines, "capability report unavailable")

	_section(lines, "6. DirectStorage errors")
	if errors == null:
		_add(lines, "DSErrorHandler singleton unavailable")
	else:
		# process_queue_errors() is bound only on Windows.
		if errors.has_method("process_queue_errors"):
			errors.call("process_queue_errors")
		_add(lines, "has_error: %s" % str(_call(errors, "has_error", false)))
		_add(lines, "last_error: %s" % str(_call(errors, "get_last_error", "")))
		_add(lines, "note: only the last error is retained; use the Clear error button to acknowledge")

	_section(lines, "7. Startup timings")
	var startup_variant: Variant = report.get("startup_timings", {})
	var startup: Dictionary = startup_variant if startup_variant is Dictionary else {}
	if startup.is_empty():
		_add(lines, "unavailable (DSContext initialization has not run in this process)")
	else:
		_add_startup_timings(lines, startup)

	return "\n".join(lines) + "\n"


static func _add_startup_timings(lines: PackedStringArray, p_timings: Dictionary) -> void:
	_add(lines, "total: %s" % _fmt_msec(float(p_timings.get("total_usec", 0))))
	var context_keys: Array = [
		"settings_usec",
		"adapter_autotune_usec",
		"vram_guard_usec",
		"win32_attempt_usec",
		"win32_cleanup_usec",
		"publish_usec",
		"fallback_usec",
	]
	for key in context_keys:
		_add(lines, "%s: %s" % [str(key).trim_suffix("_usec"), _fmt_msec(float(p_timings.get(key, 0)))])
	var win32_variant: Variant = p_timings.get("win32", {})
	var win32: Dictionary = win32_variant if win32_variant is Dictionary else {}
	if not win32.is_empty():
		_add(lines, "Win32Backend total: %s" % _fmt_msec(float(win32.get("total_usec", 0))))
		var win32_keys: Array = [
			"renderer_gate_usec",
			"preflight_usec",
			"drive_probe_usec",
			"runtime_load_usec",
			"config_usec",
			"factory_usec",
			"staging_setup_usec",
			"queue_setup_usec",
			"thread_start_usec",
			"ready_log_usec",
		]
		for key in win32_keys:
			_add(lines, "Win32Backend %s: %s" % [str(key).trim_suffix("_usec"), _fmt_msec(float(win32.get(key, 0)))])


static func _call(obj: Object, method: String, fallback: Variant) -> Variant:
	if obj != null and obj.has_method(method):
		return obj.call(method)
	return fallback


static func _setting(key: String, fallback: Variant) -> Variant:
	return ProjectSettings.get_setting(key, fallback)


static func _runtime_node(node: Node) -> Node:
	if node == null or not node.is_inside_tree():
		return null
	return node.get_node_or_null(_DSRUNTIME_PATH) as Node


static func _add(lines: PackedStringArray, text: String) -> void:
	lines.append(text)


static func _section(lines: PackedStringArray, title: String) -> void:
	lines.append("")
	lines.append("[" + title + "]")


static func _init_status_name(status: int) -> String:
	match status:
		0:
			return "UNINITIALIZED"
		1:
			return "DIRECTSTORAGE_D3D12"
		2:
			return "SOFTWARE_FALLBACK"
		3:
			return "FAILED"
		_:
			return "UNKNOWN"
