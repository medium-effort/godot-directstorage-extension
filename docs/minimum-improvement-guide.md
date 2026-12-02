# Minimum Integration for Real Speedup (`DSPreloader` Quick-Start)

Migrating your textures to `.dstex` / `textures.dspkg` and enabling the `dsgd` plugin is **not enough on its own** to beat Vanilla Godot load times. If your game still calls `ResourceLoader.load(scene_path)` or `ResourceLoader.load_threaded_request(scene_path)` directly, load times will actually be **slower** than Vanilla `.ctex`:

- **`ResourceLoader.load(scene_path)` (sync):** Godot loads each texture sub-resource one by one synchronously, forcing one DirectStorage `flush_batch()` + GPU fence wait per texture (`~1.5×–2.5×` slower than Vanilla).
- **`ResourceLoader.load_threaded_request(scene_path)` (threaded):** Runs on Godot worker threads, which cannot create `RenderingDevice` / `Texture2DRD` resources and therefore fall back to CPU decompression + `ImageTexture` (`~3.2×–4.15×` slower than Vanilla).

To unlock DirectStorage's batched GPU DMA path, you need **one minimal change** in your scene-loading code: prewarm the scene's textures with `DSPreloader` first, then bind with `CACHE_MODE_REUSE`.

---

## Option A: 1-Call Drop-In Replacement (Fastest to Adopt)

**Before (Vanilla):**
```gdscript
var packed := ResourceLoader.load(scene_path) as PackedScene
var instance := packed.instantiate()
add_child(instance)
```

**After (`DSPreloader`):**
```gdscript
var packed := await DSPreloader.prewarm_scene_async(scene_path)
if packed != null:
	var instance := packed.instantiate()
	add_child(instance)
```

What `DSPreloader.prewarm_scene_async(scene_path)` does automatically:
1. Discovers all `.dstex` / `.dspkg` texture dependencies in `scene_path` (`DSPreloader.collect_scene_textures()`).
2. Batches them into a single async DirectStorage GPU DMA stream driven by `/root/DSRuntime` (`prewarm_gpu_async()`).
3. Loads `scene_path` with `ResourceLoader.CACHE_MODE_REUSE` so every material binds the already-resident `Texture2DRD` resources in microseconds.

---

## Option B: With a Loading Screen / Progress Bar (3 Lines)

If you already have a loading screen or want progress updates:

```gdscript
var deps: PackedStringArray = DSPreloader.collect_scene_textures(scene_path)
var tag: int = DSPreloader.prewarm_gpu_async(deps)

while not DSPreloader.is_prewarm_complete(tag):
	var prog: Vector2i = DSPreloader.get_prewarm_progress(tag) # (done, total)
	if prog.y > 0:
		progress_bar.value = float(prog.x) / float(prog.y) * 100.0
	await get_tree().process_frame

var packed := ResourceLoader.load(scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE) as PackedScene
```

---

## Checklist (3 Common Pitfalls)

1. **Keep `/root/DSRuntime` enabled in Autoload:** `DSPreloader` queues are flushed and harvested in `DSRuntime._process()`. Without it, `prewarm_gpu_async()` returns `0`.
2. **Always pass `ResourceLoader.CACHE_MODE_REUSE`:** `CACHE_MODE_IGNORE` or `CACHE_MODE_REPLACE` bypasses `DSTextureCache` and reloads textures from disk one by one.
3. **Use authoring paths (`.png`, `.jpg`, `.webp`), never `.dstex`:** `DSPreloader` resolves `.import` remaps and `textures.dspkg` entries internally.
