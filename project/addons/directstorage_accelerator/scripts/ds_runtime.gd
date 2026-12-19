# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MIT
#
# Licensed under the MIT License. See LICENSE-MIT in the repository/addon root.

extends Node

## DirectStorage runtime coordinator and watchdog autoload.
##
## [b]Overview:[/b] Owns the startup watchdog that checks the native binary and asset archive, drives the async texture prewarm queue once per frame without blocking the main thread, and reports per-tag progress. [br][br]
## [b]Processing:[/b] [method _process] only drives the native stream pump through [method DSContext.tick_stream]. A busy backend keeps its requests for the next frame; completion is never waited on, so synchronous loads stay unaffected. When the extension is missing or uninitialized, processing is a no-op. [br][br]
## [b]Completion and progress:[/b] Finished batches are harvested without blocking and completed textures are built with [method DSTextureCache.poll_completed]. Progress is reported by [signal prewarm_progress] and [signal prewarm_finished]; the current state is available from [method DSPreloader.get_prewarm_progress] and [method DSPreloader.is_prewarm_complete]. Use [method track_prewarm] after [method DSPreloader.prewarm_async] returns a tag. Untracked tags still load in the background but emit no signals. [br][br]
## [b]Scene prewarming:[/b] [method start_scene_prewarm] chains native texture prewarming with [code]ResourceLoader.load_threaded_request()[/code] and reports [signal scene_prewarm_progress] and [signal scene_prewarm_finished]. [br][br]
## [b]Boot verdict:[/b] Exported builds print one [code]DSPKG_BOOT[/code] line. Failures print on every boot; success prints only when validation or verbose output was requested. The release gate reads that line instead of the exit code.

const LOG_PREFIX: String = "[dsgd Extension] "
const RUNTIME_INSTALLER_PATH: String = "res://addons/directstorage_accelerator/scripts/ds_runtime_installer.gd"

## Shared completion predicate. A tracked prewarm tag is only finished once its
## request stream is terminal AND every completed texture has been built into
## DSTextureCache; `DSPreloader.is_prewarm_complete()` is the documented promise
## (`ds_preloader.gd`), so the autoload's signal is derived from it instead of
## re-implementing half of it.
const PRELOADER_SCRIPT := preload("uid://h8ts55gju2q4")

## Machine-readable boot verdict. A failure prints on every boot; the success
## line prints only in validate/verbose mode so a normal boot stays silent.
const BOOT_SENTINEL: String = "DSPKG_BOOT"
## Command-line switch that turns on the success line and pins the expected
## archive mode. It only changes verbosity and the reported mode: the normal
## boot path runs unchanged.
const BOOT_VALIDATE_ARG: String = "--dspkg-validate="
const BOOT_MODE_PROTECTED: String = "protected"
const BOOT_MODE_UNPROTECTED: String = "unprotected"
## Static bridge to the native key bindings. Loaded through `load()` only after
## `ClassDB` reports the class, so this script parses without the native binary.
const DSPKG_STATIC_PATH: String = "res://addons/directstorage_accelerator/scripts/ds_dspkg_static.gd"

## Guards the success line so it is printed at most once per process. CI treats
## a duplicate `status=ok` line as a failure, so a second boot hook must stay
## silent rather than repeat the verdict.
static var _boot_ok_reported: bool = false

## Exit code recorded by `_fail_boot`, re-applied at teardown. A failure verdict
## is a `quit(code)` during the autoload's `_ready()`, and the game's own main
## scene can still call `quit(0)` afterwards: `SceneTree.quit()` only sets the
## process exit code, so the last caller wins and the failure code is erased.
## Re-applying it from `_exit_tree` makes the code stick without changing the
## diagnostic contract - later nodes still run, only the code is protected.
## Negative means no failure was reported.
var _boot_failure_code: int = -1

## Per-tag prewarm progress: (tag: int, done: int, total: int).
signal prewarm_progress(tag: int, done: int, total: int)
## Fired once per tracked tag when `DSPreloader.is_prewarm_complete(tag)` turns
## true: every stream request is terminal AND every completed texture has been
## built into `DSTextureCache` (an offloaded build may outlive request completion).
signal prewarm_finished(tag: int)
## Per-scene prewarm progress: (scene_tag: int, stage: String, progress: float).
## Emitted at most once per frame when `stage` changes or `progress` advances by >= 0.005.
signal scene_prewarm_progress(scene_tag: int, stage: String, progress: float)
## Fired once per `start_scene_prewarm()` tag when the chained texture prewarm
## + threaded scene load completes (`packed_scene` non-null) or is cancelled/fails (`null`).
signal scene_prewarm_finished(scene_tag: int, scene_path: String, packed_scene: PackedScene)
## Emitted only when the adaptive slice label changes ("warm" -> "mild" -> "heavy" and back).
signal streaming_pressure_changed(label: String, ema_ms: float)

enum _ScenePrewarmStage {
	STAGE_TEXTURE_PREWARM,
	STAGE_THREADED_SCENE_LOAD,
	STAGE_CANCELLING_SCENE_LOAD,
}
const SCENE_PROGRESS_EPSILON: float = 0.005
## Bounded retention for finalized scene-prewarm timing records.
const MAX_COMPLETED_SCENE_PREWARM_RECORDS: int = 64

## Tags under progress watch: tag (int) -> last emitted Vector2i(done, total).
var _tracked_tags: Dictionary = {}
## One-shot warning for LightmapGI nodes still backed by .ctexarray layers.
var _non_dsgd_lightmap_warned: Dictionary = {}
var _lightmap_node_added_connected: bool = false
## Tags already reported finished (prevents duplicate `prewarm_finished`).
var _finished_tags: Dictionary = {}
## Active scene prewarms keyed by scene_tag (int).
var _scene_prewarms: Dictionary = {}
## Completed PackedScene results waiting for take_scene_prewarm_result().
var _scene_prewarm_results: Dictionary = {}
## Finished/cancelled scene prewarm records: scene_tag -> record (bounded to
## the last MAX_COMPLETED_SCENE_PREWARM_RECORDS tags).
var _scene_prewarm_done: Dictionary = {}
var _scene_prewarm_done_order: Array[int] = []
var _next_scene_tag: int = 1
## True while DSProfiler has a frame-time window open for the current load.
var _frame_window_open: bool = false
## Lazily resolved DSProfiler singleton + frame-window capability (probed once,
## compatible with older builds that lack the methods).
var _profiler: Object = null
var _profiler_probed: bool = false
var _has_frame_window: bool = false
var _has_frame_window_stats: bool = false
## Set once the missing-stream-API warning has been emitted (avoids spamming).
var _stream_api_missing_warned: bool = false
## Set once the missing-prewarm-progress-API warning has been emitted (avoids spamming).
var _prewarm_api_missing_warned: bool = false
## Cached native context and its two capability groups. All native methods from
## this migration land together, so one probe per group is enough.
var _native_context: Object = null
var _has_native_driver: bool = false
var _has_prewarm_api: bool = false
## True when another node already owns /root/DSRuntime, so this instance is a
## compatibility alias: it must not initialize, listen or pump.
var _secondary_instance: bool = false
var _reload_signals_connected: bool = false
## Active DSSceneSlicer instances driven across frames by `_process()`.
var _active_slicers: Array[Dictionary] = []
## Streaming profile: false = loading screen (max throughput), true = active
## gameplay background streaming (completion-gated GPU + adaptive headroom).
var _background_pacing: bool = false
var _cpu_poll_cooldown_frames: int = 0
var _gpu_pump_cooldown_frames: int = 0
var _cpu_pump_cooldown_frames: int = 0
var _gpu_window_chunks: int = 1
var _cpu_window_init: bool = false
var _cpu_window_items: int = 4
var _cpu_window_bytes: int = 4 * 1024 * 1024
const GPU_LOADING_PUMP_MAX_CHUNKS_PER_FRAME: int = 8
const GPU_LOADING_PUMP_BUDGET_USEC: int = 5000
## Background CPU pump ceilings. One dispatch is capped at 16 MiB so the
## Win32 backend pipelines across both batch slots (up to 32 MiB in flight)
## instead of stalling one slot and bursting a full 64 MiB window.
const CPU_BG_WINDOW_MAX_ITEMS: int = 32
const CPU_BG_WINDOW_MAX_BYTES: int = 32 * 1024 * 1024
const CPU_BG_PUMP_MAX_BYTES_PER_CALL: int = 16 * 1024 * 1024
## Background GPU window/budget defaults. These were previously literals in
## `_process`; keep them as the immutable PROFILE_BALANCED reference values.
const GPU_BG_MAX_WINDOW_CHUNKS_DEFAULT: int = 4
const GPU_BG_PUMP_BUDGET_USEC_DEFAULT: int = 2000
const GPU_BG_DEFAULT_CHUNK_BYTES_DEFAULT: int = 2 * 1024 * 1024
## Adaptive slice backpressure
## EMA of main-thread frame time; slice budgets passed by value to the
## worker via bind() so no cross-thread mutable read occurs.
## `_baseline_ema_ms` tracks the device's natural menu-idle frame cost
## (updated only while nothing streams); slice thresholds derive from it
## so a 30 FPS iGPU doesn't pin to "heavy" while fast dGPUs keep the
## original absolute thresholds. Baseline intentionally survives
## `reset_slice_stats()` so Play inherits the menu calibration.
var _slice_ema_ms: float = 0.0
var _slice_ema_init: bool = false
var _baseline_ema_ms: float = 0.0
var _baseline_init: bool = false
var _smooth_streak: int = 2
## Backpressure path tracking: transition-only log + per-batch slice counts
## (no per-frame spam). Silent by default; Settings enables `_slice_debug`
## during loading benchmarks and prints the summary in its own profiler.
var _slice_label: String = "warm"
var _warm_slices: int = 0
var _mild_slices: int = 0
var _heavy_slices: int = 0
var _drain_reported: bool = true
var _slice_debug: bool = false
## Frames between GPU prewarm chunk pumps, per slice label. `_process` is the
## only caller of `pump_gpu_prewarm()` (DSPreloader has no other pump), so
## "heavy" has to stay paced rather than stopped: a hard stop wedges the GPU
## chunk queue for as long as the frame cost stays above the heavy threshold,
## and every caller waiting on the tag (e.g.
## `DSPreloaderScript.await_prewarm_finished()`, which only pumps when the
## autoload is absent) then waits forever. 8 frames is a floor, not a target.
const GPU_PUMP_FRAME_STRIDE_HEAVY: int = 8
const GPU_PUMP_FRAME_STRIDE_MILD: int = 3
const GPU_FRAME_BUDGET_MILD_MS: float = 16.6
const GPU_FRAME_BUDGET_HEAVY_MS: float = 33.3
var _gpu_pump_frames_since: int = 0

