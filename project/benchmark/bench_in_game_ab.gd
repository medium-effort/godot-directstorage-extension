extends SceneTree

## In-game loader-path A/B benchmark (opt-in, never a test).
##
## Loads the same chunked .dstex fixtures through DSResourceFormatLoader, then
## renders them in a simple scene while recording load time and frame times.
## The arm is selected before DSContext initialization:
##   gpu       default GPU path
##   gpu_ref   GPU with DisableGpuDecompressionMetacommand (reference path)
##   cpu       disable_gpu_decompression (loader CPU path)
##   software  force_software_fallback (software backend)
##
## Generate fixtures first:
##   godot --path project --rendering-driver d3d12 ^
##     -s res://benchmark/bench_chunked_upload.gd -- --generate --chunk-list=256 --count=8
##
## Run one arm:
##   godot --path project --rendering-driver d3d12 ^
##     -s res://benchmark/bench_in_game_ab.gd -- --arm=gpu --count=8 --duration=8
##
## The runner .vscode/run_in_game_ab.ps1 generates the fixtures and runs all arms.

const DEFAULT_CHUNK_KB := 256

var _args := {}
var _exit := 0
var _ctx: Variant = null


func _initialize() -> void:
	_args = _parse(OS.get_cmdline_user_args())
	await _run()
	quit(_exit)


func _parse(argv: PackedStringArray) -> Dictionary:
	var out := {}
	for arg in argv:
		if arg.begins_with("--") and arg.contains("="):
			var kv := arg.substr(2).split("=", true, 1)
			if kv.size() == 2:
				out[kv[0]] = kv[1]
	return out


func _fail(message: String) -> void:
	push_error("[BenchInGame] " + message)
	print("[BenchInGame] FAIL ", message)
	_exit = 1


func _percentile(sorted_values: Array, percent: float) -> float:
	if sorted_values.is_empty():
		return 0.0
	var index := int(round((percent / 100.0) * float(sorted_values.size() - 1)))
	index = clampi(index, 0, sorted_values.size() - 1)
	return sorted_values[index]


