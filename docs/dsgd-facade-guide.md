# DSGD Facade Guide (Advanced / Full Integration)

`DSGD` (`class_name DSGD`, [`dsgd.gd`](../project/addons/directstorage_accelerator/scripts/dsgd.gd), MIT-licensed) is the high-level static facade for DirectStorage-accelerated loading, frame-budgeted scene mounting, and cache residency control.

Because it replaces parts of Godot's built-in loading and scene-tree APIs (such as `ResourceLoader.load_threaded_*`, `PackedScene.instantiate()`, and `Node.add_child()`), this guide is aimed at **projects starting fresh with `dsgd`** or **teams refactoring their scene/asset loader** to get the most out of DirectStorage.

## Adoption Tiers

| Tier | Code Changes | Guide | Best For |
| :--- | :--- | :--- | :--- |
| **1. Drop-in (no code changes)** | None (migrate `.dstex` only) | [Migration Guide](migration-guide.md) | Trying `dsgd`, footprint reduction on VRAM-compressed 3D textures, baseline compatibility |
| **2. Minimal integration** | Scene-transition boundary only | [Minimum Integration Guide](minimum-improvement-guide.md) | Existing games that want real cold-boot / level-load speedups with a small diff |
| **3. Full `DSGD` facade** | Route loading, prewarm, mount, `add_child()`, and cache residency through `DSGD.*` | **This guide** | New projects or full loader refactors that want unified async loading, sliced mounting, and residency control |

Every `DSGD.*` method preserves Godot's leading arguments, defaults, and return types where applicable, and **falls back automatically to standard Godot APIs** when the `/root/DSRuntime` autoload is absent or an asset, mode, or scene is small or unsupported.

### Which API Should I Use?

| Call Site | Texture Batching | Slices Mount | Use When |
| :--- | :---: | :---: | :--- |
| Plain `load()` / `ResourceLoader.load()` | No (1 texture at a time) | No | Zero-code-change baseline, small/rarely-loaded assets, or primarily shrinking VRAM-compressed texture footprint on disk. Do not expect cold-boot speedups on NVMe without batching. |
| `DSGD.load_threaded_request()` / `_get_status()` / `_get()` | Yes (for `.tscn`/`.scn` & textures with `CACHE_MODE_REUSE`) | No | Existing code that already polls `ResourceLoader.load_threaded_*` and only wants a prefix swap. |
| `DSGD.request_load()` / `DSGD.load_async()` | Yes (off-thread scene prep + boot/tail prewarm) | No | Loading a `PackedScene` or asset asynchronously when you want batched DirectStorage I/O, progress signals, cancellation, failure codes, or an opt-in `timeout_ms` before deciding when to mount it. |
| `DSGD.mount_scene_async(parent, packed, options)` | No (does not prewarm) | Yes (instantiate, attach, optional reveal) | You **already hold a prewarmed `PackedScene`** and want frame-budgeted entry into the tree. `budget_usec` slices node instantiation/attachment only, not `_ready()` cascades or first-frame shader/PSO compilation. |
| `DSGD.load_and_mount_async(parent, scene_path, options)` | Yes | Yes | Default single-call path for scene transitions: awaits batched texture prewarm via `request_load()`, then slices mounting via `mount_scene_async()`, leaving `parent` unchanged on failure. |

---

## 1. Godot Built-In API -> `DSGD` Mapping