## Live-tunable streaming preset. PROFILE_BALANCED reproduces the constants
## above exactly; PROFILE_CUSTOM means set_pacing_config() applied overrides.
enum StreamingProfile {
	## Smallest background windows and CPU budgets with the longest pump strides; favors a steady frame time over streaming throughput.
	PROFILE_SMOOTH,
	## Default preset. Restores the declared pacing constants exactly, including the background window and budget defaults.
	PROFILE_BALANCED,
	## Largest background windows and CPU budgets with the shortest pump strides; favors throughput over frame-time headroom. Loading-screen throttles and the per-call CPU dispatch cap keep their PROFILE_BALANCED values.
	PROFILE_FAST,
	## State marker set by set_pacing_config() when a recognized override is applied. apply_streaming_profile() ignores it so overrides are not erased.
	PROFILE_CUSTOM,
}

var _streaming_profile: int = StreamingProfile.PROFILE_BALANCED
## Suppresses per-key native pushes while a preset applies all ten keys.
var _pacing_push_suppressed: bool = false

## Loading-screen GPU chunks per frame (1..32). Writes push into the native driver.
var gpu_loading_max_chunks_per_frame: int = GPU_LOADING_PUMP_MAX_CHUNKS_PER_FRAME : set = set_gpu_loading_max_chunks_per_frame
## Loading-screen GPU pump time budget in microseconds (500..20000).
var gpu_loading_budget_usec: int = GPU_LOADING_PUMP_BUDGET_USEC : set = set_gpu_loading_budget_usec
## Background GPU window chunk cap (1..16).
var gpu_bg_max_window_chunks: int = GPU_BG_MAX_WINDOW_CHUNKS_DEFAULT : set = set_gpu_bg_max_window_chunks
## Background GPU pump time budget in microseconds (250..10000).
var gpu_bg_budget_usec: int = GPU_BG_PUMP_BUDGET_USEC_DEFAULT : set = set_gpu_bg_budget_usec
## Default GPU chunk byte cap when background pacing is active (256 KiB..16 MiB).
var gpu_bg_default_chunk_bytes: int = GPU_BG_DEFAULT_CHUNK_BYTES_DEFAULT : set = set_gpu_bg_default_chunk_bytes
## Frame stride between GPU pumps in the mild slice (1..16).
var gpu_pump_stride_mild: int = GPU_PUMP_FRAME_STRIDE_MILD : set = set_gpu_pump_stride_mild
## Frame stride between GPU pumps in the heavy slice (1..32).
var gpu_pump_stride_heavy: int = GPU_PUMP_FRAME_STRIDE_HEAVY : set = set_gpu_pump_stride_heavy
## Background CPU pump item window ceiling (1..128).
var cpu_bg_max_items: int = CPU_BG_WINDOW_MAX_ITEMS : set = set_cpu_bg_max_items
## Background CPU pump byte window ceiling (1 MiB..128 MiB).
var cpu_bg_max_bytes: int = CPU_BG_WINDOW_MAX_BYTES : set = set_cpu_bg_max_bytes
## Maximum bytes in one background CPU pump dispatch (1 MiB..64 MiB).
var cpu_bg_max_bytes_per_call: int = CPU_BG_PUMP_MAX_BYTES_PER_CALL : set = set_cpu_bg_max_bytes_per_call

## Shared bounds table for the ten public pacing properties.
func _clamp_pacing_value(key: String, value: Variant) -> int:
	var bounds: Array = _PACING_BOUNDS[key]
	return clampi(int(value), int(bounds[0]), int(bounds[1]))

func set_gpu_loading_max_chunks_per_frame(p_value: int) -> void:
	gpu_loading_max_chunks_per_frame = _clamp_pacing_value("gpu_loading_max_chunks_per_frame", p_value)
	_push_pacing_config()

func set_gpu_loading_budget_usec(p_value: int) -> void:
	gpu_loading_budget_usec = _clamp_pacing_value("gpu_loading_budget_usec", p_value)
	_push_pacing_config()

func set_gpu_bg_max_window_chunks(p_value: int) -> void:
	gpu_bg_max_window_chunks = _clamp_pacing_value("gpu_bg_max_window_chunks", p_value)
	_push_pacing_config()

func set_gpu_bg_budget_usec(p_value: int) -> void:
	gpu_bg_budget_usec = _clamp_pacing_value("gpu_bg_budget_usec", p_value)
	_push_pacing_config()

func set_gpu_bg_default_chunk_bytes(p_value: int) -> void:
	gpu_bg_default_chunk_bytes = _clamp_pacing_value("gpu_bg_default_chunk_bytes", p_value)
	_push_pacing_config()

func set_gpu_pump_stride_mild(p_value: int) -> void:
	gpu_pump_stride_mild = _clamp_pacing_value("gpu_pump_stride_mild", p_value)
	_push_pacing_config()

func set_gpu_pump_stride_heavy(p_value: int) -> void:
	gpu_pump_stride_heavy = _clamp_pacing_value("gpu_pump_stride_heavy", p_value)
	_push_pacing_config()

func set_cpu_bg_max_items(p_value: int) -> void:
	cpu_bg_max_items = _clamp_pacing_value("cpu_bg_max_items", p_value)
	_push_pacing_config()

func set_cpu_bg_max_bytes(p_value: int) -> void:
	cpu_bg_max_bytes = _clamp_pacing_value("cpu_bg_max_bytes", p_value)
	_push_pacing_config()

func set_cpu_bg_max_bytes_per_call(p_value: int) -> void:
	cpu_bg_max_bytes_per_call = _clamp_pacing_value("cpu_bg_max_bytes_per_call", p_value)
	_push_pacing_config()


## Starts tracking progress for a prewarm tag returned by `prewarm_async()`.
## Tracked tags emit `prewarm_progress` on change and one `prewarm_finished`.
func track_prewarm(tag: int) -> void:
	if tag <= 0:
		return
	if _finished_tags.has(tag):
		return
	if not _tracked_tags.has(tag):
		_tracked_tags[tag] = Vector2i(-1, -1)