func _run() -> void:
	if not ClassDB.class_exists("DSContext"):
		_fail("DSContext is not registered")
		return
	_ctx = Engine.get_singleton("DSContext")
	if _ctx == null:
		_fail("DSContext singleton unavailable")
		return

	var arm := String(_args.get("arm", "gpu"))
	# Zstd arms read the zstd/ fixture subfolder and need the loader gate open.
	# The four GDeflate arms keep the shipped default (gate closed, Zstd payloads
	# would decode on the CPU) so their numbers stay comparable to earlier runs.
	var is_zstd_arm := arm.begins_with("zstd")
	var chunk_kb := int(_args.get("chunk-kb", DEFAULT_CHUNK_KB))
	var default_fixtures := "res://.godot/bench_tmp/chunk_%d" % chunk_kb
	if is_zstd_arm:
		default_fixtures = default_fixtures.path_join("zstd")
	var fixtures := String(_args.get("fixtures", default_fixtures))
	var count := maxi(1, int(_args.get("count", 8)))
	var duration_sec := maxf(1.0, float(_args.get("duration", 8.0)))
	var staging_mb := int(_args.get("staging-mb", 0))
	var warmup_frames := maxi(1, int(_args.get("warmup-frames", 30)))
	var out_path := String(_args.get("out", "res://.godot/bench_in_game_%s.json" % arm))

	ProjectSettings.set_setting("dsgd_extension/use_gpu_zstd_decompression", is_zstd_arm)
	if staging_mb > 0:
		ProjectSettings.set_setting("dsgd_extension/staging_buffer_size_mb", staging_mb)
	_ctx.call("set_disable_gpu_decompression", false)
	_ctx.call("set_disable_gpu_decompression_metacommand", false)
	_ctx.call("set_force_software_fallback", false)
	if arm == "cpu" or arm == "zstd_cpu":
		_ctx.call("set_disable_gpu_decompression", true)
	elif arm == "gpu_ref" or arm == "zstd_ref":
		_ctx.call("set_disable_gpu_decompression_metacommand", true)
	elif arm == "software":
		_ctx.call("set_force_software_fallback", true)
	elif arm != "gpu" and arm != "zstd":
		_fail("unknown arm '%s'" % arm)
		return

	_ctx.call("shutdown_ds")
	if not bool(_ctx.call("initialize_ds")):
		_fail("initialize_ds failed for arm '%s'" % arm)
		return
	for _i in 3:
		await process_frame

	var backend := String(_ctx.call("get_active_backend_name"))
	var d3d12 := bool(_ctx.call("is_d3d12_backend"))
	var gpu_enabled := bool(_ctx.call("is_gpu_decompression_enabled"))
	var gpu_tier := int(_ctx.call("get_gpu_decompression_support_tier"))

	var paths: Array[String] = []
	for i in count:
		var path := fixtures.path_join("tex_%04d.dstex" % i)
		if not FileAccess.file_exists(path):
			_fail("missing fixture '%s' (generate with bench_chunked_upload.gd)" % path)
			return
		paths.append(path)

	var textures: Array[Texture2D] = []
	var load_start := Time.get_ticks_usec()
	for path in paths:
		var texture := ResourceLoader.load(path, "Texture2D", ResourceLoader.CACHE_MODE_IGNORE) as Texture2D
		if texture == null:
			_fail("loader returned null for '%s'" % path)
			return
		textures.append(texture)
	var load_ms := float(Time.get_ticks_usec() - load_start) / 1000.0

	var loader_stats: Dictionary = _ctx.call("get_capability_report")
	var gpu_loads := int(loader_stats.get("loader_gpu_loads", 0))
	var fallbacks: Dictionary = loader_stats.get("loader_cpu_fallbacks", {})

	var scene_root := Node2D.new()
	root.add_child(scene_root)
	for i in textures.size():
		var sprite := Sprite2D.new()
		sprite.texture = textures[i]
		sprite.scale = Vector2(0.0625, 0.0625)
		sprite.position = Vector2(float(i % 4) * 140.0, float(i / 4) * 140.0)
		scene_root.add_child(sprite)

	for _i in warmup_frames:
		await process_frame

	var samples: Array[float] = []
	var last := Time.get_ticks_usec()
	var end_at: int = last + int(duration_sec * 1000000.0)
	while Time.get_ticks_usec() < end_at:
		await process_frame
		var now := Time.get_ticks_usec()
		samples.append(float(now - last) / 1000.0)
		last = now

	var sorted_samples := samples.duplicate()
	sorted_samples.sort()
	var total_ms := 0.0
	var hitches := 0
	for value in samples:
		total_ms += value
		if value > 33.3:
			hitches += 1
	var avg_ms := total_ms / maxf(float(samples.size()), 1.0)
	var p50 := _percentile(sorted_samples, 50.0)
	var p95 := _percentile(sorted_samples, 95.0)
	var p99 := _percentile(sorted_samples, 99.0)
	var one_percent_low_fps := 1000.0 / maxf(p99, 0.001)
	var texture_bytes := count * 2048 * 2048 * 4
	var load_mib_s := (float(texture_bytes) / 1048576.0) / maxf(load_ms / 1000.0, 0.000001)

	var result := {
		"arm": arm,
		"codec": "zstd" if is_zstd_arm else "gdeflate",
		"backend": backend,
		"d3d12": d3d12,
		"gpu_decompression_enabled": gpu_enabled,
		"gdeflate_tier": gpu_tier,
		"use_gpu_zstd_decompression": is_zstd_arm,
		"staging_mb": int(_ctx.call("get_staging_buffer_size_mb")),
		"chunk_kb": chunk_kb,
		"textures": count,
		"texture_bytes": texture_bytes,
		"load_ms": load_ms,
		"load_mib_s": load_mib_s,
		"loader_gpu_loads": gpu_loads,
		"loader_cpu_fallbacks": fallbacks,
		"frames": samples.size(),
		"avg_ms": avg_ms,
		"p50_ms": p50,
		"p95_ms": p95,
		"p99_ms": p99,
		"one_percent_low_fps": one_percent_low_fps,
		"hitches_over_33ms": hitches,
	}
	var out := FileAccess.open(out_path, FileAccess.WRITE)
	if out != null:
		out.store_string(JSON.stringify(result))
		out.close()
	else:
		_fail("cannot write '%s'" % out_path)
		return

	print("[BenchInGame] arm=%s backend=%s d3d12=%s gpu_enabled=%s gdeflate_tier=%d " %
		[arm, backend, d3d12, gpu_enabled, gpu_tier],
		"textures=%d load_ms=%.2f load_mib_s=%.2f " % [count, load_ms, load_mib_s],
		"frames=%d p50_ms=%.2f p95_ms=%.2f p99_ms=%.2f 1pct_low_fps=%.1f hitches=%d " %
		[samples.size(), p50, p95, p99, one_percent_low_fps, hitches],
		"loader_gpu_loads=%d loader_cpu_fallbacks=%s" % [gpu_loads, str(fallbacks)])