| Godot Built-In | `DSGD` Replacement | Behavior & Fallback |
| :--- | :--- | :--- |
| `ResourceLoader.load_threaded_request(path, type_hint, use_sub_threads, cache_mode)` | `DSGD.load_threaded_request(path, type_hint, use_sub_threads, cache_mode)` | Routes `.tscn`/`.scn` and texture paths with `CACHE_MODE_REUSE` through `DSRuntime` prewarm; falls back to `ResourceLoader.load_threaded_request()` for other types or cache modes |
| `ResourceLoader.load_threaded_get_status(path, progress)` | `DSGD.load_threaded_get_status(path, progress)` | Reports prewarm/load status and `[0.0..1.0]` progress; delegates to `ResourceLoader` for non-`DSGD` loads |
| `ResourceLoader.load_threaded_get(path)` | `DSGD.load_threaded_get(path)` | Takes the prewarmed `PackedScene` or loads the prewarmed texture with `CACHE_MODE_REUSE`; delegates to `ResourceLoader` otherwise |
| *(no built-in cancel helper)* | `DSGD.cancel_load(path)` | Cancels an in-flight `DSGD.load_threaded_request()` or `DSGD.request_load()` and drains background state cleanly |
| `ResourceLoader.load(path)` *(async replacement)* | `DSGD.load_async(path, type_hint, cache_mode)` / `DSGD.load_texture_async(path)` / `DSGD.request_load(path, type_hint, cache_mode, timeout_ms)` | Prewarms and loads asynchronously without blocking the main thread. A synchronous `DSGD.load()` is intentionally omitted because sync loads cannot be batched or time-sliced |
| *(no built-in batch prewarm)* | `DSGD.prewarm(paths, chunk_size, prefer_gpu, max_chunk_bytes)` | Batch-prewarms textures and scene dependencies into `DSTextureCache` and returns a `DSPrewarmTask` |
| `PackedScene.instantiate(edit_state)` *(async sliced)* | `DSGD.instantiate_packed_scene_async(packed, edit_state, budget_usec)` | Time-slices instantiation when `>= 32` nodes (including instanced sub-scenes); falls back to sync `packed.instantiate()` below 32 nodes, with non-disabled `edit_state`, or without a `SceneTree` |
| `parent.add_child(node, force_readable_name, internal)` | `DSGD.add_child_to_node(parent, node, force_readable_name, internal, budget_usec, staged_reveal)` | Fire-and-forget progressive attach via `DSRuntime` when `parent` is in tree, `node` is scriptless (preserves `@onready`), has `>= 32` descendants, and `internal == INTERNAL_MODE_DISABLED`; otherwise calls `parent.add_child()` |
| `parent.add_child(node, ...)` *(awaitable)* | `DSGD.add_child_to_node_async(parent, node, force_readable_name, internal, budget_usec, staged_reveal)` | Same gating rules as `add_child_to_node()`, but awaits until all sliced branches and staged reveal finish |
| `load()` + `instantiate()` + `add_child()` | `DSGD.load_and_mount_async(parent, scene_path, options)` / `DSGD.mount_scene_async(parent, packed, options)` | Full prewarm + 3-phase sliced instantiate/attach/reveal controlled by `DSMountOptions` |
| *(no built-in offscreen PSO warmer)* | `DSGD.warm_scene_pipelines_async(host, scenes, budget_usec, force, max_probes_per_frame, environment_override)` | Compiles shader/material/vertex-format/particle permutations across frames into an isolated `SubViewport` without instantiating the scenes |

---

## 2. Async & Task-Based Loading

### One-Liner Helpers (`load_async`, `load_texture_async`)

```gdscript
var level: PackedScene = await DSGD.load_async("res://levels/level1.tscn", "PackedScene")
var albedo: Texture = await DSGD.load_texture_async("res://art/rock_albedo.png")
```

- `DSGD.load_async(path, type_hint = "", cache_mode = ResourceLoader.CACHE_MODE_REUSE) -> Resource` awaits `request_load()` and returns `null` on failure or cancellation.
- `DSGD.load_texture_async(path) -> Texture` returns the base `Texture` class intentionally because layered assets resolve to `Texture2DArray` / `Texture2DArrayRD`, not `Texture2D`.

### Task Handle (`request_load` & `DSLoadTask`)

Use `DSGD.request_load()` when you need progress signals, cancellation, failure reasons, phase timings, or an opt-in liveness timeout:

```gdscript
var task: DSLoadTask = DSGD.request_load("res://levels/level1.tscn", "PackedScene", ResourceLoader.CACHE_MODE_REUSE, 10000)
task.progress.connect(func(stage: String, ratio: float) -> void:
	progress_bar.value = ratio * 100.0
)
task.failed.connect(func(reason: String) -> void:
	push_warning("Load failed: %s" % reason)
)

var packed: PackedScene = task.get_result() if task.is_done() else await task.finished
if task.is_failed():
	push_warning("Code %d: %s" % [task.get_failure_code(), task.get_error()])
```

Key `DSLoadTask` APIs:
- `get_stage()` returns `"queued"`, `"textures"`, `"scene"`, `"loading"`, `"cancelling"`, `"done"`, `"failed"`, or `"cancelled"`.
- `get_progress()` returns a normalized ratio in `[0.0, 1.0]`.
- `get_failure_code()` returns `DSLoadTask.Failure`: `NONE`, `CANCELLED`, `NOT_FOUND`, `UNAVAILABLE`, `LOAD_FAILED`, or `TIMEOUT`.
- `get_error()` returns a human-readable message on failure (empty on success).
- `get_timing_stats()` returns `{queued_ms, textures_ms, scene_ms, mount_ms}` for scene loads (zeros for non-scenes; `mount_ms` stays `0.0` unless measured by the caller).
- `cancel()` cancels the underlying load and drains background `ResourceLoader` state safely.
- `timeout_ms` defaults to `0` (disabled). When `> 0`, a load that makes no observable progress for that long cancels (or abandons the vanilla threaded path) and completes with `Failure.TIMEOUT`.