## Stops tracking a prewarm tag (no further progress/finished signals).
## The underlying requests keep flowing; only signal emission stops.
func untrack_prewarm(tag: int) -> void:
	_tracked_tags.erase(tag)
	_finished_tags.erase(tag)


## Returns true while a tag is under progress watch.
func is_tracking_prewarm(tag: int) -> bool:
	return _tracked_tags.has(tag)


## Starts a chained scene prewarm (Stage 1: DirectStorage texture prewarm,
## Stage 2: ResourceLoader.load_threaded_request with use_sub_threads = false
## and CACHE_MODE_REUSE). Returns a positive `scene_tag` or `0` on invalid input.
func start_scene_prewarm(scene_path: String, deps: PackedStringArray, chunk_size: int = 16, prefer_gpu: bool = true, max_chunk_bytes: int = 0) -> int:
	if scene_path.is_empty():
		push_warning(LOG_PREFIX + "DSRuntime: start_scene_prewarm called with empty scene_path.")
		return 0
	var scene_tag: int = _next_scene_tag
	_next_scene_tag += 1
	var effective_deps: PackedStringArray = deps
	var tail_paths := PackedStringArray()
	var use_gpu: bool = prefer_gpu and PRELOADER_SCRIPT.is_gpu_prewarm_available()
	var prep_task_id: int = -1
	if (not effective_deps.is_empty() or not scene_path.is_empty()) and PRELOADER_SCRIPT.is_stream_prewarm_available():
		var ctx: Object = _native_context_for_frame()
		if ctx != null and ctx.is_initialized() and _has_native_driver:
			var use_paced_cpu: bool = (not use_gpu) and _background_pacing
			var resolved_chunk_bytes: int = max_chunk_bytes
			if resolved_chunk_bytes <= 0 and _background_pacing:
				resolved_chunk_bytes = gpu_bg_default_chunk_bytes
			prep_task_id = int(ctx.queue_scene_prep(scene_tag, effective_deps, chunk_size, use_gpu, resolved_chunk_bytes, use_paced_cpu, scene_path))
	var now_msec: int = Time.get_ticks_msec()
	_scene_prewarms[scene_tag] = {
		"scene_path": scene_path,
		"tex_tag": 0,
		"prep_task_id": prep_task_id,
		"stage": _ScenePrewarmStage.STAGE_TEXTURE_PREWARM,
		"stage_name": "textures",
		"last_stage": "",
		"last_progress": -1.0,
		"cancelled": false,
		"created_msec": now_msec,
		"textures_started_msec": now_msec,
		"textures_done_msec": -1,
		"scene_started_msec": -1,
		"scene_done_msec": -1,
		"tail_paths": tail_paths,
		"tail_tag": 0,
		"tail_started": false,
		"chunk_size": chunk_size,
		"prefer_gpu": prefer_gpu,
		"max_chunk_bytes": max_chunk_bytes,
		"use_gpu": use_gpu,
	}
	return scene_tag


## Cancels an active scene prewarm. During Stage 1, cancels the texture prewarm
## and never starts Stage 2. During Stage 2, transitions to a Q42 drain state
## until load_threaded_get_status() finishes, then releases the result cleanly.
func cancel_scene_prewarm(scene_tag: int) -> void:
	if not _scene_prewarms.has(scene_tag):
		return
	var entry: Dictionary = _scene_prewarms[scene_tag]
	entry["cancelled"] = true
	var tail_tag: int = int(entry.get("tail_tag", 0))
	if tail_tag > 0:
		PRELOADER_SCRIPT.cancel_prewarm(tail_tag)
	var stage: int = int(entry["stage"])
	if stage == _ScenePrewarmStage.STAGE_TEXTURE_PREWARM:
		var tex_tag: int = int(entry["tex_tag"])
		if tex_tag > 0:
			PRELOADER_SCRIPT.cancel_prewarm(tex_tag)
		var ctx: Object = _native_context_for_frame()
		if ctx != null and _has_native_driver:
			ctx.cancel_scene_prep(scene_tag)
	elif stage == _ScenePrewarmStage.STAGE_THREADED_SCENE_LOAD:
		entry["stage"] = _ScenePrewarmStage.STAGE_CANCELLING_SCENE_LOAD
		entry["stage_name"] = "cancelling"


## Returns true when `scene_tag` is no longer active (completed, cancelled, or unknown).
func is_scene_prewarm_complete(scene_tag: int) -> bool:
	return not _scene_prewarms.has(scene_tag)


func _compute_scene_prewarm_timings(entry: Dictionary, now_msec: int) -> Dictionary:
	var created_msec: int = int(entry.get("created_msec", now_msec))
	var textures_started_msec: int = int(entry.get("textures_started_msec", created_msec))
	var textures_done_msec: int = int(entry.get("textures_done_msec", -1))
	var scene_started_msec: int = int(entry.get("scene_started_msec", -1))
	var scene_done_msec: int = int(entry.get("scene_done_msec", -1))
	var queued_ms: float = float(maxi(0, textures_started_msec - created_msec))
	var textures_ms: float = float(maxi(0, (textures_done_msec if textures_done_msec >= 0 else now_msec) - textures_started_msec))
	var scene_ms: float = 0.0
	if scene_started_msec >= 0:
		var scene_end: int = scene_done_msec if scene_done_msec >= 0 else now_msec
		scene_ms = float(maxi(0, scene_end - scene_started_msec))
	return {
		"queued_ms": queued_ms,
		"textures_ms": textures_ms,
		"scene_ms": scene_ms,
		"mount_ms": 0.0,
	}


func _remember_completed_scene_prewarm(scene_tag: int, record: Dictionary) -> void:
	if not _scene_prewarm_done.has(scene_tag):
		_scene_prewarm_done_order.append(scene_tag)
	_scene_prewarm_done[scene_tag] = record
	while _scene_prewarm_done_order.size() > MAX_COMPLETED_SCENE_PREWARM_RECORDS:
		var oldest: int = _scene_prewarm_done_order.pop_front()
		if oldest != scene_tag:
			_scene_prewarm_done.erase(oldest)


## Returns a snapshot dictionary for `scene_tag`. Active and finalized entries
## include a `timings` dictionary with queued_ms, textures_ms, scene_ms, and
## mount_ms; finalized records survive for the last
## MAX_COMPLETED_SCENE_PREWARM_RECORDS tags.
func get_scene_prewarm_state(scene_tag: int) -> Dictionary:
	if _scene_prewarms.has(scene_tag):
		var entry: Dictionary = _scene_prewarms[scene_tag]
		return {
			"active": true,
			"complete": false,
			"stage": String(entry["stage_name"]),
			"progress": maxf(0.0, float(entry["last_progress"])),
			"cancelled": bool(entry["cancelled"]),
			"tex_tag": int(entry["tex_tag"]),
			"scene_path": String(entry["scene_path"]),
			"timings": _compute_scene_prewarm_timings(entry, Time.get_ticks_msec()),
		}
	var record: Dictionary = _scene_prewarm_done.get(scene_tag, {})
	var timings: Dictionary = record.get("timings", {
		"queued_ms": 0.0,
		"textures_ms": 0.0,
		"scene_ms": 0.0,
		"mount_ms": 0.0,
	})
	return {
		"active": false,
		"complete": true,
		"stage": "done" if not record.is_empty() else "",
		"progress": 1.0 if bool(record.get("complete", false)) else 0.0,
		"cancelled": bool(record.get("cancelled", false)),
		"tex_tag": int(record.get("tex_tag", 0)),
		"scene_path": String(record.get("scene_path", "")),
		"timings": timings,
	}


## Retrieves and clears the completed PackedScene for `scene_tag` so DSRuntime
## does not retain a strong reference after handoff.
func take_scene_prewarm_result(scene_tag: int) -> PackedScene:
	var packed: PackedScene = _scene_prewarm_results.get(scene_tag, null) as PackedScene
	_scene_prewarm_results.erase(scene_tag)
	return packed


## Enables/disables backpressure slice logging. Off by default so regular
## loads stay silent; the loading benchmark turns it on for the load only.
func set_slice_debug(enabled: bool) -> void:
	_slice_debug = enabled
	var ctx: Object = _native_context_for_frame()
	if ctx != null and _has_native_driver:
		ctx.set_stream_slice_debug(enabled)


