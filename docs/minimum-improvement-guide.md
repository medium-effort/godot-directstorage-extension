# Minimum Integration for Real Speedup (`DSPreloader` Quick-Start)

Migrating your textures to `.dstex` / `textures.dspkg` and enabling the `dsgd` plugin is **not enough on its own** to beat Vanilla Godot load times. If your game still calls `ResourceLoader.load(scene_path)` or `ResourceLoader.load_threaded_request(scene_path)` directly, load times will actually be **slower** than Vanilla `.ctex` on almost all scenes:

- **`ResourceLoader.load(scene_path)` (sync):** Godot loads each texture sub-resource one by one synchronously, forcing one DirectStorage `flush_batch()` + GPU GDeflate compute dispatch + fence drain per texture. On **Cold** loads below `256 MiB`, `DS GPU GDeflate Sync` is `~1.5×–2.6×` slower than Vanilla (only reaching `~1.0×` parity at `256–512 MiB`); on **Warm** loads across `1–512 MiB`, it is `~2.1×–7.0×` slower.
- **`ResourceLoader.load_threaded_request(scene_path)` (threaded):** Runs on Godot worker threads, which cannot create `RenderingDevice` / `Texture2DRD` resources and therefore fall back to CPU decompression + `ImageTexture` (`~3.2×–4.15×` slower than Vanilla).

To unlock DirectStorage's batched GPU DMA path, you need **one minimal change** at your scene/level-loading boundary: prewarm the scene's textures with `DSPreloader` first, then bind with `CACHE_MODE_REUSE`.

---

## When to Replace `load()` vs. Keep Vanilla `.ctex`

The migration tool uses selection presets instead of checking every eligible texture. The default **Drop-in load()** preset checks only textures at or above 16 MiB, because unmodified `ResourceLoader.load()` calls are much slower on small and medium DirectStorage textures. **Scene Prewarm** checks textures at or above 512 KiB once scene loads use `DSPreloader`, and **All Eligible** checks everything. Small textures stay eligible and manually checkable under every preset.

| Preset | Auto-checks | Use when |
| :--- | :--- | :--- |
| **Drop-in load() (No Code Changes)** (default) | Estimated VRAM footprint >= 16 MiB | Scene loads still go through `ResourceLoader.load()` |
| **Scene Prewarm (DSPreloader)** | Estimated VRAM footprint >= 512 KiB | Scene loads go through `DSPreloader.prewarm_scene_async()` |
| **All Eligible** | Every eligible texture | Prioritizing GDeflate disk compression, or packing all textures into `textures.dspkg` with `DSPreloader` |

The footprint is read from the already-imported texture header, so it matches the memory size shown in Godot's texture inspector. Each eligible row also shows a recommendation: large textures benefit both `load()` and `DSPreloader`, medium textures need `DSPreloader` to win, and small textures are usually best kept as `.ctex` unless batch-prewarmed.

Avoid migrating every small UI/icon texture blindly:

| Asset / Scene Profile | What to Do | Why (Measured vs. Vanilla `load()`) |
| :--- | :--- | :--- |
| **Cold scene / level loads (`>= 16 MiB`, or any cold scene)** | **Migrate to `.dstex` + use `DSPreloader`** | `DS GPU GDeflate Prewarm` is **`1.11×–1.53×`** faster at `1 MiB`, **`2.38×`** faster at `16 MiB`, and **`3.14×–3.55×`** faster at `32–512 MiB` Cold. |
| **Warm re-loads of large scenes (`>= 32 MiB`)** | **Migrate to `.dstex` + use `DSPreloader`** | Breaks even at **`32 MiB`** (`1.01×`) and reaches **`1.32×–1.62×`** faster at `256–512 MiB` Warm. |
| **Small / warm-cached assets (`< 32 MiB` Warm: UI, icons, small props)** | **Keep as Vanilla `.ctex` + `ResourceLoader.load()`** | `DSPreloader` adds async frame-tick overhead (`54–82 ms` vs. Vanilla `38–58 ms` Warm at `1–16 MiB`). |
| **`.dstex` scenes still using `ResourceLoader.load()` (without `DSPreloader`)** | **Do not migrate unless `DSPreloader` is used** | On tiny `~1 MiB` scenes the sync penalty is minor (`+40 to +85 ms`, though still a mid-gameplay hitch); on `4–512 MiB` scenes it is an impactful **`+130 to +620 ms`** regression (`2.1×–7.0×` slower Warm, `1.5×–2.6×` slower Cold below `256 MiB`). |

> **Tip:** You do **not** need to replace every `load()` across your codebase. Keep scattered UI, icon, and small one-off `load()` calls as plain Godot `.ctex` + `load()`, and only migrate + update your heavy scene/level-loading boundary (e.g., your scene manager or loading screen). *(On non-D3D12 / software-fallback targets, `DS CPU Zstd Prewarm` also beats Vanilla Cold across `1–512 MiB` by `1.59×–2.78×` and Warm across `1–128 MiB` by `1.04×–1.23×`.)*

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