### Batch Prewarming (`prewarm` & `DSPrewarmTask`)

`DSGD.prewarm(paths, chunk_size = 16, prefer_gpu = null, max_chunk_bytes = 0)` returns a `DSPrewarmTask` for prewarming texture paths and/or scene dependencies without instantiating anything. Check `task.is_done()` before awaiting `task.finished(completed, total, cancelled)`: an empty, already-resident, or unavailable batch finishes synchronously. For full usage details, see [Runtime Texture Streaming, Prewarm & Caching](runtime-streaming-and-prewarm.md#option-c-facade-batch-prewarm-dsgdprewarm).

### Polling Drop-In (`load_threaded_*` & `cancel_load`)

If existing code already polls Godot's threaded loader, swap the prefix from `ResourceLoader` to `DSGD`:

```gdscript
if DSGD.load_threaded_request(scene_path) == OK:
	var progress := []
	while DSGD.load_threaded_get_status(scene_path, progress) == ResourceLoader.THREAD_LOAD_IN_PROGRESS:
		await get_tree().process_frame
	var packed := DSGD.load_threaded_get(scene_path) as PackedScene
```

Call `DSGD.cancel_load(scene_path)` to abort cleanly without leaving references or background tasks behind.

---

## 3. Scene Mounting, `add_child` Replacements & PSO Warmup

### End-to-End Scene Entry (`load_and_mount_async`)

For most transitions, prefer `DSGD.load_and_mount_async(parent, scene_path, options)`:

```gdscript
var options := DSMountOptions.new()
options.make_current = true
options.free_previous_scene = true
options.budget_usec = 4000
options.warm_pso = true

var root: Node = await DSGD.load_and_mount_async(get_tree().root, "res://levels/level1.tscn", options)
```

`load_and_mount_async()` owns the `DSLoadTask` prewarm and awaits it before calling `mount_scene_async()`. If the load fails or is cancelled, `parent` is left unchanged.

### Sliced Mounting & Design Rules (`mount_scene_async`)

When you already hold a `PackedScene`, call `DSGD.mount_scene_async(parent, packed, options)`. Passing `null` uses default `DSMountOptions` (`budget_usec = 4000`, `staged_reveal = false`, `max_slice_depth = 4`, `max_reveals_per_tick = 2`, `warm_pso = false`, `make_current = false`, `free_previous_scene = false`, `slice_scripted_containers = false`).

Because sliced mounting attaches branches across frames, `_ready()`, `call_deferred()`, and `_process()` ordering differs from synchronous `add_child()`. Read [Scene Mounting & Progressive Attach](scene-mounting-and-progressive-attach.md) for the complete `DSMountOptions` reference, `make_current` / `free_previous_scene` lifecycle rules, and safety checklist.

### Progressive `add_child` (`add_child_to_node`, `add_child_to_node_async`)

- **Gating rules**: progressive attach engages only when `parent.is_inside_tree()`, `internal == Node.INTERNAL_MODE_DISABLED`, `node.get_script() == null` (preserving `@onready` on the root node), and the subtree has `>= 32` nodes. Otherwise both methods fall back directly to `parent.add_child()`.
- Use `add_child_to_node()` for fire-and-forget attachment driven by `DSRuntime`.
- Use `await DSGD.add_child_to_node_async(...)` when the caller must wait until every branch (and any staged reveal) is attached.

### Low-Level Sliced Instantiate (`instantiate_packed_scene_async`)

`DSGD.instantiate_packed_scene_async(packed, edit_state = PackedScene.GEN_EDIT_STATE_DISABLED, budget_usec = 4000)` slices only instantiation and returns a **detached** `Node`. Prefer `mount_scene_async()` when attaching to a parent; if you use `instantiate_packed_scene_async()` directly, check validity after `await` and call `queue_free()` on the returned node when aborting so it does not leak.

### Offscreen PSO Warmup (`warm_scene_pipelines_async`)

`DSGD.warm_scene_pipelines_async(host, scenes, budget_usec = 4000, force = false, max_probes_per_frame = 4, environment_override = null)` scans unique material/shader/vertex-format/particle permutations across frames without instantiating `scenes` and renders tiny probes into an isolated `SubViewport`. It returns:

```gdscript
{
	"ok": bool,
	"permutations": int,
	"frames": int,
	"elapsed_ms": float,
	"max_frame_ms": float,
	"skipped_from_cache": bool,
}
```

Set `DSMountOptions.warm_pso = true` to run this step automatically before `mount_scene_async()`.

---

## 4. Residency, VRAM Budget & Session Controls

| Method | Purpose |
| :--- | :--- |
| `DSGD.release(paths: PackedStringArray) -> int` | Evicts specific texture paths (`.png`/`.jpg`/`.webp`/`.dstex`) or all texture dependencies of scene paths (`.tscn`/`.scn`) from `DSTextureCache` and returns the number of removed entries. Does not call `clear_unused()`, so freshly prewarmed textures for an upcoming level stay resident. |
| `DSGD.release_unused() -> void` | Explicit opt-in sweep of all unreferenced `DSTextureCache` entries (`clear_unused()`). Also drops unheld prewarms that have not been bound yet. |
| `DSGD.get_residency() -> Dictionary` | Returns `{cached_bytes, cached_count, max_vram_mb, max_entries, pending_prewarm, unbuilt_prewarm}` (zero-valued if `DSTextureCache` is unavailable). |
| `DSGD.set_vram_budget_mb(mb: int)` | Session-scoped cache byte cap in MiB (`0` disables the cap). Persistent equivalent: `dsgd_extension/texture_cache_max_vram_mb`. |
| `DSGD.set_prefer_gpu(prefer_gpu: bool)` / `DSGD.get_prefer_gpu() -> bool` | Session-wide destination preference: GPU VRAM (`true`, default) or System RAM `ImageTexture` (`false`). `set_debug_prefer_gpu()` / `get_debug_prefer_gpu()` remain as aliases. |
| `DSGD.supports_prefer_gpu() -> bool` | Returns `true` when the active native `DSTextureCache` binding supports the 4-argument `prefer_gpu` overload of `prewarm_gpu_async()`. |
| `DSGD.get_capabilities() -> Dictionary` | Stable read-only snapshot for menus, crash reports, and boot validation: `backend`, `codecs` (`gdeflate` and `zstd` labels: `GPU_OPTIMIZED`, `GPU_FALLBACK`, `CPU_FALLBACK`, or `NONE`), `zstd_gpu_available`, `is_d3d12`, `is_uma`, `loader_gpu_loads`, `loader_hits`, `loader_cpu_fallbacks`, and read-only `settings`. Legacy `gpu_tier` (deprecated in favor of `codecs["gdeflate"]`) and `gpu_decompression_enabled` keep their GDeflate-only values, including `gpu_tier == "NONE"` on `SoftwareFallback`. |

---

## 5. Coming from 1.1 (`DSPreloader` -> `DSGD`)

All 1.1 APIs (`DSPreloader`, `DSRuntime`, `DSTextureCache`, `DSContext`) remain supported in 1.2, so adopting `DSGD` is optional. If you want to migrate existing 1.1 call sites to the facade, use this mapping:

| 1.1 API | Optional 1.2 `DSGD` Equivalent | Notes |
| :--- | :--- | :--- |
| `DSPreloader.prewarm_scene_async(path)` | `DSGD.load_async(path, "PackedScene")` | Keep `DSPreloader` when you need `extra_scan_dirs`, custom chunk budgets, or `load_scene_with_loading_screen()` |
| `DSPreloader.start_scene_prewarm()` / `cancel_scene_prewarm()` | `DSGD.request_load()` + `DSLoadTask.cancel()` | Unifies progress signals, failure codes, timings, and opt-in `timeout_ms` |
| `DSPreloader.prewarm_gpu_async(deps)` + `await_prewarm_finished(tag)` | `DSGD.prewarm(paths)` + `DSPrewarmTask` | Check `task.is_done()` before awaiting `task.finished` |
| `DSTextureCache.clear_unused()` | `DSGD.release(paths)` or `DSGD.release_unused()` | Prefer `release(paths)` for targeted eviction that preserves upcoming prewarms |
| `DSTextureCache.set_max_vram_mb(mb)` | `DSGD.set_vram_budget_mb(mb)` | Session-scoped byte cap (`0` disables) |
| `DSContext.get_capability_report()` *(HUD/crash summary)* | `DSGD.get_capabilities()` | Stable read-only projection; keep `get_capability_report()` for raw native diagnostics |

---

## Related Documents

- [Minimum Integration Guide](minimum-improvement-guide.md) - Smallest change to unlock batched DirectStorage loads
- [Scene Mounting & Progressive Attach](scene-mounting-and-progressive-attach.md) - `DSMountOptions`, `_ready()`/`call_deferred()` ordering rules, and `current_scene` handoff
- [Runtime Texture Streaming, Prewarm & Caching](runtime-streaming-and-prewarm.md) - `DSPreloader`, `DSRuntime`, `DSTextureCache`, and native singletons
- [Migration Guide](migration-guide.md) - Batch-converting project textures to `.dstex`
- [`dsgd.gd`](../project/addons/directstorage_accelerator/scripts/dsgd.gd) - Source implementation and inline GDScript docs