## Enables/disables active-gameplay background streaming pacing.
## When false (default, loading screens), DSRuntime maximizes throughput;
## when true, DSRuntime gates GPU pumping on in-flight request completion
## and uses adaptive frame-headroom thresholds.
func set_background_pacing(enabled: bool) -> void:
	if _background_pacing == enabled:
		return
	_background_pacing = enabled
	# AIMD/window state now lives in DSStreamDriver, which resets it on toggle.
	if ClassDB.class_exists("DSTextureCache"):
		var cache = Engine.get_singleton("DSTextureCache")
		if cache != null and cache.has_method("set_background_pacing"):
			cache.set_background_pacing(enabled)
	var ctx: Object = _native_context_for_frame()
	if ctx != null and _has_native_driver:
		ctx.set_stream_background_pacing(enabled)


## Returns true when active-gameplay background pacing is enabled.
func is_background_pacing() -> bool:
	return _background_pacing


## Valid ranges for every live-tunable pacing key. Dictionary order is also
## the canonical order used by get_pacing_config().
const _PACING_BOUNDS: Dictionary = {
	"gpu_loading_max_chunks_per_frame": [1, 32],
	"gpu_loading_budget_usec": [500, 20000],
	"gpu_bg_max_window_chunks": [1, 16],
	"gpu_bg_budget_usec": [250, 10000],
	"gpu_bg_default_chunk_bytes": [262144, 16777216],
	"gpu_pump_stride_mild": [1, 16],
	"gpu_pump_stride_heavy": [1, 32],
	"cpu_bg_max_items": [1, 128],
	"cpu_bg_max_bytes": [1048576, 134217728],
	"cpu_bg_max_bytes_per_call": [1048576, 67108864],
}

## Explicit preset values. PROFILE_CUSTOM is intentionally absent: it is a
## state marker, not a preset. Loading-screen throttles and the per-call CPU
## dispatch cap stay at BALANCED values in every preset.
const _STREAMING_PROFILE_PRESETS: Dictionary = {
	StreamingProfile.PROFILE_SMOOTH: {
		"gpu_loading_max_chunks_per_frame": 8,
		"gpu_loading_budget_usec": 5000,
		"gpu_bg_max_window_chunks": 1,
		"gpu_bg_budget_usec": 1000,
		"gpu_bg_default_chunk_bytes": 1 * 1024 * 1024,
		"gpu_pump_stride_mild": 4,
		"gpu_pump_stride_heavy": 10,
		"cpu_bg_max_items": 16,
		"cpu_bg_max_bytes": 16 * 1024 * 1024,
		"cpu_bg_max_bytes_per_call": 16 * 1024 * 1024,
	},
	StreamingProfile.PROFILE_BALANCED: {
		"gpu_loading_max_chunks_per_frame": 8,
		"gpu_loading_budget_usec": 5000,
		"gpu_bg_max_window_chunks": 4,
		"gpu_bg_budget_usec": 2000,
		"gpu_bg_default_chunk_bytes": 2 * 1024 * 1024,
		"gpu_pump_stride_mild": 3,
		"gpu_pump_stride_heavy": 8,
		"cpu_bg_max_items": 32,
		"cpu_bg_max_bytes": 32 * 1024 * 1024,
		"cpu_bg_max_bytes_per_call": 16 * 1024 * 1024,
	},
	StreamingProfile.PROFILE_FAST: {
		"gpu_loading_max_chunks_per_frame": 8,
		"gpu_loading_budget_usec": 5000,
		"gpu_bg_max_window_chunks": 8,
		"gpu_bg_budget_usec": 4000,
		"gpu_bg_default_chunk_bytes": 4 * 1024 * 1024,
		"gpu_pump_stride_mild": 2,
		"gpu_pump_stride_heavy": 4,
		"cpu_bg_max_items": 64,
		"cpu_bg_max_bytes": 64 * 1024 * 1024,
		"cpu_bg_max_bytes_per_call": 16 * 1024 * 1024,
	},
}


## Applies a named streaming preset. PROFILE_CUSTOM and unknown values are
## no-ops so callers cannot accidentally erase their own overrides.
func apply_streaming_profile(profile: int) -> void:
	if profile == StreamingProfile.PROFILE_CUSTOM or not _STREAMING_PROFILE_PRESETS.has(profile):
		return
	_streaming_profile = profile
	var preset: Dictionary = _STREAMING_PROFILE_PRESETS[profile]
	_apply_pacing_values(preset)


## Returns the active StreamingProfile value.
func get_streaming_profile() -> int:
	return _streaming_profile


## Applies partial, clamped overrides and switches to PROFILE_CUSTOM when at
## least one recognized key was supplied. Unknown keys are ignored.
func set_pacing_config(config: Dictionary) -> void:
	var applied := false
	_pacing_push_suppressed = true
	for key in _PACING_BOUNDS:
		if config.has(key):
			set(key, _clamp_pacing_value(key, config[key]))
			applied = true
	_pacing_push_suppressed = false
	var unknown: Array[String] = []
	for key in config:
		if not _PACING_BOUNDS.has(key):
			unknown.append(str(key))
	if not unknown.is_empty():
		push_warning(LOG_PREFIX + "DSRuntime: ignored unknown pacing key(s): " + ", ".join(PackedStringArray(unknown)))
	if applied:
		_streaming_profile = StreamingProfile.PROFILE_CUSTOM
		_clamp_active_windows()
	_push_pacing_config()


## Returns a fresh dictionary with the ten effective pacing values.
func get_pacing_config() -> Dictionary:
	var out: Dictionary = {}
	for key in _PACING_BOUNDS:
		out[key] = get(key)
	return out


func _apply_pacing_values(values: Dictionary) -> void:
	_pacing_push_suppressed = true
	for key in _PACING_BOUNDS:
		if values.has(key):
			set(key, _clamp_pacing_value(key, values[key]))
	_pacing_push_suppressed = false
	_clamp_active_windows()
	_push_pacing_config()


## Mirrors the validated preset values into the C++ stream driver.
func _push_pacing_config() -> void:
	if _pacing_push_suppressed:
		return
	var ctx: Object = _native_context_for_frame()
	if ctx != null and _has_native_driver:
		ctx.set_stream_pacing_config(get_pacing_config())


## Re-applies every caller-controlled native option, at boot and after a reload.
func _sync_native_state() -> void:
	var ctx: Object = _native_context_for_frame()
	if ctx == null:
		return
	if _has_native_driver:
		ctx.set_stream_pacing_config(get_pacing_config())
	if _has_native_driver:
		ctx.set_stream_background_pacing(_background_pacing)
	if _has_native_driver:
		ctx.set_stream_slice_debug(_slice_debug)


func _clamp_active_windows() -> void:
	_cpu_window_items = mini(_cpu_window_items, cpu_bg_max_items)
	_cpu_window_bytes = mini(_cpu_window_bytes, cpu_bg_max_bytes)
	_gpu_window_chunks = mini(_gpu_window_chunks, gpu_bg_max_window_chunks)


## Clears per-batch slice counters (called at benchmark start).
## Baseline + EMA intentionally survive so Play inherits menu calibration.
func reset_slice_stats() -> void:
	_warm_slices = 0
	_mild_slices = 0
	_heavy_slices = 0
	_drain_reported = true
	_smooth_streak = 2
	_gpu_pump_frames_since = 0
	_cpu_poll_cooldown_frames = 0
	_gpu_pump_cooldown_frames = 0
	_gpu_window_chunks = 1
	_cpu_window_init = false
	_cpu_pump_cooldown_frames = 0
	var ctx: Object = _native_context_for_frame()
	if ctx != null and _has_native_driver:
		ctx.reset_stream_slice_stats()


## Raw native stream stats, or an empty dictionary on older extension builds.
func _native_stream_stats() -> Dictionary:
	var ctx: Object = _native_context_for_frame()
	if ctx == null or not _has_native_driver:
		return {}
	return ctx.get_stream_slice_stats()


## Returns per-batch slice counts for the benchmark profiler.
func get_slice_stats() -> Dictionary:
	return _slice_stats_from(_native_stream_stats())


## Shared builder: callers with an already-fetched native snapshot avoid a
## second pull while keeping the public get_slice_stats() signature unchanged.
func _slice_stats_from(native: Dictionary) -> Dictionary:
	if not native.is_empty():
		return {
			"warm": int(native.get("warm", 0)),
			"mild": int(native.get("mild", 0)),
			"heavy": int(native.get("heavy", 0)),
			"label": String(native.get("label", _slice_label)),
		}
	return {"warm": _warm_slices, "mild": _mild_slices, "heavy": _heavy_slices, "label": _slice_label}


## Pull snapshot for HUD/menus: frame-time health plus the active preset state.
func get_streaming_health() -> Dictionary:
	_ensure_profiler_probed()
	var native: Dictionary = _native_stream_stats()
	var stats: Dictionary = _slice_stats_from(native)
	var gpu_ok: bool = false
	var ctx: Object = _native_context_for_frame()
	if ctx != null and ctx.is_initialized() and ctx.has_method("is_gpu_decompression_enabled"):
		gpu_ok = bool(ctx.is_gpu_decompression_enabled())
	var frame: Dictionary = {}
	if _has_frame_window_stats and _profiler != null:
		var raw: Variant = _profiler.call("get_frame_window_stats")
		if raw is Dictionary:
			frame = raw
	return {
		"label": stats.get("label", _slice_label),
		"ema_ms": float(native.get("ema_ms", _slice_ema_ms)),
		"baseline_ms": float(native.get("baseline_ms", _baseline_ema_ms)),
		"warm": int(stats.get("warm", 0)),
		"mild": int(stats.get("mild", 0)),
		"heavy": int(stats.get("heavy", 0)),
		"background_pacing": is_background_pacing(),
		"profile": get_streaming_profile(),
		"gpu_decompression_enabled": gpu_ok,
		"frame_window": frame,
	}


## Probes DSProfiler once; shared by the per-frame path and get_streaming_health().
func _ensure_profiler_probed() -> void:
	if _profiler_probed:
		return
	_profiler_probed = true
	if not ClassDB.class_exists("DSProfiler"):
		return
	_profiler = Engine.get_singleton("DSProfiler")
	if _profiler == null:
		return
	_has_frame_window = _profiler.has_method("record_frame") and _profiler.has_method("begin_load_window") and _profiler.has_method("end_load_window")
	_has_frame_window_stats = _profiler.has_method("get_frame_window_stats")


## True while this node is the node the scene tree resolves as /root/DSRuntime.
##
## The duplicate guard used to compare the node name, so a copy that also
## carried the name "DSRuntime" passed as primary and ran a second coordinator
## (own _process pump, own boot report, own GDExtensionManager listeners).
## Comparing the node identity makes any second instance an alias, whatever its
## name.
func _is_primary_runtime() -> bool:
	var loop: MainLoop = Engine.get_main_loop()
	if not (loop is SceneTree):
		return true
	var root: Window = (loop as SceneTree).root
	if root == null:
		return true
	var primary: Node = root.get_node_or_null("DSRuntime")
	return primary == null or primary == self


func _enter_tree() -> void:
	# Provide an in-tree alias for legacy scripts querying /root/DSBatchManager:
	if _is_primary_runtime():
		var loop: MainLoop = Engine.get_main_loop()
		if loop is SceneTree:
			var root: Window = (loop as SceneTree).root
			if root and not root.has_node("DSBatchManager"):
				var alias := Node.new()
				alias.name = "DSBatchManager"
				alias.set_script(load("res://addons/directstorage_accelerator/scripts/ds_batch_manager.gd"))
				root.add_child.call_deferred(alias)


## Initializes [DSContext] and reports the selected backend when the autoload
## enters the scene tree.
func _ready() -> void:
	_secondary_instance = not _is_primary_runtime()
	if _secondary_instance:
		# A secondary instance owns nothing: no initialization, no watchdog, no
		# GDExtensionManager or scene-tree listeners, and no per-frame pump.
		set_process(false)
		return
	_connect_non_dsgd_lightmap_warning()

	# Invalidate every native cache when the editor reloads the extension.
	var mgr: Object = Engine.get_singleton("GDExtensionManager")
	if mgr != null:
		if mgr.has_signal("extension_loaded"):
			mgr.connect("extension_loaded", _on_extension_reloaded)
			_reload_signals_connected = true
		if mgr.has_signal("extensions_reloaded"):
			mgr.connect("extensions_reloaded", _on_extension_reloaded)
			_reload_signals_connected = true

	if ClassDB.class_exists("DSContext"):
		# Apply a staged runtime before the first DirectStorage call. No-op
		# outside the editor and when nothing is pending.
		if OS.has_feature("editor") and ResourceLoader.exists(RUNTIME_INSTALLER_PATH):
			var installer: Script = load(RUNTIME_INSTALLER_PATH)
			if installer and installer.has_method("apply_pending"):
				installer.apply_pending()
		var ctx = Engine.get_singleton("DSContext")
		if ctx:
			ctx.initialize_ds()
			_sync_native_state()
			print(LOG_PREFIX + "Autoload initialized. Active Backend: ", ctx.get_active_backend_name())
	else:
		push_error(LOG_PREFIX + "GDExtension ClassDB entry 'DSContext' not found. Ensure GDExtension library is built and deployed.")
		if not OS.has_feature("editor"):
			_fail_boot(
				"missing_extension",
				"A required game component is missing:\n" +
				"'directstorage_accelerator' library was not found.\n\n" +
				"Please verify game file integrity.",
				"Missing Component"
			)
			return

	# Verification of bundled texture archive when exported with bundle_dspkg.
	# Deliberately loader-independent (no C++ popup during resource loads):
	# the autoload owns the player-facing missing-archive and decryption UX at startup.
	var archive_entries: int = 0
	if not OS.has_feature("editor"):
		if bool(ProjectSettings.get_setting("dsgd_extension/bundle_dspkg", false)):
			var archive_name := String(ProjectSettings.get_setting("dsgd_extension/archive_name", "textures.dspkg"))
			if archive_name.is_empty():
				archive_name = "textures.dspkg"
			var exe_dir := OS.get_executable_path().get_base_dir()
			var candidates: Array[String] = ["res://" + archive_name]
			if archive_name != "textures.dspkg":
				candidates.append("res://textures.dspkg")
			if not exe_dir.is_empty():
				candidates.append(exe_dir.path_join(archive_name))
				if archive_name != "textures.dspkg":
					candidates.append(exe_dir.path_join("textures.dspkg"))
			var glob_path := ProjectSettings.globalize_path("res://" + archive_name)
			if not candidates.has(glob_path):
				candidates.append(glob_path)
			if archive_name != "textures.dspkg":
				var glob_default := ProjectSettings.globalize_path("res://textures.dspkg")
				if not candidates.has(glob_default):
					candidates.append(glob_default)

			var candidate_found := false
			var candidate_path := ""
			for candidate in candidates:
				if not candidate.is_empty() and FileAccess.file_exists(candidate):
					candidate_found = true
					candidate_path = candidate
					break

			if not candidate_found:
				var candidate_list := "'" + "', '".join(candidates) + "'"
				print(LOG_PREFIX + "Archive '", archive_name, "' not found. Searched candidates: ", candidate_list, ".")
				var err_msg := "Missing required game asset archive: '" + archive_name + "'.\n\nPlease verify game file integrity or reinstall the game."
				push_error(LOG_PREFIX + "FATAL: " + err_msg)
				_fail_boot("missing_archive", err_msg, "Missing Game Files")
				return
			if ClassDB.class_exists("DSPkg"):
				var probe: RefCounted = ClassDB.instantiate("DSPkg")
				if probe != null and probe.has_method("open"):
					# The native open() acquires the key from res://.dspkg/toc.key
					# itself; the runtime never supplies one. The archive id comes
					# from the export contract and rejects a mixed-export pairing.
					var archive_id: int = int(ProjectSettings.get_setting("dsgd_extension/archive_id", 0))
					var open_err: Error = probe.call("open", candidate_path, archive_id)
					if open_err != OK:
						var reason := "archive_unreadable"
						var title := "Corrupt Game Files"
						var open_msg := "Failed to open game asset archive: '" + archive_name + "' (" + error_string(open_err) + ").\n\nPlease verify game file integrity or reinstall the game."
						if open_err == ERR_UNAUTHORIZED:
							reason = "archive_unauthorized"
							title = "Decryption Error"
							open_msg = "Failed to decrypt game asset archive: '" + archive_name + "'.\n\nNo valid decryption key was found. Please verify game file integrity or reinstall the game."
						elif open_err == ERR_FILE_UNRECOGNIZED:
							reason = "archive_pairing_mismatch"
							title = "Mismatched Game Files"
							open_msg = "Game asset archive does not match this build: '" + archive_name + "'.\n\nThe archive and the game files come from different exports. Reinstall the game or re-export it."
						push_error(LOG_PREFIX + "FATAL: " + open_msg)
						_fail_boot(reason, open_msg, title)
						return
					if probe.has_method("get_entry_count"):
						archive_entries = int(probe.call("get_entry_count"))
		else:
			print(LOG_PREFIX + "Textures are packaged in PCK (bundle_dspkg disabled); operating in CPU decompression mode.")
		_report_boot_ok(archive_entries)


## Prints the machine-readable success verdict when the boot was asked to
## validate (`--dspkg-validate=<mode>` or `DSPKG_VALIDATE`) or to be verbose
## (`DSPKG_BOOT_VERBOSE=1`). A plain successful boot stays silent.
##
## Only exported players report: the editor has no bundled archive to verify,
## and an `ok` line there would describe a boot the release gate never ran.
## The static guard keeps the verdict to one line per process because CI
## treats a duplicate `status=ok` as a failure.
func _report_boot_ok(p_entry_count: int) -> void:
	if _requested_validate_mode().is_empty() and OS.get_environment("DSPKG_BOOT_VERBOSE") != "1":
		return
	if _boot_ok_reported:
		return
	_boot_ok_reported = true
	_emit_boot_line(
		"%s status=ok mode=%s entries=%d key_id=%s"
		% [BOOT_SENTINEL, _boot_mode(), p_entry_count, _boot_key_id()]
	)


## Returns the validate mode requested by the caller, or an empty string when
## the boot was not asked to validate. Only user arguments are scanned:
## `OS.get_cmdline_args()` is empty in an exported player, so the switch would
## never be seen there. `DSPKG_VALIDATE` is the environment fallback.
func _requested_validate_mode() -> String:
	for arg in OS.get_cmdline_user_args():
		if arg.begins_with(BOOT_VALIDATE_ARG):
			var arg_mode := arg.substr(BOOT_VALIDATE_ARG.length()).strip_edges()
			if _is_validate_mode(arg_mode):
				return arg_mode
	var env_mode := OS.get_environment("DSPKG_VALIDATE").strip_edges()
	if _is_validate_mode(env_mode):
		return env_mode
	return ""


## True for the two archive modes the sentinel can report.
func _is_validate_mode(mode: String) -> bool:
	return mode == BOOT_MODE_PROTECTED or mode == BOOT_MODE_UNPROTECTED


## Archive mode reported by the sentinel: the validate argument when present
## (the gate states the mode it expects), otherwise what the export published
## through `dsgd_extension/protected`.
func _boot_mode() -> String:
	var requested := _requested_validate_mode()
	if not requested.is_empty():
		return requested
	if bool(ProjectSettings.get_setting("dsgd_extension/protected", false)):
		return BOOT_MODE_PROTECTED
	return BOOT_MODE_UNPROTECTED


## Key id of the key committed while the archive was opened, or `none` for a
## plaintext archive (no key is involved, and a source build's baked key is not
## part of the shipped contract).
func _boot_key_id() -> String:
	if not bool(ProjectSettings.get_setting("dsgd_extension/protected", false)):
		return "none"
	if not ClassDB.class_exists("DSPkg"):
		return "none"
	var bridge := load(DSPKG_STATIC_PATH) as GDScript
	if bridge == null:
		return "none"
	var key_id := String(bridge.call("get_global_key_id"))
	return "none" if key_id.is_empty() else key_id


## Writes one sentinel line to stdout and, when `DSPKG_VALIDATE_OUT` is set, to
## that file as well. The line is emitted before any alert so a headless gate
## reads the verdict even when a dialog is about to block or the process quits.
func _emit_boot_line(line: String) -> void:
	print(line)
	var sink := OS.get_environment("DSPKG_VALIDATE_OUT").strip_edges()
	if sink.is_empty():
		return
	var file := FileAccess.open(sink, FileAccess.READ_WRITE)
	if file == null:
		file = FileAccess.open(sink, FileAccess.WRITE)
	if file == null:
		push_warning(LOG_PREFIX + "Cannot append the boot sentinel to DSPKG_VALIDATE_OUT: " + sink)
		return
	file.seek_end()
	file.store_line(line)
	file.close()


## Reports an unrecoverable startup failure and exits.
##
## The sentinel line and the `DSPKG_VALIDATE_OUT` entry are written before any
## alert: CI reads them, and a dialog would only block. Headless runs must never
## call `OS.alert()`: it waits for a human to dismiss it (Godot quirk Q64), so
## CI and `--headless` runs would hang until an external timeout kills them.
## `DSPKG_NO_ALERT=1` forces that path even when a display is present.
##
## The verdict is diagnostic: this only quits with the code, it never pauses the
## tree or frees siblings, so later autoloads and the main scene still run and a
## later `quit(0)` can override the exit code. That override is why the code is
## recorded here and re-applied in `_exit_tree`.
func _fail_boot(reason: String, message: String, title: String, code: int = 1) -> void:
	_emit_boot_line("%s status=fail reason=%s mode=%s" % [BOOT_SENTINEL, reason, _boot_mode()])
	printerr(LOG_PREFIX, message.replace("\n", " "))
	if not _is_non_interactive():
		if get_tree() and get_tree().root:
			get_tree().root.hide()
		OS.alert(message, title)
	if get_tree():
		_boot_failure_code = code
		get_tree().quit(code)


## Re-applies the failure exit code after everything else has run. The engine
## reads the process code once at shutdown, so writing it here is the last word;
## see `_boot_failure_code` for why the first write does not survive.
## Opt-in (default on) diagnostic for baked lightmaps that the engine imported
## as .ctexarray / CompressedTexture2DArray instead of DirectStorage layered
## assets, typically because a LightmapGI re-bake overwrote the importer.
func _connect_non_dsgd_lightmap_warning() -> void:
	if _lightmap_node_added_connected:
		return
	if not bool(ProjectSettings.get_setting("dsgd_extension/warn_on_non_dsgd_lightmaps", true)):
		return
	var tree: SceneTree = get_tree()
	if tree == null or tree.node_added.is_connected(_on_node_added_warning_check):
		return
	tree.node_added.connect(_on_node_added_warning_check)
	_lightmap_node_added_connected = true


func _on_node_added_warning_check(node: Node) -> void:
	# No static LightmapGI / LightmapGIData type annotations here: stripped
	# release templates do not register those editor-side classes at parse time,
	# which would break this autoload in exported builds.
	if not node.is_class("LightmapGI"):
		return
	var data = node.get("light_data")
	if data == null:
		return
	var key := str(data.get_path()) if not str(data.get_path()).is_empty() else str(node.get_path())
	if _non_dsgd_lightmap_warned.has(key):
		return
	var layers: Array = []
	var light_textures = data.get("lightmap_textures")
	var shadow_textures = data.get("shadowmask_textures")
	if light_textures is Array:
		layers.append_array(light_textures)
	if shadow_textures is Array:
		layers.append_array(shadow_textures)
	for layer in layers:
		if layer != null and layer.is_class("CompressedTexture2DArray"):
			_non_dsgd_lightmap_warned[key] = true
			push_warning(LOG_PREFIX + "LightmapGI '%s' uses a .ctexarray lightmap (%s). It was baked with Godot's 2d_array_texture importer instead of DirectStorage; select the DirectStorage Texture2DArray importer in the Import dock or run the Migration Tool." % [str(node.get_path()), str(layer.get_path())])
			return


func _exit_tree() -> void:
	for entry in _active_slicers:
		var slicer: Object = entry.get("slicer", null)
		if slicer != null and is_instance_valid(slicer):
			slicer.call("cancel")
	_active_slicers.clear()
	if _lightmap_node_added_connected:
		var tree: SceneTree = get_tree()
		if tree != null and tree.node_added.is_connected(_on_node_added_warning_check):
			tree.node_added.disconnect(_on_node_added_warning_check)
		_lightmap_node_added_connected = false
	if _boot_failure_code <= 0:
		return
	var loop: MainLoop = Engine.get_main_loop()
	if loop is SceneTree:
		(loop as SceneTree).quit(_boot_failure_code)


## True when no human is available to dismiss an `OS.alert()` dialog.
##
## A validation run is machine-driven by definition, so `--dspkg-validate=*`
## (or `DSPKG_VALIDATE`) counts as non-interactive even when a display server
## is present: the gate would otherwise block on a modal nobody dismisses.
func _is_non_interactive() -> bool:
	if OS.get_environment("DSPKG_NO_ALERT") == "1":
		return true
	if not _requested_validate_mode().is_empty():
		return true
	return DisplayServer.get_name() == "headless"


## Drives the async stream queue once per frame. Stream-only: never touches
## the sync loader queue (`flush_batch` / `flush_batch_async` are NEVER
## called here) and never blocks (`wait_for_completion` is NEVER called).
func _process(delta: float) -> void:
	# Defensive: _ready disables processing on a secondary instance, but the
	# coordinator must never pump twice even if something re-enables it.
	if _secondary_instance:
		return
	PRELOADER_SCRIPT.tick_prewarm_boot_capture()

	var ctx: Object = _native_context_for_frame()
	if ctx == null or not ctx.is_initialized():
		_poll_scene_prewarms()
		_poll_scene_slicers()
		return
	# Single compatibility guard for older extension binaries. The native
	# pump is the only async path now; without it sync loads still work.
	if not _has_native_driver:
		if not _stream_api_missing_warned:
			_stream_api_missing_warned = true
			push_warning(LOG_PREFIX + "DSRuntime: tick_stream API missing; async prewarm disabled, sync loads unaffected.")
		_poll_scene_prewarms()
		_poll_scene_slicers()
		return
	var streaming_active: bool = _is_streaming_active()
	if ctx.tick_stream(delta, streaming_active):
		_publish_pressure_label(ctx)
	_poll_prewarm_progress(ctx)
	_poll_scene_prewarms()
	_poll_scene_slicers()


## True while a tracked tag, scene prewarm, or frame-sliced scene mount is
## active. Slicers tick after tick_stream(), so standalone mount spikes would
## otherwise pollute the idle baseline.
func _is_streaming_active() -> bool:
	return (
		not _tracked_tags.is_empty()
		or not _scene_prewarms.is_empty()
		or not _active_slicers.is_empty()
	)


## Derives every cached capability from one context, called at boot and on reload.
func _refresh_native_bindings() -> void:
	_native_context = null
	_has_native_driver = false
	_has_prewarm_api = false
	if not ClassDB.class_exists("DSContext"):
		return
	var ctx: Object = Engine.get_singleton("DSContext")
	if ctx == null:
		return
	_native_context = ctx
	_has_native_driver = ctx.has_method("tick_stream")
	_has_prewarm_api = ctx.has_method("get_prewarm_progress") and ctx.has_method("is_prewarm_complete")


## Returns the cached context, refreshing only when it is missing or invalid.
func _native_context_for_frame() -> Object:
	if _native_context != null and is_instance_valid(_native_context):
		return _native_context
	_refresh_native_bindings()
	return _native_context


## Rebuilds all native caches after an extension reload in the editor.
func _on_extension_reloaded() -> void:
	_refresh_native_bindings()
	_sync_native_state()
	_profiler = null
	_profiler_probed = false
	_has_frame_window = false
	_has_frame_window_stats = false


## Publishes slice-label transitions from the native driver as Godot signals.
## Called only when tick_stream() reports a transition, so idle frames allocate
## no Dictionary or Variant objects here.
func _publish_pressure_label(ctx: Object) -> void:
	var label: String = String(ctx.get_stream_pressure_label())
	if label.is_empty() or label == _slice_label:
		return
	_slice_label = label
	streaming_pressure_changed.emit(label, float(ctx.get_stream_slice_ema_ms()))


## Polls tracked tags and emits `prewarm_progress` / `prewarm_finished`.
## Completion is decided by `DSPreloader.is_prewarm_complete()`, so a tag whose
## requests are done but whose cache builds are still pending is not finished yet.
func _poll_prewarm_progress(ctx: Object) -> void:
	if _tracked_tags.is_empty():
		return
	if not _has_prewarm_api or not _has_prewarm_api:
		# A build without the prewarm API can never prove a tag finished, and a
		# tracked tag keeps `streaming_active` true, which would hold the
		# frame-time window open for the rest of the session. Progress is
		# unobservable here anyway, so drop the watch after one warning.
		if not _prewarm_api_missing_warned:
			_prewarm_api_missing_warned = true
			push_warning(LOG_PREFIX + "DSRuntime: prewarm progress API missing; clearing the tag watch (progress cannot be polled).")
		_tracked_tags.clear()
		return
	for tag in _tracked_tags.keys():
		var progress: Vector2i = ctx.get_prewarm_progress(tag)
		var last: Vector2i = _tracked_tags[tag]
		if last.x >= 0 and progress.x < last.x:
			progress.x = last.x
		if last.y >= 0 and progress.y < last.y:
			progress.y = last.y
		if progress != last:
			_tracked_tags[tag] = progress
			prewarm_progress.emit(tag, progress.x, progress.y)
		if PRELOADER_SCRIPT.is_prewarm_complete(tag):
			_tracked_tags.erase(tag)
			_finished_tags[tag] = true
			prewarm_finished.emit(tag)


func _emit_scene_prewarm_progress(scene_tag: int, entry: Dictionary, stage_name: String, progress: float) -> void:
	var clamped: float = clampf(progress, 0.0, 1.0)
	var last_stage: String = String(entry["last_stage"])
	var last_progress: float = float(entry["last_progress"])
	if stage_name != last_stage or absf(clamped - last_progress) >= SCENE_PROGRESS_EPSILON:
		entry["last_stage"] = stage_name
		entry["last_progress"] = clamped
		scene_prewarm_progress.emit(scene_tag, stage_name, clamped)


func _finish_scene_prewarm(scene_tag: int, scene_path: String, packed: PackedScene) -> void:
	var now_msec: int = Time.get_ticks_msec()
	var entry: Dictionary = _scene_prewarms.get(scene_tag, {})
	var timings: Dictionary = _compute_scene_prewarm_timings(entry, now_msec)
	var raw_textures_done: int = int(entry.get("textures_done_msec", -1))
	if raw_textures_done < 0:
		raw_textures_done = now_msec
	var raw_scene_started: int = int(entry.get("scene_started_msec", -1))
	if raw_scene_started < 0:
		raw_scene_started = now_msec
	var record: Dictionary = {
		"scene_path": scene_path,
		"complete": packed != null,
		"cancelled": bool(entry.get("cancelled", false)),
		"tex_tag": int(entry.get("tex_tag", 0)),
		"timings": timings,
		"queued_ms": float(timings.get("queued_ms", 0.0)),
		"textures_ms": float(timings.get("textures_ms", 0.0)),
		"scene_ms": float(timings.get("scene_ms", 0.0)),
		"mount_ms": float(timings.get("mount_ms", 0.0)),
		"created_msec": int(entry.get("created_msec", now_msec)),
		"textures_started_msec": int(entry.get("textures_started_msec", now_msec)),
		"textures_done_msec": raw_textures_done,
		"scene_started_msec": raw_scene_started,
		"scene_done_msec": now_msec,
	}
	if packed != null:
		_scene_prewarm_results[scene_tag] = packed
	_remember_completed_scene_prewarm(scene_tag, record)
	_scene_prewarms.erase(scene_tag)
	scene_prewarm_finished.emit(scene_tag, scene_path, packed)


## Harvests completed WorkerThreadPool prep tasks for active scene prewarms.
func _harvest_scene_prewarm_prep() -> void:
	if _scene_prewarms.is_empty():
		return
	var ctx: Object = _native_context_for_frame()
	if ctx == null or not _has_native_driver:
		return
	var deltas: Array = ctx.take_completed_scene_preps()
	for delta in deltas:
		var scene_tag: int = int(delta.get("scene_tag", 0))
		if not _scene_prewarms.has(scene_tag):
			continue
		var entry: Dictionary = _scene_prewarms[scene_tag]
		if int(entry["stage"]) != _ScenePrewarmStage.STAGE_TEXTURE_PREWARM:
			continue
		entry["prep_task_id"] = -1
		var resolved_tag: int = int(delta.get("tex_tag", 0))
		entry["tex_tag"] = resolved_tag
		var delta_tail: Variant = delta.get("tail_paths", null)
		if delta_tail is PackedStringArray or delta_tail is Array:
			entry["tail_paths"] = PackedStringArray(delta_tail)
		if resolved_tag > 0:
			track_prewarm(resolved_tag)
			if bool(entry["cancelled"]):
				PRELOADER_SCRIPT.cancel_prewarm(resolved_tag)


## Starts the streamed tail of a boot-split scene prewarm without gating the
## scene_prewarm_finished signal. Called once when Stage 2 begins.
func _start_scene_prewarm_tail(scene_tag: int, entry: Dictionary) -> void:
	if bool(entry.get("tail_started", false)):
		return
	entry["tail_started"] = true
	var tail: PackedStringArray = entry.get("tail_paths", PackedStringArray())
	if tail.is_empty():
		return
	var chunk_size: int = int(entry.get("chunk_size", 16))
	var prefer_gpu: bool = bool(entry.get("prefer_gpu", true))
	var max_chunk_bytes: int = int(entry.get("max_chunk_bytes", 0))
	var tag: int = 0
	if bool(entry.get("use_gpu", false)):
		tag = PRELOADER_SCRIPT.prewarm_gpu_async(tail, chunk_size, prefer_gpu, max_chunk_bytes)
	else:
		tag = PRELOADER_SCRIPT.prewarm_async(tail)
	entry["tail_tag"] = tag
	if tag > 0:
		track_prewarm(tag)
		if bool(entry.get("cancelled", false)):
			PRELOADER_SCRIPT.cancel_prewarm(tag)


## Advances active scene prewarms: Stage 1 (DirectStorage texture prewarm)
## waits for `is_prewarm_complete(tex_tag)` before starting Stage 2
## (`ResourceLoader.load_threaded_request` with `use_sub_threads = false` per Q40
## and `CACHE_MODE_REUSE` per Q14). Stage 2 cancellations drain via Q42.
func _poll_scene_prewarms() -> void:
	if _scene_prewarms.is_empty():
		return
	_harvest_scene_prewarm_prep()
	for scene_tag in _scene_prewarms.keys():
		if not _scene_prewarms.has(scene_tag):
			continue
		var entry: Dictionary = _scene_prewarms[scene_tag]
		var scene_path: String = String(entry["scene_path"])
		var stage: int = int(entry["stage"])
		if stage == _ScenePrewarmStage.STAGE_TEXTURE_PREWARM:
			if int(entry.get("prep_task_id", -1)) != -1:
				continue
			var tex_tag: int = int(entry["tex_tag"])
			if bool(entry["cancelled"]):
				if tex_tag <= 0 or PRELOADER_SCRIPT.is_prewarm_complete(tex_tag):
					_finish_scene_prewarm(scene_tag, scene_path, null)
					continue
			var frac: float = 0.0
			if tex_tag > 0:
				var tex_prog: Vector2i = PRELOADER_SCRIPT.get_prewarm_progress(tex_tag)
				if tex_prog.y > 0:
					frac = clampf(float(tex_prog.x) / float(tex_prog.y), 0.0, 1.0)
			_emit_scene_prewarm_progress(scene_tag, entry, "textures", frac * 0.5)
			if tex_tag <= 0 or PRELOADER_SCRIPT.is_prewarm_complete(tex_tag):
				var err: Error = ResourceLoader.load_threaded_request(scene_path, "PackedScene", false, ResourceLoader.CACHE_MODE_REUSE)
				if err != OK:
					push_warning(LOG_PREFIX + "DSRuntime: load_threaded_request failed for '", scene_path, "' (err=", err, ").")
					_finish_scene_prewarm(scene_tag, scene_path, null)
					continue
				var scene_transition_msec: int = Time.get_ticks_msec()
				entry["textures_done_msec"] = scene_transition_msec
				entry["scene_started_msec"] = scene_transition_msec
				entry["stage"] = _ScenePrewarmStage.STAGE_THREADED_SCENE_LOAD
				entry["stage_name"] = "scene"
				_emit_scene_prewarm_progress(scene_tag, entry, "scene", 0.5)
				_start_scene_prewarm_tail(scene_tag, entry)
				stage = _ScenePrewarmStage.STAGE_THREADED_SCENE_LOAD
		if stage == _ScenePrewarmStage.STAGE_THREADED_SCENE_LOAD:
			var progress_arr: Array = []
			var status: ResourceLoader.ThreadLoadStatus = ResourceLoader.load_threaded_get_status(scene_path, progress_arr)
			if status == ResourceLoader.THREAD_LOAD_IN_PROGRESS:
				var p: float = float(progress_arr[0]) if not progress_arr.is_empty() else 0.0
				_emit_scene_prewarm_progress(scene_tag, entry, "scene", 0.5 + clampf(p, 0.0, 1.0) * 0.5)
			elif status == ResourceLoader.THREAD_LOAD_LOADED:
				var packed: PackedScene = ResourceLoader.load_threaded_get(scene_path) as PackedScene
				_emit_scene_prewarm_progress(scene_tag, entry, "done", 1.0)
				_finish_scene_prewarm(scene_tag, scene_path, packed)
			else:
				push_warning(LOG_PREFIX + "DSRuntime: threaded scene load failed for '", scene_path, "' (status=", status, ").")
				_finish_scene_prewarm(scene_tag, scene_path, null)
		elif stage == _ScenePrewarmStage.STAGE_CANCELLING_SCENE_LOAD:
			var status: ResourceLoader.ThreadLoadStatus = ResourceLoader.load_threaded_get_status(scene_path)
			if status == ResourceLoader.THREAD_LOAD_IN_PROGRESS:
				var cur_prog: float = float(entry["last_progress"])
				_emit_scene_prewarm_progress(scene_tag, entry, "cancelling", cur_prog if cur_prog >= 0.0 else 0.5)
			else:
				if status == ResourceLoader.THREAD_LOAD_LOADED:
					var discarded: Resource = ResourceLoader.load_threaded_get(scene_path)
					discarded = null
				_finish_scene_prewarm(scene_tag, scene_path, null)


## Registers a [DSSceneSlicer] to be ticked automatically once per frame until
## it finishes or is cancelled.
func register_scene_slicer(slicer: RefCounted, budget_usec: int = 4000) -> void:
	if slicer == null or not is_instance_valid(slicer):
		return
	for entry in _active_slicers:
		if entry.get("slicer", null) == slicer:
			return
	_active_slicers.append({
		"slicer": slicer,
		"budget_usec": maxi(0, budget_usec),
	})


## Removes a [DSSceneSlicer] from per-frame driving.
func unregister_scene_slicer(slicer: RefCounted) -> void:
	for i in range(_active_slicers.size() - 1, -1, -1):
		if _active_slicers[i].get("slicer", null) == slicer:
			_active_slicers.remove_at(i)


func _poll_scene_slicers() -> void:
	if _active_slicers.is_empty():
		return
	var snapshot: Array[Dictionary] = _active_slicers.duplicate()
	var to_remove: Array[Object] = []
	for entry in snapshot:
		var slicer: Object = entry.get("slicer", null)
		if slicer == null or not is_instance_valid(slicer):
			to_remove.append(slicer)
			continue
		if bool(slicer.call("is_done")) or int(slicer.call("get_phase")) == 0:
			to_remove.append(slicer)
			continue
		var budget: int = int(entry.get("budget_usec", 4000))
		var done: bool = bool(slicer.call("tick", budget))
		if done or int(slicer.call("get_phase")) == 0:
			to_remove.append(slicer)
	if not to_remove.is_empty():
		for i in range(_active_slicers.size() - 1, -1, -1):
			var s: Object = _active_slicers[i].get("slicer", null)
			if s == null or not is_instance_valid(s) or to_remove.has(s):
				_active_slicers.remove_at(i)


## Shuts down [DSContext] before the autoload is deleted.
func _notification(what: int) -> void:
	if what == NOTIFICATION_PREDELETE:
		if _reload_signals_connected:
			var mgr: Object = Engine.get_singleton("GDExtensionManager")
			if mgr != null:
				if mgr.has_signal("extension_loaded") and mgr.is_connected("extension_loaded", _on_extension_reloaded):
					mgr.disconnect("extension_loaded", _on_extension_reloaded)
				if mgr.has_signal("extensions_reloaded") and mgr.is_connected("extensions_reloaded", _on_extension_reloaded):
					mgr.disconnect("extensions_reloaded", _on_extension_reloaded)
			_reload_signals_connected = false
		# Stage 1 prep tasks are owned by DSPreloader and joined in its shutdown.
		# Stream flush, CPU pump and CPU poll task IDs are owned by the native
		# stream driver and joined by DSContext::shutdown_ds() below.
		if ClassDB.class_exists("DSContext"):
			var ctx = Engine.get_singleton("DSContext")
			if ctx and ctx.is_initialized():
				ctx.shutdown_ds()
