# Godot Architectural Quirks, Edge Cases & Real-World Lessons

Last updated: 12 December 2026

Sourced from Godot 4.7 docs and Godot 4.8 source code.

This document covers engine behavior only. Project-owned contracts, formats, caches and build rules live in `DSGD_QUIRKS.md`.

Verification baseline: every rule entry was verified against Godot 4.8.0 stable (2026-12-11) unless it carries a Status line. Status shapes: `Status: fixed in X` (only relevant up to X), `Status: introduced in X`, `Status: unverified on X`. A `[moved]` heading is a retired ID pointing at its project-doc successor.

This document serves as an authoritative reference for developers working on the `godot-directstorage-extension` codebase.

DirectStorage is a low-level Windows / Direct3D 12 subsystem designed for raw NVMe streaming and GPU hardware decompression. However, Godot Engine operates on a specific high-level architecture with strict threading rules, rendering boundaries, and lifecycle contracts.

Applying "theoretical C++ optimizations" without understanding Godot's real engine behavior has previously caused major regressions—including 17-second loading freezes, race conditions with autoloads, and DLL initialization crashes. This guide documents those findings, how Godot actually works, how game developers use it, and how to avoid these pitfalls.

---

## 1. `ResourceLoader` Threading Model & Sequential Asset Traversal

### The Engine Reality
When a game loads a scene in the background via [ResourceLoader.load_threaded_request()](https://docs.godotengine.org/en/stable/tutorials/io/background_loading.html), Godot offloads parsing and loading to worker threads managed by Godot's `WorkerThreadPool`.
- In Godot, [ResourceFormatLoader::load()](https://docs.godotengine.org/en/stable/classes/class_resourceformatloader.html) is a **synchronous, single-item callback**:
  ```cpp
  virtual Variant _load(const String &p_path, const String &p_original_path, bool p_use_sub_threads, int32_t p_cache_mode) const;
  ```
- Godot parses the scene file (`level.tscn`) and iterates through external dependencies sequentially:
  ```text
  Worker Thread:
    Calls loader.load("Texture1") ──► BLOCKS until completed Texture2D returned
    Calls loader.load("Texture2") ──► BLOCKS until completed Texture2D returned
    Calls loader.load("Texture3") ──► ...
  ```

### The Fallacy / Anti-Pattern
Trying to perform asynchronous multi-item batching *inside* `ResourceFormatLoader::_load()` on a worker thread is impossible. Godot provides no batch context to the loader; it demands an immediate, finished `Ref<Resource>` return before requesting the next dependency.

---

## 2. `RenderingDevice` Thread Affinity & The 17-Second Hang

### The Engine Reality
In Godot 4.x, [RenderingDevice](https://docs.godotengine.org/en/stable/classes/class_renderingdevice.html) methods—most critically `get_driver_resource()` and `free_rid()`—are **strictly thread-affine to the render thread** via `ERR_RENDER_THREAD_GUARD()`. While `texture_create()` itself is protected by internal mutexes, any real GPU texture initialization immediately requires driver resource queries (`get_driver_resource()`) and failure cleanup (`free_rid()`), both of which trigger debug assertions and fail when called from background worker threads (see [Godot Thread-safe APIs](https://docs.godotengine.org/en/stable/tutorials/performance/thread_safe_apis.html)).

### The Trap: Marshaling via `call_on_render_thread()`
To bypass this limitation, an earlier experimental implementation marshaled texture creation and driver queries from worker threads to the render thread using `RenderingServer::call_on_render_thread()`, waiting on a `std::condition_variable`.

In Godot's default "Safe" thread model (`OS::RENDER_THREAD_SAFE` / project setting `rendering/driver/threads/thread_model` = `"Safe"`), **callables posted to the render thread are pushed to a command queue and only drained once per frame when the main thread draws**:
- Texture 1 creation wait: ~16.6 ms (1 frame at 60 FPS)
- Texture 1 driver query wait: ~16.6 ms (1 frame)
- Texture 2 creation wait: ~16.6 ms (1 frame)...

In a real game project like `tps-demo` with ~250 textures:
```text
250 textures * ~60 ms cross-thread wait = ~15,000 ms (15 to 17 seconds of frozen loading screen!)
```

### The Invariant Rule
Direct GPU texture decompression into [Texture2DRD](https://docs.godotengine.org/en/stable/classes/class_texture2drd.html) is only viable **on the main or render thread** (synchronous loads or runtime streaming systems).
Worker-thread background loads (`load_threaded_request` with sub-threads) **MUST enforce the thread-affinity gate**:
```cpp
if (!rs || !rs->is_on_render_thread()) {
    // Clean, immediate fallback to CPU GDeflate + DirectStorage BypassIO memory pipeline.
}
```
This CPU memory pathway decompressing into [ImageTexture](https://docs.godotengine.org/en/stable/classes/class_imagetexture.html) takes ~0.5 ms per texture, loading 250 textures in ~125 ms total without a single frame stall.

### Correction (2026-10-07): the Gate Passes on the Main Thread
`RenderingServer::is_on_render_thread()` returns `Thread::get_caller_id() == server_thread` (`servers/rendering/rendering_server_default.h:1212`), and `server_thread` initializes to `Thread::MAIN_ID` (`rendering_server_default.h:82`) — so the gate is TRUE on the main thread and only worker/foreign threads divert. Proven by `project/headless_tests/test_thread_affinity.gd` (windowed D3D12, GTX 1050 Ti): a main-thread sync `ResourceLoader.load()` executed the GPU branch end-to-end (GDeflate dispatch, `STATUS_COMPLETED`, byte-exact mip 0/1 readback), while `load_threaded_request(use_sub_threads=true)` diverted to `ImageTexture` in 0ms. ARCH-01's "100% dead code" verdict therefore applies to worker-thread loads only. The gate above stays as written — it passes main, diverts workers.

The main-thread note applies only to `thread_model = 1` (Safe); under `2` (Separate) main is off-render (see Q89).

---

## 3. [moved] Autoload Concurrency & The `DSBatchManager` Race

Moved to `DSGD_QUIRKS.md` P01 (retired there). ID retired; do not reuse.

---

## 4. [moved] The Transparent Asset Pipeline (`.png` -> `.dstex` -> Runtime)

Moved to `DSGD_QUIRKS.md` P02. ID retired; do not reuse.

---

## 5. `Texture2DRD` vs `ImageTexture` & Engine Compatibility

### Architectural Differences
- [Texture2DRD](https://docs.godotengine.org/en/stable/classes/class_texture2drd.html): A thin Godot wrapper around a raw `RenderingDevice` texture RID. Data resides solely in GPU VRAM. It has no CPU-side pixel buffer, and calling CPU readback functions requires manual staging buffers.
- [ImageTexture](https://docs.godotengine.org/en/stable/classes/class_imagetexture.html): A standard engine texture backed by a CPU [Image](https://docs.godotengine.org/en/stable/classes/class_image.html) buffer.

### Engine Edge Cases
Certain Godot rendering features expect `ImageTexture` (or textures providing CPU image data):
- **Light3D Projectors**: Projector textures on OmniLight3D and SpotLight3D require CPU image formats for filtering setup and will push errors if assigned a `Texture2DRD` (explicitly excluded via `-Texture2DRD` property hint in `Light3D`).
- **Decals & Material Pixel Queries**: Custom gameplay scripts or tools querying CPU pixel buffers from materials or decals will receive null images from raw `Texture2DRD` instances unless manual staging readbacks are implemented.
- **`get_image()` Calls**: Gameplay scripts analyzing texture pixels on CPU will receive null images from raw `Texture2DRD` instances.

### The Solution
The importer exposes an import option: `compatibility/as_image_texture`. When enabled, the loader bypasses `Texture2DRD` and always returns an `ImageTexture` loaded via the DirectStorage memory pathway.

---

## 6. GDExtension DLL Lifecycle & Static C++ Initialization (Error 1114)

### The Windows CRT Startup Trap
When Windows loads a dynamic link library (`LoadLibrary`), the C++ runtime initializes all global and file-static objects during `DllMain`.

At this exact moment, Godot's `gdextension_interface` function pointer table is **null**—it is only populated later when Godot invokes `initialize_level()`.

### The Crash
Any static C++ object whose constructor or destructor interacts with Godot types (such as `godot::String`, `godot::Ref<T>`, `godot::Variant`, or `godot::Dictionary`) will attempt to call a null function pointer, immediately crashing with:
```text
LoadLibrary failed: Error 1114 (A dynamic link library (DLL) initialization routine failed).
```

The failure also arrives disguised. `build_remote.ps1`'s GDScript verification then reports every
addon script as a parse error (`[PARSE CHECK FAILED] 10 of 10 script(s) failed syntax validation`),
because the extension DLL the check loads is the one that failed to initialize. The `Error 1114 (A
dynamic link library (DLL) initialization routine failed)` line is in the log, but above the script
failures, so the report reads like a GDScript regression and sends you editing `.gd` files that are
fine. One failing script is a parse error; **every** script failing is the DLL.

### The Rule
- **NEVER declare file-static or global Godot objects**:
  ```cpp
  // CRASH: invokes godot::String constructor before gdextension_interface is valid!
  static godot::String s_cache_dir;
  static godot::Ref<DSPkg> s_cached_pkg;
  ```
- **Use native C++ types or lazy-initialized heap pointers instead**:
  ```cpp
  // SAFE: standard C++ types require no engine binding
  static std::wstring s_cache_dir;
  static DSPkgCache *s_cached_pkg = nullptr;
  ```
- **Test seams use native storage too**: a `static std::string` converted to `godot::String` at the
  point of use is safe; a function-local `static godot::String` only moves the constructor later, and
  its destructor still runs while the library unloads. See
  `src/platform/win32/ds_win32_backend.cpp` -> `_set_capacity_reject_text_for_testing`.

---

## 7. `godot::RID` and C++ Standard Library Containers

### The Compilation Error
In `godot-cpp`, `godot::RID` does not provide an out-of-the-box specialization for `std::hash<godot::RID>`. Writing:
```cpp
std::unordered_map<godot::RID, ID3D12Resource *> cache; // MSVC Error C2064
```
causes MSVC compiler errors (`term does not evaluate to a function taking 1 arguments`).

### The Solution
Use the 64-bit integer ID returned by `RID::get_id()`:
```cpp
std::unordered_map<int64_t, ID3D12Resource *> cache;
int64_t rid_key = destination_rid.get_id();
```
`int64_t` has built-in hash support across all STL implementations and avoids custom hasher boilerplate.

---

## 8. [moved] DirectStorage Multi-Mip Splitting & D3D12 Hardware Alignments

Moved to `DSGD_QUIRKS.md` P03. ID retired; do not reuse.

---

## 9. Headless Automated Testing with Real D3D12 Hardware

### The `--headless` Trap
Passing `--headless` to the Godot binary forces headless display and audio dummy drivers (`main.cpp`), initializing the `RasterizerDummy` rendering driver. Note that `RasterizerDummy` sets `low_end = false`, so querying `RenderingServer::is_low_end()` does not detect it (check the driver/method name instead). Under headless mode, D3D12 device creation is completely bypassed, and any automated test asserting real DirectStorage GPU decompression or VRAM readback will fail.

### The Headless Recipe
To run automated tests on headless CI/CD runners with real D3D12 hardware:
```powershell
& Godot_v4.7.2-stable_win64_console.exe `
    --path <project_path> `
    --rendering-driver d3d12 `
    --audio-driver Dummy `
    --windowed `
    --resolution 64x64 `
    -s headless_tests/<test_script>.gd
```

### Main Thread Frame Pumping
In Godot's single-safe thread model, any worker thread awaiting render-thread callbacks requires the main test script to actively pump frames:
```gdscript
while worker_thread.is_alive():
    await process_frame
```
Without `await process_frame`, the main loop never draws or drains render-thread queues, resulting in an indefinite deadlock.

---

## 10. Windows DLL File Locking During Hot-Reload

### The Problem
When Godot Editor or a test project is running on Windows, the operating system locks loaded binaries (`directstorage_accelerator.dll`, `dstorage.dll`). Standard `Copy-Item` operations fail with:
```text
The process cannot access the file because it is being used by another process.
```

### The Safe-Rename Pattern
Windows allows renaming a running DLL even while it is actively mapped into memory. Build scripts (`.vscode/build_remote.ps1`) should implement the safe-rename pattern:
1. Attempt `Copy-Item -Path $src -Destination $dst -Force -ErrorAction Stop`.
2. On failure, catch the exception, rename the locked destination:
   `Move-Item -Path $dst -Destination "$dst.old" -Force`
3. Copy the newly compiled DLL to the original `$dst` path.
4. Clean up `.old` files on subsequent build iterations.

---

## 11. Compatibility Renderer (OpenGL) & Null `RenderingDevice`

### The Engine Reality
Godot supports multiple rendering methods: Forward+, Mobile (Vulkan/D3D12), and Compatibility (OpenGL/ANGLE / WebGL).
According to the official [RenderingServer.get_rendering_device()](https://docs.godotengine.org/en/stable/classes/class_renderingserver.html#class-renderingserver-method-get-rendering-device) specification:
> *"When using the OpenGL rendering driver or when running in headless mode, this function always returns `null`."*

### The Consequence for DirectStorage
DirectStorage hardware decompression requires Direct3D 12 (`ID3D12Device` / `ID3D12Resource`). When a project runs under the Compatibility renderer, or when `--rendering-driver opengl3` is selected:
1. `RenderingServer::get_singleton()->get_rendering_device()` returns `nullptr`.
2. Direct GPU texture creation into `Texture2DRD` is physically unavailable because there is no `RenderingDevice` or D3D12 device.

### The Defensive Guard Rule
Any code path interacting with `RenderingDevice` must defensively check:
```cpp
RenderingServer *rs = RenderingServer::get_singleton();
if (!rs || !rs->get_rendering_device()) {
    // Graceful fallback to CPU GDeflate + BypassIO / standard file loader
}
```
Failing to verify `get_rendering_device()` will result in immediate null pointer dereferences or crashes when developers switch their project to Compatibility mode.

---

## 12. GDExtension Initialization Levels & ClassDB Invariants

### The Engine Reality
In Godot 4, custom GDExtension classes are registered with [ClassDB](https://docs.godotengine.org/en/stable/classes/class_classdb.html) during specific initialization stages ([GDExtension Initialization Levels](https://docs.godotengine.org/en/stable/tutorials/scripting/gdextension/gdextension_cpp_example.html)):
- `MODULE_INITIALIZATION_LEVEL_CORE`: Low-level primitives.
- `MODULE_INITIALIZATION_LEVEL_SERVERS`: Server singletons and low-level servers.
- `MODULE_INITIALIZATION_LEVEL_SCENE`: High-level node classes, resources, and loaders (`ResourceFormatLoader`, `Texture2D`).
- `MODULE_INITIALIZATION_LEVEL_EDITOR`: Editor plugins (`EditorPlugin`, `EditorImportPlugin`).

### Registration Contracts
- Registering classes inheriting from `RefCounted`, `Resource`, or `ResourceFormatLoader` must occur at `MODULE_INITIALIZATION_LEVEL_SCENE`. Registering them too early (e.g. CORE) causes undefined behavior because base engine types are not yet registered.
- Clean deinitialization must unregister resources in reverse order during shutdown.
- When binding methods via `ClassDB::bind_method(D_METHOD("method_name", "arg1"), &MyClass::method_name)`, method parameter counts and default values ([DEFVAL](https://docs.godotengine.org/en/stable/classes/class_classdb.html)) must strictly match between C++ and GDScript. Mismatched signatures can cause silent invocation failures or engine crashes.

### The Re-Entrancy Trap: `register_class` Inside `_bind_methods()`
`ClassDB::register_class<A>()` invokes `A::_bind_methods()` midway through mutating the class registry. Calling `ClassDB::register_class<B>()` from inside `A::_bind_methods()` therefore re-entrantly mutates `ClassDB::classes` while registration of `A` is still in flight — undefined behavior that can corrupt the registry and segfault the engine at extension load (observed as a `signal 11` crash in the macOS editor at `directstorage_accelerator_init` time):
```cpp
// CRASH-PRONE: re-entrant registry mutation mid-registration of DSProfiler!
void DSProfiler::_bind_methods() {
    ClassDB::register_class<DSProfilerResult>();
    ...
}
```

### The Rule
- Register every class exactly once, explicitly, in the module initializer (`initialize_<name>_module`), in dependency order — dependencies before dependents:
```cpp
// SAFE: flat, ordered registration at MODULE_INITIALIZATION_LEVEL_SCENE
ClassDB::register_class<DSProfilerResult>(); // dependency first
ClassDB::register_class<DSProfiler>();
```
- **NEVER call `ClassDB::register_class` from inside any `_bind_methods()`**. `_bind_methods()` is for `bind_method`/`bind_integer_constant`/property calls only.

---

## 13. [moved] Time-Sliced Scene Prewarming & The VSync "Yield Tax"

Moved to `DSGD_QUIRKS.md` P04. ID retired; do not reuse.

---

## 14. Cross-Thread `ResourceCache` Deduplication (`CACHE_MODE_REUSE`)

### The Engine Reality
Godot maintains an internal, engine-wide `ResourceCache` map storing active `Resource` references keyed by path. In Godot 4.x, queries to `ResourceCache` are thread-safe across the main thread and `WorkerThreadPool` background threads.

### The Interaction with DirectStorage
When textures are pre-warmed on the main render thread via `ResourceLoader.load(..., CACHE_MODE_REUSE)`, they enter `ResourceCache` as resident `Texture2DRD` instances.

When the parent `PackedScene` (`level.tscn`) is subsequently loaded:
- Whether loaded synchronously on the main thread via `ResourceLoader.load()`
- Or asynchronously on a worker thread via `ResourceLoader.load_threaded_request()`

Godot's internal scene dependency resolver queries `ResourceCache::has(dep_path)`:
1. It hits the resident cache for each texture dependency.
2. It completely skips disk I/O and skips re-invoking `ResourceFormatLoader::_load()`.
3. It binds the existing, GPU-resident `Texture2DRD` pointer directly into the scene's materials and mesh surfaces.

In empirical testing with `tps-demo` across 55 materials and 100+ mesh surfaces:
- 53 out of 55 mesh textures bound as pointer-identical `Texture2DRD` instances.
- 0 disk re-reads occurred during the scene load phase.

### The Trap: `CACHE_MODE_IGNORE` / `CACHE_MODE_REPLACE`
Passing `ResourceLoader.CACHE_MODE_IGNORE` or `CACHE_MODE_REPLACE` when loading the parent scene forces Godot to bypass `ResourceCache`. If the scene is loaded on a worker thread, this triggers redundant disk reads and falls back to CPU decompression into `ImageTexture`, completely wasting the prewarm effort and allocating duplicate textures in memory.

---

## 15. [moved] The Pipeline Serialization Penalty (Prewarm + Threaded vs. Prewarm + Sync)

Moved to `DSGD_QUIRKS.md` P05. ID retired; do not reuse.

---

## 16. Scene Instantiation (`instantiate()`) & PSO Shader Compilation Lag

### The Engine Reality
DirectStorage accelerates storage-to-VRAM throughput and hardware asset decompression. However, it does **not** bypass Godot's CPU-side scene graph instantiation or GPU driver Pipeline State Object (PSO) compilation.

### The Two Post-Load Latency Phases
When benchmarking level transitions, developers must account for two distinct post-load phases:
1. **Scene Instantiation (`PackedScene.instantiate()`)**:
   - `instantiate()` builds the Node tree hierarchy, initializes properties, and sets up node structures.
   - In a production-scale scene like `tps-demo`, `instantiate()` takes **~140 ms to ~160 ms** of synchronous CPU execution time.
2. **First-Frame PSO Compilation & Buffer Upload (`add_child()`)**:
   - When the newly instantiated scene is added to the active `SceneTree` and drawn for the first time, the graphics driver must compile pipeline state objects (PSOs), link vertex/fragment shaders, and upload vertex/index buffers to the GPU.
   - This creates an initial frame time spike of **~380 ms to ~450 ms** during which the game loop lags before settling into a smooth 60+ FPS cadence. Engine maintainer analysis ([#114959](https://github.com/godotengine/godot/issues/114959)) confirms these stalls are synchronous driver pipeline creation waits in `ParticlesStorage` and `material_create_from_shader()` (`material.cpp:2089`) blocking on `version_is_valid`.

### The C++ Tree-Guard Mechanism (`packed_scene.cpp` vs `node.cpp`)
Why does `instantiate()` pass engine thread checks while `add_child()` strictly fails?
- **Off-Tree Instantiation Bypasses Tree Guards**: `PackedScene::instantiate()` constructs the node subtree using `parent->_add_child_nocheck(...)` (`scene/resources/packed_scene.cpp:543`), not `Node::add_child()`. In `scene/main/node.cpp:1664-1703`, `_add_child_nocheck` only binds trees and propagates notifications `if (data.tree)`. Because a newly instantiated scene root has `data.tree == nullptr`, no `_set_tree()`, `_propagate_enter_tree()`, or `_propagate_ready()` calls are executed.
- **The Guard Invariant (`node.h:694-699`)**:
  ```cpp
  bool is_accessible_from_caller_thread() const {
      return !data.tree || is_current_thread_safe_for_nodes();
  }
  ```
  Disconnected/off-tree nodes pass `ERR_THREAD_GUARD` on any thread. On-tree nodes strictly fail via `ERR_FAIL_COND_MSG(data.tree && !Thread::is_main_thread(), ...)` across `add_child()` (`node.cpp:1712`), `add_sibling()` (`:1736`), `remove_child()` (`:1748`), and `move_child()` (`:504`).
- **`Node` Opts Out of Signal Mutexes (`node.h:426`)**:
  ```cpp
  virtual bool _uses_signal_mutex() const override { return false; } // Node uses thread guards instead
  ```
  `Node` deliberately avoids signal mutex synchronization for performance, relying entirely on the main-thread rule for tree modifications.

### The 5 Traps of Threaded `instantiate()`
While Godot's documentation permits off-tree instantiation, attempting it naively in production exposes several documented engine issues:
1. **`AudioStreamPlayer` Heap Corruption & Thread Race ([#80581](https://github.com/godotengine/godot/issues/80581), [#34752](https://github.com/godotengine/godot/issues/34752))**:
   `AudioStreamPlayer`, `AudioStreamPlayer2D`, and `AudioStreamPlayer3D` constructors invoke `AudioServer::connect(...)` during instantiation (`audio_stream_player_internal.cpp:365-366`). Because `Node` has no signal mutex (`_uses_signal_mutex() == false`), calling `instantiate()` off-thread races on `Object::connect` and can corrupt the heap. Scenes containing audio players must either have them stripped/deferred or be instantiated on the main thread.
2. **Concurrent `instantiate()` Crash on the Same Scene ([#98179](https://github.com/godotengine/godot/issues/98179))**:
   Calling `instantiate()` concurrently on the *same* `PackedScene` resource across multiple worker threads triggers an unref race in `SafeRefCount` inside `SceneState::instantiate`. Threaded instantiation must be strictly single-worker.
3. **Cross-Thread Guard Spam ([#79194](https://github.com/godotengine/godot/issues/79194))**:
   Loading a resource on Thread A and instantiating it on Thread B triggers readable thread-guard spam on nodes like `TileMap` (`TileMap.get_use_parent_material`, `get_transform`). Assets must be loaded and instantiated on the *same* background thread.
4. **Physics Compound Assignment Failure ([#83496](https://github.com/godotengine/godot/issues/83496))**:
   Mutating off-tree physics nodes in a worker thread via compound assignment (e.g., `area.position += offset`) fails because the property getter asserts `ERR_READ_THREAD_GUARD`. Direct property assignment (`area.position = new_pos`) succeeds.
5. **`ClassDB` Telemetry Race ([#122481](https://github.com/godotengine/godot/issues/122481))**:
   `ClassDB::class_get_default_property_value` has an open telemetry race condition when called from worker threads.

### The UI Perception Trap
If a loading screen is dismissed immediately upon resource completion (`ResourceLoader.THREAD_LOAD_LOADED`):
- The player will see a frozen frame of the *old* scene (e.g., the main menu 3D background) while the engine blocks for ~150 ms on `instantiate()` and ~400 ms on first-frame PSO compilation.
- To the player, the game appears to "stutter, freeze, and lag" after the loading screen is already gone.

### The Best Practice
1. **Single-Worker `instantiate()` + Deferred `add_child()`**:
   To eliminate the ~150 ms instantiation freeze from the main thread, instantiate on a dedicated background thread and defer tree attachment:
   ```gdscript
   # Dedicated worker thread (single loader thread only):
   var inst = packed_scene.instantiate()
   world_root.call_deferred("add_child", inst)
   ```
2. **Chunk Large Scenes to Avoid Atomic `add_child()` Freezes ([#102665](https://github.com/godotengine/godot/issues/102665))**:
   Attaching a 1,000+ node tree via `add_child()` is atomic and will hitch the main thread even when deferred. Decompose large environments into room/sub-scene chunks, instantiate each in the worker thread, and attach them one per frame using the 8 ms frame-budgeting pattern (Section 13).
3. **PSO Compilation Mitigations ([#114959](https://github.com/godotengine/godot/issues/114959))**:
   - Collapse branching options in `ParticleProcessMaterial` and custom shaders into uniform booleans to reduce combinatorial PSO variants.
   - Keep the loading screen overlay visible across `instantiate()`, `add_child()`, and at least one drawn frame (`await get_tree().process_frame`) to absorb driver PSO creation before revealing gameplay.

---

## 17. Scene Dependency Traversal vs. Directory Scanning for Prewarming

### The Engine Reality
To prewarm a scene, scripts typically call [ResourceLoader.get_dependencies()](https://docs.godotengine.org/en/stable/classes/class_resourceloader.html#class-resourceloader-method-get-dependencies):
```gdscript
var deps: PackedStringArray = ResourceLoader.get_dependencies(scene_path)
```

### The Incomplete Dependency Trap
`get_dependencies()` only returns dependencies explicitly declared in the `.tscn` or `.tres` text headers (`[ext_resource ...]`).
It does **not** reliably discover:
- Textures referenced dynamically inside GDScript code via string paths (`load("res://textures/foo.png")`).
- Sub-resources embedded within imported 3D glTF/GLB models or external material libraries that haven't been opened yet.
- Secondary effect textures loaded conditionally (e.g., muzzle flashes, blood decals, UI icons).

### The Solution: Hybrid Traversal & UID Normalization
A robust prewarming routine should combine recursive dependency traversal with directory scanning:
1. **Normalize Dependency Strings**: In Godot 4.x, `ResourceLoader.get_dependencies()` returns compound entries:
   - `uid://<id>::<type>::<fallback_path>`
   - `uid://<id>::::<fallback_path>`
   - `<path>::<type>`
   - `uid://<id>`
   Passing these raw compound strings to `ResourceLoader.exists()`, `FileAccess.file_exists()`, or custom filters treats the string as a UID (due to `uid://` prefix) but fails UID integer parsing due to `::` delimiters, causing Godot C++ to log:
   ```text
   Condition "p_id == INVALID_ID" is true. Returning: String()
   core/io/resource_uid.cpp:196 @ get_id_path()
   ```
   Furthermore, `ResourceLoader.exists()` returns `false`, causing traversal loops to prematurely prune nested subscenes. Callers must extract the fallback path (section 3 via `.get_slice("::", 2)`) or safely resolve `uid://` via `ResourceUID.has_id()` / `ResourceUID.get_id_path()` before testing existence or recursing into subscenes.
2. Recursively walk `ResourceLoader.get_dependencies()` for `.tscn`, `.tres`, and `.material` files to capture explicit tree dependencies.
3. Use [DirAccess](https://docs.godotengine.org/en/stable/classes/class_diraccess.html) to scan known level asset directories (e.g. `res://level/textures`, `res://player/textures`) to catch orphaned or dynamic assets.
4. Filter out format-incompatible textures before prewarming—specifically:
   - Light projector textures (`spotlight_projector`) which require CPU `ImageTexture` (Section 5).
   - EXR radiance maps or HDR environment textures requiring specific float formats.

---

## 18. [moved] Windows `RenderingDevice` Driver Defaults & Silent Fallbacks

Moved to `DSGD_QUIRKS.md` P06. ID retired; do not reuse.

---

## 19. Single-`ID3D12Device` Rule & Engine Handle Borrowing

### The Architectural Principle
The DirectStorage GDExtension never creates its own Direct3D 12 device (`D3D12CreateDevice`). Instead, it borrows Godot's active logical device handle via:
```cpp
uint64_t dev_ptr = rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_LOGICAL_DEVICE, RID(), 0);
ID3D12Device *device = reinterpret_cast<ID3D12Device *>(dev_ptr);
```

### Why Separate Devices Break DirectStorage
Creating a second `ID3D12Device` inside an extension creates separate VRAM allocation heaps, separate command queues, and distinct synchronization fence domains. Transferring GPU textures between two independent devices requires expensive cross-adapter copies or CPU staging buffers, completely defeating DirectStorage's high-speed GPU decompression advantage.

### The Invariant Rule
D3D12 device, command queue, and resource handles flow **engine -> extension only**, never the reverse.

---

## 20. Direct3D 12 State Ownership & Barrier Exclusivity

### The Engine Reality
DirectStorage GPU destination requests (`DSTORAGE_DESTINATION_TEXTURE_REGION` / `DSTORAGE_DESTINATION_MULTIPLE_SUBRESOURCES_RANGE`) require destination `ID3D12Resource` allocations to be in `D3D12_RESOURCE_STATE_COMMON` (`dstorage.h:404-406`). However, the `ID3D12Resource` COM interface exposes no current-state query method.

### The Hazard: Extension-Side Resource Barriers
Only Godot's `RenderingDevice` tracks and manages resource state transitions. If the extension attempted to record its own `ResourceBarrier` commands, it would race with Godot's per-frame render command list recording and corrupt engine state tracking.

### The Defensive Contract
As implemented in `src/platform/win32/ds_win32_backend.cpp:1823-1848`:
1. The extension tracks destination resources in flight (`s_resource_guards`).
2. If a new request targets an `ID3D12Resource` that is currently in flight, the request is rejected immediately with an error rather than attempting speculative barriers or silent CPU fallback.
3. The extension never transitions destination resource states directly; it relies on Godot's render thread to transition textures after completion fences signal.

---

## 21. Virtual Filesystem vs. Raw NVMe Paths (`.pck` vs. `.dspkg` Sidecars)

### The Engine Reality
DirectStorage's Windows API (`IDStorageFactory::OpenFile`) bypasses high-level user-mode file systems and speaks directly to the Windows storage subsystem using Win32 kernel `HANDLE`s and absolute NTFS/NVMe file paths.

### The `.pck` File Limitation
Assets bundled inside Godot's default `.pck` file (`res://`) are virtual sub-allocations packed into a single archive file. They have no individual OS file handles or sector alignments on disk, making it physically impossible for DirectStorage BypassIO to read from them directly.

### The Exporter Solution
DirectStorage textures cannot be packed inside the standard Godot `.pck`:
1. The custom export plugin (`ds_export_plugin.gd:162-166`) calls `skip()` on texture payloads during export, stripping raw binary data out of the PCK while preserving `.import` remap tables.
2. Texture payloads are bundled into loose sidecar container archives (`textures.dspkg`) deployed alongside the executable.
3. Any new DirectStorage asset container must follow the same skip + sidecar pattern.

---

## 22. Foreign `std::thread`s and Fail-Closed Engine Gates

### The Engine Reality
The extension's background completion and fence-monitoring routines execute on native C++ `std::thread`s (`ds_win32_backend.h`, `ds_fallback_backend.h`), which are not created by Godot's `Thread` system.

### How Godot Identifies Foreign Threads
In `core/os/thread.cpp:40-41`:
```cpp
SafeNumeric<uint64_t> Thread::id_counter(1);
thread_local Thread::ID Thread::caller_id = Thread::id_counter.increment();
```
Whenever an unmanaged OS thread touches Godot code that evaluates `Thread::get_caller_id()`, Godot allocates a fresh unique ID from the atomic counter (> 1).

### The Architectural Guarantee
Because `caller_id` is never `MAIN_ID` (`1`) and never matches the render thread's ID:
- `Thread::is_main_thread()` evaluates to `false`.
- `RenderingServer::is_on_render_thread()` evaluates to `false`.

All engine thread-affinity guards automatically **fail closed** on foreign backend threads. Furthermore, because `Node` explicitly opts out of signal mutexes (`node.h:426`: `_uses_signal_mutex() == false`), attempting to invoke node methods or signal connections from foreign threads risks memory corruption rather than safe lock contention (see Section 16). Do not attempt to "adopt" background worker threads into Godot's registry without auditing every single guard.

---

## 23. Deferred `emit_changed()` Delivery During Threaded Loads

### The Engine Reality
When loading resources on worker threads via `ResourceLoader.load_threaded_request()`, calling `Resource::emit_changed()` does **not** trigger signal connections synchronously.

### The Engine Mechanism
In `core/io/resource.cpp:54-57`:
```cpp
if (ResourceLoader::is_within_load() && !Thread::is_main_thread()) {
    ResourceLoader::resource_changed_emit(this);
    return;
}
```
Off-thread notifications are routed to `ResourceLoader::resource_changed_emit()`, which records the callable under `thread_load_mutex` and defers execution to the main thread loop.

### The Rule
Custom loaders and resource types constructed in worker threads must not rely on synchronous `changed` signal execution; all listeners must be prepared for deferred delivery.

### Version notes
Verified on 4.7.3 and 4.8: `Resource::emit_changed()` routes off-thread calls to `ResourceLoader::resource_changed_emit()` only while `ResourceLoader::is_within_load()` is true (`core/io/resource.cpp:49-60`). That helper invokes the task-local `resource_changed_connections` under `thread_load_mutex` (`core/io/resource_loader.cpp:1201-1211`); it does not queue a main-loop callable. An off-thread `emit_changed()` outside a load calls `emit_signal(changed)` directly. The rule still holds because listeners are not signalled synchronously during a worker load.

---

## 24. Nested `ResourceLoader::load()` Re-Spawning in Worker Threads

### The Engine Reality
If code executing inside a `WorkerThreadPool` background task invokes `ResourceLoader::load()` synchronously, Godot detects that the calling thread is already an active pool worker (`core/io/resource_loader.cpp:730-737`):
```cpp
if (WorkerThreadPool::get_singleton()->get_caller_task_id() != WorkerThreadPool::INVALID_TASK_ID) {
    thread_mode = LOAD_THREAD_SPAWN_SINGLE;
}
```

### The Architectural Behavior
Instead of executing the nested load inline on the current thread, Godot re-spawns it as a separate engine-owned task. This guarantees that all pool-task resource loads are initiated and tracked by the engine, simplifying cyclic load detection and task awaiting.

### The Rule
Recursive loads from worker threads do not deadlock, but task identity changes. Scripts and loaders must not assume `get_caller_task_id()` continuity across nested load calls.

---

## 25. `ImageTexture` Worker-Safety by Construction

### The Engine Reality
As detailed in Section 2, `Texture2DRD` cannot be constructed on background worker threads because `get_driver_resource()` and `RenderingDevice::free_rid()` require render-thread affinity. In contrast, the CPU fallback path decompressing into [ImageTexture](https://docs.godotengine.org/en/stable/classes/class_imagetexture.html) is safe on worker threads by construction.

### The Engine Mechanism
1. An [Image](https://docs.godotengine.org/en/stable/classes/class_image.html) buffer resides purely in CPU RAM and has no thread affinity constraints.
2. When passed to `ImageTexture::set_image()` on a worker thread (`image_texture.cpp:82`), it delegates to `RenderingServer::texture_2d_create()`.
3. In `RenderingServerDefault::texture_2d_create()` (`servers/rendering/rendering_server_default.h:147-150`), Godot allocates an RID immediately and marshals the underlying GPU texture initialization through the `command_queue` when called off the server thread:
   ```cpp
   command_queue.push(RSG::texture_storage, &RendererTextureStorage::texture_2d_initialize, ret, p1);
   ```

### The Rule
Constructing and populating `Image` and `ImageTexture` on background worker threads is completely free of thread-affinity hazards on real renderers (`RendererRD` and `GLES3`, where `texture_owner` is instantiated with `THREAD_SAFE = true`), justifying its use as the authoritative, stall-free fallback pathway during threaded scene loads. Under `--headless` (`RendererDummy`) on Godot < 4.8, `texture_owner` is **not** thread-safe; see Section 84 (`Q84`).

---

## 26. `RenderingDevice::texture_create` Demands a Single Packed Blob for 2D

### The Engine Reality
When creating a 2D texture through [RenderingDevice.texture_create()](https://docs.godotengine.org/en/stable/classes/class_renderingdevice.html#class-renderingdevice-method-texture-create), Godot requires the `data` array to contain **exactly one** `PackedByteArray** holding all mip levels concatenated into a single continuous buffer (`servers/rendering/renderer_rd/rendering_device.cpp:1636-1638`):
```cpp
ERR_FAIL_COND_V_MSG(p_format.mipmaps <= 1 && data.size() != 1, RID(), ...);
ERR_FAIL_COND_V_MSG(data.size() != 1, RID(), "Invalid length (" + itos(data.size()) + ")");
```

### The Trap: One Array Per Mip
A natural implementation passes one array element per mip level (8 mips -> 8 array entries), mirroring how the container stores independently compressed mip streams. The driver rejects this outright with `invalid length (8)`, and the texture silently falls back to the CPU `ImageTexture` path—leaving GPU decompression permanently unproven with zero in-run errors pointing at the real cause.

### The Invariant Rule
Concatenate all mip payloads into one tight `packed_init` blob (bounds-checked, overflow-checked) and call `texture_create(fmt, view, { packed_init })` exactly once for 2D textures. The per-mip splitting required by DirectStorage destinations (Section 8) applies to *requests*, never to the `texture_create` data array.

---

## 27. `Texture2DRD` Is a Non-Owning View: Dropping the Last `Ref` Leaks the RID

### The Engine Reality
[Texture2DRD](https://docs.godotengine.org/en/stable/classes/class_texture2drd.html) is a thin wrapper around a raw `RenderingDevice` texture RID. Its destructor **never** frees the underlying device texture. Consequently, every cache-side owner-loss—evict, `clear()`, capacity replacement, disable, shutdown—must explicitly release the RID or it leaks until device teardown. In production profiling this scaled with GPU-resolve count (hundreds of RIDs held at shutdown) with zero in-run errors and flat memory deltas, making it invisible to every probe except a shutdown census.

### The Release Discipline
As implemented in `src/integration/ds_texture_cache.cpp`:
1. Hold the evicted `Ref` locally until its RID is freed inline or queued— the RID value itself survives `Texture2DRD` death, so the handle stays valid after the wrapper dies.
2. `RenderingDevice::free_rid()` asserts the render thread (`ERR_RENDER_THREAD_GUARD`, see Section 2), so off-render-thread callers must queue the RID and post a drain worker via `RenderingServer::call_on_render_thread()`. Missing or dead singletons (headless Dummy driver, module teardown) skip the free—no live device means no live GPU resource.
3. Remove the map entry *before* freeing (idempotent: a repeat evict finds nothing and frees nothing), and gate every free with `texture_is_valid()`—a re-stored evicted texture still carries its stale handle, and a second free spams `Attempted to free invalid ID`.
4. Perform all of the above **outside** the cache mutex (`free_rid` takes `RenderingDevice` locks; the deferred path crosses threads).

### Second Owner: Uncached Textures (`DSTextureOwner`, #0126)
Ignored cache modes (`CACHE_MODE_IGNORE`/`IGNORE_DEEP`) and a disabled cache never reach `store()`, so the cache cannot be the owner there. Those textures carry a `DSTextureOwner` (`src/integration/ds_texture_owner.{h,cpp}`) instead: attached through Object metadata, armed with the device RID, released by its destructor through `DSTextureCache::release_owned_rid()` — the same queue and render-thread discipline as above.
- The armed RID lives in a side table keyed by the texture's instance id, not inside the attached object: `disarm()` must work without `Object::cast_to`, which is ClassDB-based on 4.7 and fails in builds that link these sources without module registration (`gdextest`).
- `store()` disarms on acceptance, so a RID is freed exactly once — by the cache or by the owner, never both.
- The queue self-drains: a drain is scheduled even when every RID was deferred, and a drain that re-queues still-in-flight RIDs re-arms on the next drawn frame (`RenderingServer::request_frame_drawn_callback`; never `call_on_render_thread`, which runs inline on the render thread and would recurse). Consecutive no-progress drains stop after 240 attempts with one warning; the RIDs stay queued for the next release.
- Teardown: `flush_deferred_rid_releases(clean)` runs only after `DSContext::shutdown_ds()`, and only when `was_last_shutdown_clean()` is true. If the backend's drain timed out, hardware DMA may still be live, so the queue is left untouched and the RIDs die with the device — matching the backend's own timeout path, which leaks handles deliberately.
- `DSTextureOwner::shutdown()` runs first in module deinit (late destructors skip the engine) and `initialize()` re-arms it on module init, so an init → uninit → init cycle cannot leave releases latched off.
- The retry cap resets on progress, on an empty drain, **and** whenever a new wave of deferred RIDs is queued — so a capped, permanently-stuck RID cannot suppress retries for later releases. A drain that re-queues because there is no device arms no retry at all (nothing to free, and Godot never brings a `RenderingDevice` up later in the process).
- Environment assumption this now **depends on**, rather than merely benefiting from: Godot's default Safe thread model, where the main thread *is* the render/server thread (Section 2). Three things rely on it — `flush_deferred_rid_releases()` only frees when `is_on_render_thread()` is true at teardown, the retry posts `request_frame_drawn_callback` from the render thread (its callback list is not locked), and callers of `release_owned_rid()` free inline only because the main thread qualifies. Under a threaded render model this degrades safely (the flush bails without touching the queue, retries wait for the next explicit release) but the exit census stays dirty.
- Extension teardown still has a live device: `MODULE_INITIALIZATION_LEVEL_SCENE` deinit runs **before** `RenderingServer::finish()` / `memdelete(rendering_server)` (`main.cpp:907-920`), so a GDExtension can still query the RenderingDevice and free RIDs there. That is why the exit flush works — do not assume the device is already gone.
- `is_resource_in_flight()` is not valid after shutdown: it short-circuits to `false` on `!initialized || shut_down || !active_backend`, so liveness checks must run **before** `shutdown_ds()`. Free first, shut down second — and do both in one callback rather than relying on teardown order.
- A disabled cache is a **residency** decision, not a performance switch: `store()` refuses, so those textures are owned by `DSTextureOwner` and the GPU path still runs (measured with `texture_cache_enabled=false`: 8/8 loads on the GPU path, 0 leaked RIDs). What it does cost is reuse (every load re-reads and re-decodes), engine residency, and **prewarm** — async prewarm refuses up front on both the GPU and CPU paths (`can_own(CACHE_MODE_REUSE)` false), because a prewarmed texture that nothing holds would be released immediately. Disabling also empties the existing entries.

### Upstream: Engine-Side Survivors Still Leak (godotengine/godot#116815, open)
`Texture2DRD` scope-exit never frees the RID even outside any cache: a tool-script repro (`texture_create` + `set_texture_rd_rid`, texture dropped at function end) exits with `WARNING: 1 RID of type "Texture" was leaked` on D3D12 Forward+ (4.5.1/4.6/master, `needs testing`, no fix). Our game-run D3D12 proof shows the same mechanism from the other side — cache fully cleared (`cached_count=0`), scene instance freed, threaded texture released, 10-frame drain, yet exactly 2 RIDs leak with a clean ObjectDB. Those survivors are engine-held (`ResourceCache` residents via `take_over_path`, scene subresources, thread-load results): no owner remains to `free_rid` them, and the wrapper will not do it. Treat small-count exit residuals with empty caches as this upstream behavior, not as evict-path regressions; only a scaling-with-resolve-count census indicates our bug.

### Test-Script Holder Hygiene for the Shutdown Census
Headless test scripts that retain texture `Ref`s in script-level arrays (or locals) until `quit()` produce their own exit noise — `WARNING: N ObjectDB instances were leaked at exit` plus `ERROR: N resources still in use at exit` — which masks the census above. Clear every holder (`array.clear()`, `unref()` locals) after the final RID check and before `_finish()`; a proof script that does so exits with zero ObjectDB/resource warnings, leaving any residual as a genuine signal.

---

## 28. Per-Path I/O Cost Reality: `exists()` Probes and Cold Opens

### The Engine Reality
Two measured costs on Windows (Godot 4.7.2, NVMe, ~100-path microbenches) dominate texture hand-off time far beyond parsing or allocation:
1. **`ResourceLoader.exists()` averages ~85 usec per call.** Each invocation performs a full loader iteration over every registered `ResourceFormatLoader`. A first-draft gate calling it once per path held warm enqueue at ~9 ms for 100 textures—worse than the ~40 usec `.import` parse it was meant to skip.
2. **First-touch `FileAccess::open()` variance spans 67–640 usec per path.** On a cold OS disk cache, merely *opening* 100 files costs 8–87 ms before a single byte is parsed, while the same set served warm costs a fraction of that.

### The Rules
- Never call `ResourceLoader.exists()` per path inside a hot loop. Probing the `.import` file directly with `FileAccess::file_exists()` measured ~7 usec with outcome-identical results and replaced the gate.
- Budget cold-start I/O, not just parsing: 100 textures cost 1 bulk read instead of 100 cold opens when bundled into `textures.dspkg`. In early iterations, a sidecar index (`textures.headers.idx`) was used to cache loose `.dstex` headers; this was deprecated and removed once `DSPkg` consolidated all entry headers into its in-memory directory table loaded upon opening, giving instantaneous header resolution across all bundled textures without separate sidecars. Cache both outcomes (found path *and* miss) so repeat prewarms serve failures with one stat and zero opens.

---

## 29. Autoloads Initialize Under `-s` Custom-`SceneTree` Runs

### The Engine Reality
The common belief is that running `godot -s headless_tests/test_foo.gd` with a script extending `SceneTree` bypasses project autoloads, since the script replaces the main loop. Empirically (Godot 4.7.2, `--headless --path project -s ...`), **autoload singletons still initialize**: both the `DSBatchManager` autoload (`[DirectStorage] Autoload initialized...`) and unrelated autoloads fired `_ready()` and entered the tree before the test script's `_initialize()` ran.

### The Consequence for Tests
A headless streaming test cannot assume it owns the flush/collect pipeline exclusively—the autoload's `_process()` concurrently calls `flush_stream_async()` / `collect_completed_results()` / `poll_completed()` on the same singletons. This is safe *only* because every step of the frame driver is idempotent (busy flush keeps the queue, harvest collects finished batches, progress polls pure state). Test harnesses must be written against concurrent driving, and must still drive the pipeline manually frame-by-frame for determinism rather than assuming quiescence.

### The Rule
Design autoload frame drivers so that double-driving (autoload `_process` plus manual test pumping) is harmless, and never assert exact submit/flush counts that a concurrent driver could perturb—assert bounds (`1 <= submits <= slack`) instead.

---

## 30. [moved] DirectStorage Queue Capacity Saturation & Stall at High Multi-Mip Volumes

Moved to `DSGD_QUIRKS.md` P07. ID retired; do not reuse.

---

## 31. `Texture2DRD` Pipeline Incompatibilities & Bifurcated Prewarm in Godot 4.7 Forward+

### The Architectural Reality
[Texture2DRD](https://docs.godotengine.org/en/stable/classes/class_texture2drd.html) is an engine wrapper originally intended for raw compute shader output buffers and viewport textures. Wrapping prewarmed DirectStorage textures in `Texture2DRD` without format provisioning and strict pipeline boundaries triggers three distinct, fatal failures across Godot 4.7's rendering architecture:

1. **2D CanvasItem Batch Renderer Failure (`RendererCanvasRenderRD`)**:
   - In Godot 4.7 Forward+, all 2D canvas drawing (crosshairs, HUD, fonts, UI elements) is processed by `RendererCanvasRenderRD` (`servers/rendering/renderer_rd/renderer_canvas_render_rd.cpp:3017-3023`).
   - Batch uniform-set creation fails when a diffuse / normal / specular / sampler RID is null or invalid. CanvasTexture tracking (`:3029-3040`) is opt-in invalidation only.
   - Raw `Texture2DRD` instances hit the failure below when their backing RIDs are not yet valid or bound as CanvasItem textures:
     ```text
     ERROR: Failed to create uniform set for batch.
        at: (servers/rendering/renderer_rd/renderer_canvas_render_rd.cpp:3023)
     ```
2. **D3D12 sRGB Material Views & the RD Share Gate**:
   - Godot's 3D PBR material pipeline requires an sRGB format view for Albedo sampling (`servers/rendering/renderer_rd/storage_rd/texture_storage.cpp:2221-2233`) created via `texture_create_shared`.
   - The RenderingDevice enforces an RD-level gate: the view format must be in `allowed_shared_formats` (`servers/rendering/rendering_device.cpp:1792-1793`; populated at `:1719`, appended by `_texture_ensure_shareable_format` at `:2591-2596`). Without the entry, `texture_create_shared` returns an invalid `RID()`.
   - The D3D12 driver itself always creates typeless resources (`drivers/d3d12/rendering_device_driver_d3d12.cpp:1280`); the failure is the RD-level early-out, not a D3D12 view rejection. Creating a raw `Texture2DRD` via `rd->texture_create()` without routing through `_texture_ensure_shareable_format()` leaves the sRGB view invalid:
     ```text
     ERROR: Texture (binding: 1, index 0) is not a valid texture.
        at: (servers/rendering/rendering_device.cpp:4502)
     ```
3. **Asynchronous Initialization Race & Placeholder Dummy Substitution**:
   - In Godot engine source (`scene/resources/texture_rd.cpp:82`), `Texture2DRD::set_texture_rd_rid()` does **not** immediately bind the texture; it defers assignment to the render thread via `RenderingServer::call_on_render_thread()`.
   - If a scene node or material queries `get_rid()` on the main thread before that callback executes, `texture_rd.cpp:57-60` detects `texture_rid.is_null()` and substitutes a temporary placeholder dummy (`texture_2d_placeholder_create()`).
   - Materials bound against the placeholder can then hit generic draw-list validation errors (invalid-texture at `rendering_device.cpp:4502`, or `Uniforms were never supplied for set (%d)` at `:6033,:6197,:6562,:6845,:6985` which fires when no set is bound at all). The placeholder masks the null but binds the wrong content/format.

### The Rule
Bifurcate prewarm: wrap 3D PBR color textures in `Texture2DRD` with an sRGB shareable format; restrict `ImageTexture` to 2D UI, decals, and CPU readback paths.

### The Solution: Bifurcated Asset Prewarm Policy
Rather than abandoning GPU DirectStorage streaming entirely or applying `Texture2DRD` indiscriminately, Godot 4.7's architecture mandates a bifurcated pipeline:

1. **3D PBR Color Textures (BC1/BC2/BC3/BC7, RGBA8 Family)**:
   - Streamed via DirectStorage GPU GDeflate DMA directly into VRAM and wrapped in [Texture2DRD](https://docs.godotengine.org/en/stable/classes/class_texture2drd.html).
   - **Fix for Failure #2 (sRGB share gate)**: Call `rd_fmt->add_shareable_format(base)` followed by `rd_fmt->add_shareable_format(srgb)` before `texture_create()` (see Section 44 / Q44).
   - **Fix for Failure #3 (Async placeholder race)**: Allocate and wrap `Texture2DRD` during the batched prewarm step. When the scene later loads via `ResourceLoader.load(..., CACHE_MODE_REUSE)`, the render-thread RID assignment has already completed and cached textures bind without placeholders.
2. **2D/UI, Decals, Light3D Projectors, and CPU Readback Assets**:
   - Strictly prewarmed/loaded as standard [ImageTexture](https://docs.godotengine.org/en/stable/classes/class_imagetexture.html) (via `DSTEX_FLAG_AS_IMAGE_TEXTURE`).
   - Eliminates Failure #1 (`RendererCanvasRenderRD` uniform set crashes) and completely avoids synchronous GPU staging readback stalls (`texture_get_data()`).

---

## 32. [moved] Sub-Thread Worker Contention & Cooperative CPU Decompression Fallback

Moved to `DSGD_QUIRKS.md` P08. ID retired; do not reuse.

---

## 33. [moved] Concurrent Pipeline In-Flight Dependency Awaiting (`pending_paths` & Condition Variable)

Moved to `DSGD_QUIRKS.md` P09. ID retired; do not reuse.

---

## 34. Exported Build Texture Discovery: `.godot/imported` Absence & Sidecar `.dspkg` Querying

### The Engine Reality
In the editor and development builds, imported textures reside as loose `.dstex` files inside `.godot/imported/`. In exported release or debug builds, `.godot/imported/` does **not** exist on disk, and textures are stripped from `.pck` into loose sidecar container archives (`textures.dspkg`, Section 21) when bundling is enabled in the export plugin.

### The Pitfall: Empty Directory Scans in Exported Binaries
Any prewarming script that relies on scanning directory trees (`res://...`) or probing `.godot/imported` via `FileAccess.file_exists` will find 0 textures in an exported binary, silently failing to prewarm any assets.

### The Rule: Direct `.dspkg` Archive Querying
In exported builds (`OS.has_feature("template")`), prewarming routines must query `DSPkg` directly:
```gdscript
if OS.has_feature("template"):
    var dspkg := DSPkg.new()
    if dspkg.open(ProjectSettings.globalize_path("res://textures.dspkg")) == OK:
        for entry in dspkg.get_entries():
            texture_paths.append(entry)
```
Querying the package manifest directly from the sidecar archive header guarantees 100% texture discovery in exported games without relying on the editor-only imported cache directory.

---

## 35. [moved] Texture Cache Capacity Eviction vs. Externally-Bound `Texture2DRD` RIDs

Moved to `DSGD_QUIRKS.md` P10. ID retired; do not reuse.

---

## 36. RID Namespace Gotcha in GDScript Diagnostics (`texture_is_valid`)

### The Engine Reality
In Godot, `Texture2D.get_rid()` returns a `RenderingServer` RID across all texture subclasses — including both `ImageTexture` (`scene/resources/image_texture.cpp:132-138`) and `Texture2DRD` (`scene/resources/texture_rd.cpp:56-63`).
`Texture2DRD` wraps an underlying `RenderingDevice` texture RID, but exposes it via `get_texture_rd_rid()` (bound as the GDScript property `texture_rd_rid`, `texture_rd.cpp:117-119`).
Meanwhile, `RenderingDevice.texture_is_valid(RID)` (`servers/rendering/rendering_device.cpp:2915-2919`) strictly queries `RenderingDevice`'s internal texture owner (`texture_owner.owns(p_texture)`).

### The Pitfalls
1. **Passing `get_rid()` to `RenderingDevice`**: Passing `tex.get_rid()` to `rd.texture_is_valid()` passes a `RenderingServer` RID into the `RenderingDevice` namespace, returning `false` (or throwing errors) even for valid `Texture2DRD` instances.
2. **False Positives on `ImageTexture`**: A diagnostic script that validates scene textures against `RenderingDevice` cannot check `ImageTexture` at all, because `ImageTexture` device allocations are managed internally by `RenderingServer` and do not expose a `texture_rd_rid`. Checking an `ImageTexture` with `rd.texture_is_valid()` flags every healthy CPU/streamed texture as invalid.

### The Rule
When writing GDScript test harnesses or diagnostics to verify hardware VRAM residency:
- Gate the check on `tex is Texture2DRD`.
- Inspect `(tex as Texture2DRD).texture_rd_rid`, **never** `tex.get_rid()`.
- Guard with `rd != null`, `rd.has_method("texture_is_valid")`, and an early-out for headless/Compatibility runs (Section 11):
```gdscript
if tex is Texture2DRD:
    var rd_rid: RID = (tex as Texture2DRD).texture_rd_rid
    if rd and rd.has_method("texture_is_valid"):
        assert(rd.texture_is_valid(rd_rid), "Texture2DRD has invalid device RID")
```

---

## 37. Prewarm Progress Units Are Stream Requests, Not Textures

### The Engine Reality
A prewarm tag total starts at 0 and bumps once per enqueued stream request (`src/integration/ds_preloader.cpp:920-923`). With multi-mip splitting (Section 8), one texture issues ~5 requests, so a 30-texture chunk reports progress in units of ~150.

### The Pitfall: Count-Based Bar Mapping Overshoots
Treating `done` as a texture count (`(base + done) / total_textures`) overshoots the bar to clamped-full mid-chunk, then snaps back at the next chunk — a visible flash between full and actual. Map the ratio instead, and guard the `(0, 0)` initial callback:
```gdscript
var ratio := float(done) / float(maxi(total, 1))
bar.value = ((base_count + ratio * chunk_count) / total_textures) * max_progress
```

---

## 38. [moved] Loading-Screen Errors Belong to the Visible Scene, Not the Loading One

Moved to `DSGD_QUIRKS.md` P11. ID retired; do not reuse.

---

## 39. [moved] Refcount Guards Must Read Pristine Counts (No Retain-Before-Check)

Moved to `DSGD_QUIRKS.md` P12. ID retired; do not reuse.

---

## 40. `ResourceLoader.load_threaded_request()` with `use_sub_threads = true` Causes Deadlocks and Race Conditions

### The Engine Reality
In Godot 4.x (`core/io/resource_loader.cpp` and `core/io/resource_format_binary.cpp:639`), setting `p_use_sub_threads = true` instructs Godot's binary format loader to distribute external scene sub-dependencies (`.glb`, `.scn`, `.tres`, `.wav`) as parallel asynchronous tasks across Godot's `WorkerThreadPool` (`LOAD_THREAD_DISTRIBUTE`).

### The Bug / Deadlock Mechanism
When a complex scene contains multiple models or sub-scenes that share common dependencies (e.g. shared materials, collision shapes, sound effects):
1. **Race Condition in `thread_load_tasks`**: Sub-tasks for internal dependencies are registered without user-facing load tokens (`p_for_user = false`). When one worker thread finishes loading a shared sub-resource, it unreferences the task and removes it from `thread_load_tasks`.
2. **Missing Token Assertion Failure**: A second worker thread that was awaiting or loading the same dependency calls `_load_complete_inner()`, finds `!thread_load_tasks.has(local_path)` at `core/io/resource_loader.cpp:1041`, and logs:
   ```text
   ERROR: Bug in ResourceLoader logic, please report.
      at: _load_complete_inner (core/io/resource_loader.cpp:1041)
   ERROR: Can't load dependency: 'res://path/to/material.tres'.
   ```
3. **Deadlock in `WorkerThreadPool::yield()`**: If tasks have mutual or nested dependencies, worker threads can enter an unresolvable wait loop in `_run_load_task()`, hanging permanently at 85%–92% completion. No error is emitted while deadlocked because the threads are suspended waiting on condition variables.
4. **Cascading Teardown Errors on Window Close**: If the user closes the frozen window, Godot begins engine teardown. The suspended worker threads wake up to an already-erased `thread_load_tasks` table, dumping dozens of `Can't load dependency` and `Failed loading resource` errors simultaneously.

### The Rule
Never pass `use_sub_threads = true` to `ResourceLoader.load_threaded_request()` for complex scenes with interdependent hierarchies. Always set `use_sub_threads = false`:
```gdscript
ResourceLoader.load_threaded_request(LEVEL_PATH, "", false, ResourceLoader.CACHE_MODE_REUSE)
```
Because DirectStorage has already prewarmed and cached all heavy textures in `DSTextureCache` and `ResourceCache`, single-threaded background parsing is near-instantaneous (~300 ms), completely stable, and immune to `WorkerThreadPool` race conditions.

---

## 41. [moved] Main-Thread Frame Hitches from Fixed-Count Texture Polling & Synchronous Scene Dependency Traversal

Moved to `DSGD_QUIRKS.md` P13. ID retired; do not reuse.

---

## 42. Discarding Speculative Threaded Loads (`load_threaded_get` Consumption)

### The Engine Reality
When loading resources on worker threads via `ResourceLoader.load_threaded_request()`, Godot instantiates an internal `ThreadLoadTask` in `core/io/resource_loader.h`. This structure holds a strong `Ref<Resource> resource` and a `LocalVector<Ref<Resource>> resource_dependencies` container to ensure all sub-resources remain allocated during background parsing. Godot provides no cancellation method (such as `cancel_threaded_request()`). The task and its strong references remain registered in Godot's internal tracking tables until `ResourceLoader.load_threaded_get()` is called, which consumes the task and unregisters it.

### The Trap / Symptom
If a game issues a speculative `load_threaded_request()` during the main menu or a lobby (e.g. preloading `level.tscn` in anticipation of a Play click), and the player toggles off the option or leaves the menu without launching the scene, the un-retrieved task keeps the entire parsed scene graph alive in memory indefinitely.
In a production 3D title, this locks substantial GPU VRAM:
* High-dynamic-range `LightmapGI` baked texture arrays (e.g., `level.exr` uncompressed in VRAM): **~280 MiB**.
* 3D GLB mesh vertex, normal, tangent, and index buffers: **~180 MiB**.
* Total wasted VRAM: **~460 MiB** retained in memory even though the level is never played.

### The Rule
To cancel or trash a background `ResourceLoader.load_threaded_request()`, wait for completion and call `load_threaded_get()` then immediately nullify the reference; Godot has no cancel API and retains strong references permanently until consumed.

```gdscript
func _discard_speculative_scene_async(path: String) -> void:
	var status := ResourceLoader.load_threaded_get_status(path)
	while status == ResourceLoader.THREAD_LOAD_IN_PROGRESS:
		await get_tree().process_frame
		status = ResourceLoader.load_threaded_get_status(path)
	if status == ResourceLoader.THREAD_LOAD_LOADED:
		var discarded: Resource = ResourceLoader.load_threaded_get(path)
		discarded = null # Reference count drops to 0; Godot frees lightmaps and mesh buffers from VRAM
```
*(Implemented in `tps-demo/menu/menu.gd:334`)*

---

## 43. [moved] Unconditional Cache `clear()` and External RID Retention

Moved to `DSGD_QUIRKS.md` P14. ID retired; do not reuse.

---

## 44. Shareable Format Lists Must Contain the Base Format

### The Engine Reality
`RenderingDevice::texture_create()` validates the format's shareable list up front (`servers/rendering/rendering_device.cpp:1552`): when the list is non-empty, the texture's own base format must be present in it, otherwise creation fails closed with a null RID. The sRGB counterpart alone is not sufficient, even though only the counterpart view is what shaders actually sample.

### The Trap / Symptom
Adding only the sRGB counterpart via `add_shareable_format(srgb)` (the intuitive recipe for 3D PBR albedo sampling) fails every allocation:
```text
ERROR: If supplied a list of shareable formats, the current format must be present in the list
    at: texture_create (servers/rendering/rendering_device.cpp:1553)
```
The null RID silently kills the GPU branch, which then falls through to the CPU path — where a second, unrelated failure can mask the root cause entirely. This cost one red build plus a full debug cycle (see Q02 amendment).

### The Rule
Always `add_shareable_format()` the base format itself first, then the sRGB counterpart.
```cpp
rd_fmt->add_shareable_format(static_cast<RenderingDevice::DataFormat>(p_pixel_format));
rd_fmt->add_shareable_format(static_cast<RenderingDevice::DataFormat>(srgb_fmt));
```
Skip the list entirely when the format is already sRGB or has no D3D12 sRGB counterpart (floats, BC4/BC5/BC6, R16 family, and single/dual-channel masks R8, RG8, R8G8B8 — see Q31).

**D3D12 Driver Shareable Validation Trap**: In Godot's D3D12 driver (`rendering_device_driver_d3d12.cpp:1296`), every format in `shareable_formats` is checked against `RD_TO_D3D12_FORMAT[curr_format].family == DXGI_FORMAT_UNKNOWN`. DXGI does not support sRGB for 1- or 2-channel formats (`R8_SRGB` and `R8G8_SRGB` map to `{}` / unknown). If an invalid counterpart like `R8G8_SRGB` is added to `shareable_formats`, the driver fails with:
```text
ERROR: Format 'R8G8_Unorm' is not supported.
ERROR: servers/rendering/rendering_device.cpp:1704 - Condition "!texture.driver_id" is true. Returning: RID()
```
Notice the error prints the *base format* name (`FORMAT_NAMES[p_format.format]`), masking that the failure was caused by the illegal shareable counterpart. Handled in `src/formats/dstex_format.cpp:378` and `src/integration/ds_resource_format_loader.cpp:323`.

## 45. CPU Fallback Rejects Partial Mip Chains

### The Engine Reality
`Image::create_from_data()` with `use_mipmaps=true` demands the complete Godot mip chain down to 1x1 (`core/io/image.cpp:2455`). A 64x4 RGBA8 texture needs 7 levels totaling 1404 bytes. GPU upload has no such requirement — DirectStorage happily decompresses whatever subresources the file carries.

### The Trap / Symptom
A test asset carrying only 2 mips (1280 bytes) loads fine on the GPU path but fails the CPU fallback with:
```text
ERROR: Expected Image data size of 64x4x4 (RGBA8 with 6 mipmaps) = 1404 bytes, got 1280 bytes instead.
    at: initialize_data (core/io/image.cpp:2455)
ERROR: DSResourceFormatLoader: Failed to create GPU/Image texture for user://test_thread_affinity_texture.dstex
```
This asymmetry means a green GPU-path test can hide a broken CPU fallback; the sub-thread test (which forces CPU) caught it. Partial-chain production files would hit the same wall (tracked as issue #0039).

### The Rule
Never pass `use_mipmaps=true` to `Image::create_from_data` with partial mip chains; slice mip 0 and load with `use_mipmaps=false`.
Implemented via Graceful Base Fallback in `src/integration/ds_resource_format_loader.cpp:505,576` and `src/integration/ds_preloader.cpp:1092`: `ds_full_mip_chain_count(w, h)` detects partial chains (`1 < mips < full_chain`), copies base mip 0 pixels, and creates the `Image` with `use_mipmaps=false` alongside a warning (resolving issue #0039). Test payloads also build every level to 1x1 (64x4 = 7 mips) in `project/headless_tests/test_thread_affinity.gd` so mipmaps are preserved.

## 46. Engine Posts Throw Under Our Mutex

### The Engine Reality
`RenderingServer::call_on_render_thread()` is safe to call from extension threads (the Win32 backend's destination-query rendezvous depends on it), but invoking it while holding an extension-owned `std::mutex` threw an unknown (non-`std::exception`) object that escaped synchronously on the calling thread — no engine log, no crash, JSON still written. Bisected with stderr markers: identical post lock-free passes (`render_post_smoke` + `dma_fills_vram_texture` green on D3D12).

### The Trap / Symptom
`prewarm_gpu_async threw an unknown exception` from inside `pump_gpu_prewarm`, between the `Callable` construction print and the posted print — every statement individually innocent, only the under-lock post threw.

### The Rule
Never call into the engine while holding extension mutexes: pop state under lock, release, then post.
```cpp
// pump_gpu_prewarm: pop chunk under state().mutex, release, then post.
RenderingServer *rs = RenderingServer::get_singleton();
if (rs != nullptr) {
    Callable gpu_chunk_callable = callable_mp_static(process_gpu_chunk_on_render_thread);
    rs->call_on_render_thread(gpu_chunk_callable);
}
```
See Q02 (thread affinity), Q33 (render pump).

## 47. [moved] Fixture Deletes on Fresh res:// Files Fail (Defender Locks and the DirectStorage File Cache)

Moved to `DSGD_QUIRKS.md` P15. ID retired; do not reuse.

---

## 48. [moved] Background Ingestion Tasks Must Not Starve Main-Thread GPU Texture Completion

Moved to `DSGD_QUIRKS.md` P16 (retired there). ID retired; do not reuse.

---

## 49. Internal ProjectSettings & 64-Bit Integers Cause Inspector Warnings

### The Engine Reality
Godot 4's Inspector UI for integer properties (`EditorPropertyInteger` in `editor/inspector/editor_properties.cpp`) uses `EditorSpinSlider`, which stores and edits numerical values internally using IEEE-754 64-bit `double` floats. The maximum integer that can be represented with exact precision in a 64-bit float is `2^53 - 1` (`9,007,199,254,740,991`). When an integer setting exceeds this range, Godot warns about float truncation. Furthermore, calling `ProjectSettings.set_setting()` registers properties as user-visible in the Project Settings dialog by default.

### The Trap / Symptom
```
WARNING: editor/inspector/editor_properties.cpp:1611 - Cannot reliably represent '282234329283682123' in the inspector, value is too large.
```
When an addon or export plugin injects 64-bit hashes, bitmasks, or handoff flags (such as `(guid << 32) | manifest` archive pairing fingerprints or `bundle_dspkg` export booleans) into `ProjectSettings`, opening **Project -> Project Settings...** emits this warning spam. In addition, internal exporter state pollutes the settings tree and confuses developers about whether settings should be configured in Project Settings or in Export Presets.

### The Rule
Always call `ProjectSettings.set_as_internal(name, true)` for runtime handoff keys, export artifacts, and 64-bit integer values; Godot's Inspector represents integers with `double` floats and warns when values exceed 2^53 - 1 (`9,007,199,254,740,991`). Handled in `ds_export_plugin.gd:126-130` and `ds_plugin.gd:32-38`.

## 50. Never Include GDExtension DLL Folders in export_presets.cfg include_filter (The .pck Trapping Pitfall)

### The Engine Reality
When Godot exports desktop PC builds (Windows/Linux), its platform exporter (`EditorExportPlatformPC`) is architected to strip folder hierarchies and dump all GDExtension shared libraries (`.dll`, `.so`) directly into the export root directory alongside the `<game>.exe` executable.

At runtime, Godot loads dynamic libraries in `OS_Windows::open_dynamic_library` (`platform/windows/os_windows.cpp`):
```cpp
String path = p_path;
if (!FileAccess::exists(path)) {
    // This code exists so GDExtension can load .dll files from within the executable path.
    path = get_executable_path().get_base_dir().path_join(p_path.get_file());
}
p_library_handle = (void *)LoadLibraryExW(...);
```
If `FileAccess::exists(path)` is false, Godot automatically extracts `p_path.get_file()` and resolves the binary directly in `<exe_dir>`.

### The Trap / Symptom
```
ERROR: Can't open dynamic library: addons/my_plugin/bin/my_plugin.windows.template_debug.x86_64.dll. Error: Error 126: The specified module could not be found.
   at: open_dynamic_library (platform/windows/os_windows.cpp:544)
ERROR: Can't open GDExtension dynamic library: 'res://addons/my_plugin/bin/my_plugin.gdextension'.
   at: open_library (core/extension/gdextension.cpp:811)
ERROR: Error loading extension: 'res://addons/my_plugin/bin/my_plugin.gdextension'.
   at: load_extensions (core/extension/gdextension_manager.cpp:333)
```
When developers add `addons/my_plugin/*` to `include_filter` in `export_presets.cfg`, Godot copies the native `.dll` files **into the virtual `.pck` archive**.
At startup, `FileAccess::exists("res://addons/my_plugin/bin/my_plugin.dll")` returns **true** because the file exists inside the virtual `.pck`.
Because it returns true, Godot **skips the root directory fallback**. It passes the unmapped relative path `addons/my_plugin/bin/my_plugin.dll` to Windows' `LoadLibraryExW`.
Because Windows cannot read DLLs from inside a `.pck` archive and the physical subfolder does not exist on disk, Windows fails with **Error 126**.

In addition:
1. **DLL Naming is Arbitrary:** Godot does not require `windows.template_debug.x86_64` file naming. Any clean name (`dstorage_ext.dll`, `dstorage_ext.debug.dll`) works as long as mapped under `[libraries]` in the `.gdextension` file.
2. **Secondary Dependencies:** External SDK DLLs (e.g., Microsoft's `dstorage.dll` and `dstoragecore.dll`) must reside on the export root next to `<game>.exe` or be registered in the `.gdextension` `[dependencies]` section.
3. **Editor Memory Locking:** Commenting out or modifying an `@tool` `EditorExportPlugin` while the editor is running does not remove the active instance from memory; active editor sessions also lock DLL binaries on Windows.

### The Rule
Never put `.dll` files or GDExtension binary directories in `include_filter` in `export_presets.cfg`. Rely on Godot's built-in GDExtension exporter to place libraries flat in the executable root folder, and avoid custom export plugins attempting to recreate subfolder hierarchies.

---

## 51. [moved] GDExtension Editor Binary Redundancy & The 2-Binary Model

Moved to `DSGD_QUIRKS.md` P17. ID retired; do not reuse.

---

## 52. copy_absolute Globalizes Logical Paths, remove_absolute Does Not

### The Engine Reality
Godot's class reference says the same thing about both helpers — "Supports only absolute paths" — but the implementation disagrees (`core/io/dir_access.cpp`):
```cpp
Error DirAccess::copy_absolute(const String &p_from, const String &p_to, int p_chmod_flags) {
	Ref<DirAccess> d = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
	// Support copying from res:// to user:// etc.
	String from = ProjectSettings::get_singleton()->globalize_path(p_from);
	String to = ProjectSettings::get_singleton()->globalize_path(p_to);
	return d->copy(from, to, p_chmod_flags);
}

Error DirAccess::remove_absolute(const String &p_path) {
	Ref<DirAccess> d = DirAccess::create_for_path(p_path);
	return d->remove(p_path);          // raw string, no globalize_path
}
```
`rename_absolute` globalizes too. Only `remove_absolute` (and `move_absolute`, same shape) hands the literal `user://...` / `res://...` string to the platform filesystem, where it cannot resolve.

### The Trap / Symptom
A fixture-cleaning block copied from a working staging block looks correct and does nothing:
```
[PROBE] logical paths    err=0 (OK) dst_exists=true     # copy_absolute("user://a", "res://b")
[PROBE] globalized paths err=0 (OK) dst_exists=true
```
`remove_absolute` returns a failure that fixture cleanup usually ignores, so fixtures accumulate silently. When the leftover is the staged archive, the *next* run dies with `DSPkg: Could not open file for writing` (or, on D3D12, keeps the archive locked in the backend's `IDStorageFile` cache until the context is shut down — Q47). Five headless suites carried this pattern before being fixed in one pass.

### The Rule
Always pass `ProjectSettings.globalize_path()` to `DirAccess.remove_absolute()`; never rely on the `user://` or `res://` form, and check the returned Error.
```gdscript
DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
```
Pair it with a loud failure (`_fail`/`push_warning`) rather than a bare call, so a survived fixture is visible (Q47). Fixed in `test_corruption_fuzz.gd`, `test_dspkg_alignment.gd`, `test_integration.gd`, `test_formats.gd`, and `test_prewarm_and_threading.gd`.

---

## 53. `--check-only --script` Cannot Validate Extension GDScript

### The Engine Reality
`godot --headless --check-only --script some.gd` parses the single file in isolation. It does not scan the project, so `preload("uid://...")` cannot be resolved, and it does not initialize GDExtension modules, so classes registered by the extension do not exist in `ClassDB`.

### The Trap / Symptom
A perfectly valid test file reports a wall of errors, and the workspace rule "zero Parse Errors before concluding a turn" looks violated:
```
SCRIPT ERROR: Parse Error: Preload file "uid://ctg5hksd01gao" does not exist.
SCRIPT ERROR: Parse Error: Could not find type "DSRequest" in the current scope.
SCRIPT ERROR: Parse Error: Identifier "DSRequest" not declared in the current scope.
ERROR: Failed to load script "res://project/.../benchmark_common.gd" with error "Parse error".
```
Nothing about the file is wrong. Worse, the check is *silently permissive* about what actually breaks at runtime: a misspelled method, a wrong arity, or a property that does not exist on the extension class all pass, because the parser never learns the class members.

### The Rule
Never treat `godot --check-only --script x.gd` as evidence that a GDScript file using GDExtension classes is valid; verify calls against the C++ bindings or run the suite.
```powershell
# lexical only — expect and ignore the uid/native-class noise
run_headless_test.ps1 -Target project/headless_tests/test_formats.gd
# binding check for anything the parser cannot see
git grep -n 'D_METHOD("enqueue_request"' -- src/
# behaviour: real run with the project path, not check-only
godot_v4_7_2-stable_win64_console.exe --path project --rendering-driver d3d12 `
    --script res://headless_tests/test_dspkg_alignment.gd
```
The concrete case: `ctx.enqueue_request(req, true)` type-checks only because the binding declares `DEFVAL(false)` (`ds_context.cpp:1717`); the parse check would accept the call either way. See Q09 for the D3D12 run mode.

---

## 54. One `await process_frame` May Not Advance `get_process_frames()`

### The Engine Reality
`SceneTree::process()` emits the `process_frame` signal, and the engine's iteration counter (what `Engine.get_process_frames()` returns) is incremented afterwards in `Main::iteration()`. A coroutine resumed by that signal therefore reads the counter *before* the current iteration is counted.

### The Trap / Symptom
In a `SceneTree`-derived test script, `_initialize()` runs before the main loop iterates, so the first resume lands with the counter still at zero:
```
measured: before=0, after one await=0, after two awaits=1
```
An assertion written the obvious way becomes a coin flip — `frame_after > frame_before` fails on the first yield even though a frame was processed and the UI did render. This surfaced as an unreliable "Frame advanced during yield (UI rendered smoothly)" check in the prewarm suite.

### The Rule
In a SceneTree script's `_initialize()`, await `process_frame` twice before asserting `Engine.get_process_frames()` increased.
```gdscript
var frame_before := Engine.get_process_frames()
await process_frame
await process_frame   # first boundary: counter only advances after the second resume
var frame_after := Engine.get_process_frames()
_check(frame_after > frame_before, "Frame advanced during yield (UI rendered smoothly)")
```
Single-await loops that run after the first boundary are fine — they already cross one iteration. `test_prewarm_and_threading.gd` Phase 3.

---

## 55. `has_feature("editor")` Is True for Every CLI Run of an Editor Binary

### The Engine Reality
`OS.has_feature("editor")` reports the *build* of the running binary, not how it was started. Any invocation of the editor executable — including `godot --headless --script res://...`, `--check-only`, and CI runs on a workstation — returns `true`. Only an export template returns `false`.

### The Trap / Symptom
A bypass written for the editor-authoring case silently applies to the entire test suite:
```cpp
if (!force_resolution && ((engine && engine->is_editor_hint()) || (os && os->has_feature("editor")))) {
    return String();   // loader skips res://textures.dspkg
}
```
Because the archive is skipped, the failure appears downstream and looks unrelated to the flag: `test_async_streaming`'s `.dspkg` phase reported `progress (0, 3)` and "batching: 3 textures in 0 submit(s)", and `test_integration` failed loading `res://packaged_test_texture.png` with no error near the cause. Nothing logs where the empty path came from, so the suite looks broken rather than bypassed. `DSPreloader::resolve_archive_path()` has the same check, so both the loader and the prewarm path are affected.

### The Rule
Never gate a shipping-path bypass on `OS.has_feature("editor")` without an explicit opt-in override, because every command-line run of an editor binary reports the editor feature.
```gdscript
const FORCE_ARCHIVE_SETTING := "dsgd_extension/force_archive_resolution"

func _force_archive_resolution() -> void:
	_force_archive_present = ProjectSettings.has_setting(FORCE_ARCHIVE_SETTING)
	_force_archive_prev = ProjectSettings.get_setting(FORCE_ARCHIVE_SETTING) if _force_archive_present else null
	ProjectSettings.set_setting(FORCE_ARCHIVE_SETTING, true)

func _restore_archive_resolution() -> void:
	if _force_archive_present:
		ProjectSettings.set_setting(FORCE_ARCHIVE_SETTING, _force_archive_prev)
	else:
		ProjectSettings.clear(FORCE_ARCHIVE_SETTING)   # unregistered key: clear, do not write false (Q49)
```
The override is read per call (`ds_resource_format_loader.cpp:153`, `ds_preloader.cpp:69`), so it takes effect immediately; C++ precedent in `tests/gpu_prewarm_tests.cpp`, and the four archive suites now do the same. The rule for the project side is documented in `.agents/rules/gdextest.md`.

## 56. `--script` Runs Only Load Extensions Listed in `.godot/extension_list.cfg`

### The Engine Reality
`GDExtensionManager` loads the `.gdextension` paths named in `res://.godot/extension_list.cfg`. That file is written by the editor's filesystem scan, not by a `--script` run, which starts a `MainLoop` without rescanning `res://`. A `.gdextension` copied into a project after the last scan is present on disk and invisible to `ClassDB`.

### The Trap / Symptom
Copying `addons/directstorage_accelerator/` into a scratch project and running `--headless --script make_fixtures.gd` produced:

```
[fixture] NO_DSTEX
ERROR: Cannot get class 'DSTex'.
```

`.godot/extension_list.cfg` existed but listed nothing. One `--headless --import --quit` wrote the addon path; the unchanged script then created both `.dstex` files.

### The Rule
Always run one `--headless --import --quit` after adding or copying a GDExtension before any `--script` probe, because `--script` runs only load extensions listed in `.godot/extension_list.cfg`.

In practice:

```
godot_console --headless --path <project> --import --quit
```

Then assert `.godot/extension_list.cfg` contains the `.gdextension`. The probe runner does this before every export (`run_probe.ps1`, import step). Related: Q53, Q55.

## 57. An Encrypted PCK Export With No Key Writes a Truncated Pack and Exits 0

Status: unverified on 4.8 (source path unchanged; CLI exit code and artifact size not re-tested).

### The Engine Reality
`EditorExportPlatform` builds the pack wherever the preset's key is needed; with `encrypt_pck=true` and no key configured it writes a header-only pack and reports success. `EditorExportPlugin` exposes no abort, cancel or fail method and `_export_begin` returns void, so a plugin can refuse to inject bytes but cannot make the export fail.

### The Trap / Symptom
Measured on 4.7.2: missing key in `.godot/export_credentials.cfg`, `encrypt_pck=true` → pack of 112 bytes, exit status 0, no error. A release pipeline that trusts the exit code ships an empty pack.

### The Rule
Never treat an export command's exit status as evidence that an encrypted pack is usable; assert the artifact's size and expected entries afterwards.

Concretely: size floor, expected entries present, key entry encrypted. The plugin's gate only prevents deployment (`ds_export_plugin.gd:346`), so the release workflow must own the failure. Related: Q58.

## 58. A Failed Encrypted-PCK Read Returns `true` and Garbage Bytes

Status: unverified on 4.8 (error path unchanged; returned bytes not re-tested).

### The Engine Reality
`FileAccessPack` opens the entry and `FileAccessEncrypted` decrypts and verifies an MD5 of the plaintext. With the wrong key it logs and returns an error, but `FileAccess.get_file_as_bytes()` still hands back the buffer it read: correct length, undecrypted content. `FileAccess.file_exists()` consults the pack directory, which is plaintext when `encrypt_directory=false`, so it also says true.

### The Trap / Symptom
Mounting an encrypted pack in a binary without the key (probe stage S4b):

```
[readback] key_exists=true
[readback] key_size=32
ERROR: The MD5 sum of the decrypted file does not match the expected value.
ERROR: Can't open encrypted pack-referenced file "res://.dspkg/toc.key" ... "File corrupt".
```

The 32 bytes were unrelated data, not the key. A size check installs garbage and the next open reports `ERR_UNAUTHORIZED`.

### The Rule
Never validate a PCK-encrypted file by `file_exists()` or byte length; compare the bytes or treat the stderr `File corrupt` line as the only failure signal.

For the key file: compare the candidate against the archive `key_id` (or a known key) and discard on mismatch. Related: Q57.

## 59. The Console Executable Is a Shim; Pipe Redirection Makes It Hang

### The Engine Reality
`Godot_v4.7.2-stable_win64_console.exe` is ~198 KB against the 180 MB engine binary: it launches the real executable with a console attached. Spawned through `System.Diagnostics.ProcessStartInfo` with `RedirectStandardOutput = $true`, the process never exits, even for `--version`.

### The Trap / Symptom
`WaitForExit(20000)` returned false three times for `--version`; the same binary through `Start-Process -RedirectStandardOutput <file>` exits immediately and writes `4.7.2.stable.official.ed1daf0bf`. Cost: two dead-end debugging rounds during the probe build.

### The Rule
Always launch the Godot `*console*.exe` with file-based redirection, never `ProcessStartInfo` pipe redirection, or the shim will not exit.

In practice:

```
Start-Process -FilePath <console.exe> -ArgumentList <args> `
  -RedirectStandardOutput <out> -RedirectStandardError <err> -NoNewWindow -PassThru
```

Implemented in `run_probe.ps1` `Invoke-GodotProcess`. Applies to any script that shells out to Godot.

## 60. `_export_file` Is Not an Inventory When Another Plugin Calls `skip()`

### The Engine Reality
Godot calls every registered `EditorExportPlugin._export_file()` for a file, and `skip()` marks it as handled. In this project the addon calls `skip()` on packaged textures (`ds_export_plugin.gd:333`); a sibling plugin's callback then did not receive those paths, although the files were bundled.

### The Trap / Symptom
The addon wrote both `.dstex` into `textures.dspkg` and logged `Skipped texture payload from PCK` for each, while a second export plugin recorded zero `.dstex` paths in `_export_file`. Asserting the archive from that log produced eleven false failures; the archive was correct the whole time.

### The Rule
Never assert exported contents from an export plugin's `_export_file` log when another plugin may call `skip()`; read the artifact or the archive instead.

So: open `textures.dspkg` with `DSPkg.get_entries()` or scan the pack. Keep `_export_file` logging for platform-level file sets (scenes/resources), never for the archive. Related: Q50.

## 61. Export Selection Is `export_files`; `customized_files` Is Dedicated-Server Only

### The Engine Reality
`EditorExportPlatform::export_project_files()` has one branch per mode (`editor_export_platform.cpp:1324-1334`): all-resources scans everything; exclude erases `get_files_to_export()` from that set (`:1327-1332`); selected scenes/resources resolve the dependencies of `get_files_to_export()`; only `EXPORT_CUSTOMIZED` reads `customized_files` (`:1333`). `save_config()` writes `export_files` for the non-customized modes and `customized_files` for the customized one (`editor_export.cpp:78-86`).

### The Trap / Symptom
Writing `customized_files={"res://assets/unused.dstex": "remove"}` under `export_filter="exclude"` excluded nothing; all four fixture files were exported. The same list under `customized` (with `dedicated_server=true`) did exclude the file. Also, entries in `export_files` whose file no longer exists are dropped at load (`editor_export.cpp:370`), so renaming a scene silently changes the export set.

### The Rule
Always write export selection to `export_files` for selected-scenes, selected-resources and exclude modes; `customized_files` only drives dedicated-server mode.

- selected scenes / resources / exclude → `export_files=PackedStringArray("res://...")`
- "Export as dedicated server" → `export_filter="customized"`, `dedicated_server=true`, `customized_files={"res://x": "remove"}`

Measure the resulting set from the artifact, not from preset intent. Related: Q57, Q60.

## 62. Changing `SCRIPT_AES256_ENCRYPTION_KEY` Does Not Rebuild the Generated Key Under Ninja

### The Engine Reality
Godot generates `core/script_encryption_key.gen.cpp` in `core/SCsub`:

```
gen_encrypt = env.CommandNoCache(
    "script_encryption_key.gen.cpp",
    env.Value(os.environ.get("SCRIPT_AES256_ENCRYPTION_KEY")),
    env.Run(core_builders.encryption_key_builder),
)
```

`encryption_key_builder` starts with `src = source[0].read() or "0" * 64`, so an unset or empty key becomes 64 ASCII zeros, i.e. 32 zero key bytes. Under `ninja=yes`, SCons translates the `env.Value` source into a Ninja target that depends on `.ninja/scons_daemon_dirty`; Ninja only compares file mtimes, so changing the environment variable alone does not invalidate the existing `.cpp`.

### The Trap / Symptom
The keyed run prints `*** IMPORTANT: Compiling Godot with custom SCRIPT_AES256_ENCRYPTION_KEY`, but the binary is still the previous keyless build. In this project a 4.7.2 template that was supposed to carry `fc13d94a…` accepted a zero-key PCK and returned 32 garbage bytes for the real key; with `encrypt_directory=true` it failed with `Can't open encrypted pack directory`. After deleting the generated file and rebuilding, the 32 key bytes were present at offset 51,106,768 and the positive read passed 20/20.

### The Rule
When rebuilding a Godot template with a different `SCRIPT_AES256_ENCRYPTION_KEY`, delete `core/script_encryption_key.gen.cpp` and the template binary, or build without `ninja=yes`; Ninja tracks only timestamps and will reuse the old keyless generated file.

```
rm core/script_encryption_key.gen.cpp
rm bin/godot.windows.template_release.x86_64*
# rerun the full scons command with SCRIPT_AES256_ENCRYPTION_KEY set
```

Verify the result from the binary (search the 32 key bytes) or with a zero-key-vs-real-key export; do not trust the banner. Related: Q57, Q58.

## 63. `SceneTree.quit()` in an Autoload Defers and Can Be Overridden

### The Engine Reality
`SceneTree.quit(exit_code)` quits "at the end of the current iteration". Autoloads are added to `root` in project order; `_enter_tree` runs as each is added, then their `_ready` runs before the main scene. A `quit()` from an early autoload marks the tree for exit but does not abort the rest of that iteration.

### The Trap / Symptom
With three autoloads, the first calling `quit(1)` in `_enter_tree`, the observed order was `A_ENTER, A_QUIT, B_ENTER, C_ENTER, A_READY, B_READY, C_READY, MAIN_READY`, and the process exited 0 because the main scene's `quit(0)` came later. A validator that relies on the exit code sees success.

### The Rule
Never use `SceneTree.quit(n)` in an autoload as a stop condition or as the final exit code; it quits at the end of the current iteration, later autoloads and the main scene still run, and a later `quit(0)` overrides `n`.

Use a static `is_validating` flag checked by the addon's own entry points, and a sentinel line/file as the verdict. Set the exit code as late as possible. Related: Q09, Q29, Q54.

## 64. `OS.alert()` Blocks a Headless Run

### The Engine Reality
The 4.7 docs: `OS.alert()` "Displays a modal dialog box using the host platform's implementation. The engine execution is blocked until the dialog is closed."

### The Trap / Symptom
A headless exported player with a missing archive reached `ALERT_BEGIN` and then produced nothing; the 10 s test timeout had to kill it. The failure path looked like a hang, not an error.

### The Rule
Never call `OS.alert()` on a path reachable from a headless test or validator; it blocks until the dialog is dismissed.

Return before the alert when `DisplayServer.get_name() == "headless"` or when a validate flag is set; print the failure and the sentinel instead. Related: Q09.

## 65. `OS.get_cmdline_args()` Is Empty in an Exported Player

Status: source-verified on 4.8; exported-player behavior unverified.

### The Engine Reality
In the measured 4.7.2 release player, `OS.get_cmdline_args()` returned an empty array while `OS.get_cmdline_user_args()` correctly returned everything after `--`.

### The Trap / Symptom
`--headless -- --dspkg-validate=protected` produced `USER_ARGS=--dspkg-validate=protected` and `CMDLINE_ARGS=` empty. A parser that read `get_cmdline_args()` silently saw no flags and the game booted normally instead of validating.

### The Rule
Read user flags from `OS.get_cmdline_user_args()` after `--`; never rely on `OS.get_cmdline_args()` in an exported player.

Parse `get_cmdline_user_args()` for user flags and keep engine arguments separate. Related: Q63, Q64.

## 66. A Main-Scene Load Failure Exits Before Autoload `_ready`

### The Engine Reality
`Main::start()` loads the main scene at `main/main.cpp:4767`; when that load fails, startup returns before the first main-loop iteration, so an autoload's `_ready()` never runs. The failure is reported by the resource layer, not by the game.

### The Trap / Symptom
A player whose main scene loads an archived `.dstex`, booted with `textures.dspkg` removed, printed:

```
ERROR: Failed loading resource: res://assets/used.dstex.
ERROR: Failed loading scene: res://dependent.tscn.
   at: Main::start (main\main.cpp:4767)
```

and produced zero `DSPKG_BOOT` lines plus no `[DirectStorage] Autoload initialized` line — the entire startup diagnostic gate was silent. Reproduced windowed and headless; exit 1. A main scene that does not touch archived payloads prints the sentinel normally.

### The Rule
Never diagnose a missing startup resource only from an autoload `_ready()`; if the main scene fails to load, Godot exits before autoloads report.

Either keep the boot scene free of archived payloads and load them after startup, or emit the verdict from a resource loader / SceneTree hook. Verify any startup diagnostic by booting with the archive removed. Related: Q63, Q55, Q34.

## 67. `encrypt_pck=true` Encrypts Nothing Without an Include Filter

### The Engine Reality
`encrypt_pck` only enables the per-file decision. `EditorExportPlatform::_encrypt_and_store_data()` (`editor_export_platform.cpp:377-391`) encrypts a file only when its path matches an entry in `encryption_include_filters` and matches no entry in `encryption_exclude_filters`. Filters are comma-separated globs tested with `String::matchn` against both the `res://` path and the path without the prefix. Files added with `add_file()` go through the same filters (`:1429`).

### The Trap / Symptom
A preset with PCK encryption enabled and an empty include filter writes a perfectly valid pack in which every file is plaintext — including an injected key file. An exclude filter also beats a `*` include. Measured by byte scan on 4.7.2, not inferred from source.

### The Rule
Always set `encryption_include_filters`; `encrypt_pck` only enables the per-file decision.

Keep the protected path out of the exclude filter and verify the produced pack rather than trusting the checkbox. Related: Q57, Q58, Q21.

## 68. `add_file()` from `_export_end` Is Too Late

### The Engine Reality
Extra files registered by export plugins are written inside `save_pack()` (`editor_export_platform.cpp:1475` and `:1759`). `_export_end` runs from `~ExportNotifier` (`:820-831`), i.e. when the export function's notifier is destroyed, after the pack is sealed.

### The Trap / Symptom
Calling `add_file()` from `_export_end` compiles, runs, logs nothing, and the file never appears in the pack. This looks like a filter problem and wastes time chasing the include/exclude configuration.

### The Rule
Add extra files from `_export_begin`, never from `_export_end`; the pack has already flushed its extras.

Use `add_file(path, bytes, false)`; `remap` is ignored outside `_export_file` and the file is not imported. Treat `_export_end` as reporting-only. Related: Q60, Q61.

## 69. `--main-pack` Still Honors a Project Working Directory

Status: source-verified on 4.8; CWD shadowing unverified.

### The Engine Reality
Mounting a pack with `--main-pack` does not replace an already-resolved project. When the process working directory is itself a Godot project, `res://` still resolves against that project, so the pack's contents are shadowed for path lookups.

### The Trap / Symptom
A pack probe run from the repository root (which contains `project.godot` at a parent path or in the CWD) reported the local project's settings and files, not the mounted pack's. The same probe run from a neutral temp directory read the pack correctly. Measured in the export-contract gate.

### The Rule
Run `--main-pack` probes from a neutral directory; a project CWD overrides the pack for `res://`.

Assert a marker that only the pack contains. Related: Q56, Q65.

## 70. A Plugin `Window` Has No `panel` Theme Item

### The Engine Reality
`Window` binds exactly two styleboxes from its theme: `embedded_border` and `embedded_unfocused_border` (`scene/main/window.cpp:3688`). There is no `panel` item for the window body. The editor themes only define `panel` for `AcceptDialog` and `PopupPanel` (`editor/themes/theme_classic.cpp:1040`, `editor/themes/theme_modern.cpp:1026`). `AcceptDialog` gets a body by creating an internal `Panel` and overriding `panel` with its own `theme_cache.panel_style` (`scene/gui/dialogs.cpp:98`).

So a bare `Window` in an editor plugin has no editor-themed item to fall back on for its background, while every `Control` inside it does have one. The result is a dialog that is half editor-themed.

### The Trap / Symptom
The pack scan dialog showed editor-styled buttons and labels on a default-grey body, in both dark and light editor themes. Assigning the theme looked correct and verifiably round-tripped:

```text
[DSPkg] pack scan dialog theme: hint=true theme_null=false roundtrip=true panel=true scale=1.00
```

Three fix rounds were spent on wiring before the theme definition was read: explicit `theme` on the `Window`, `theme` on the root `VBoxContainer`, `EditorFileDialog` (refuses to instantiate outside the editor), `wrap_controls` (does not resize an unshown window), and parenting to `EditorInterface.get_base_control()` instead of `EditorInterface.popup_dialog_centered()` (the helper parents to `EditorNode`, a plain `Node`, and theme chains break at non-`Control`/non-`Window` nodes — `scene/theme/theme_owner.cpp:135`).

None of those addressed the missing item.

### The Rule
Always place a full-rect `Panel` behind a plugin `Window`'s content and override its `panel` with `AcceptDialog/panel`; assigning `theme` to the window cannot style its body.

Keep the layout margins from that same stylebox so content sits where the editor's dialogs put it. Our implementation: `project/addons/directstorage_accelerator/tools/dspkg_pack_scan_dialog.gd` `_apply_editor_theme()`.

```gdscript
var dialog_style: StyleBox = EditorInterface.get_editor_theme().get_stylebox("panel", "AcceptDialog")
if dialog_style != null:
    _background.add_theme_stylebox_override("panel", dialog_style)
    _layout.offset_left = dialog_style.get_margin(SIDE_LEFT)
    # ... all four sides
```

The `Panel` must be a full-rect child placed before the content so it stays behind it. Related: Q66 for editor-run lifecycle ordering.

## 71. An Imported Source Is Never Packed

### The Engine Reality
A file with an `.import` companion is not shipped as itself. The exporter walks the project, and any path that has a valid import is replaced by its imported artifact plus a `.remap` entry, so `res://x.glb` resolves to `.godot/imported/x.glb-<hash>.scn` inside the pack. `include_filter` does add matching files from disk (`editor_export_platform.cpp:1370` → `_edit_filter_list` → `_edit_files_with_filter`), but the substitution happens afterwards, so the filter loses. There is no "keep the source" option on the scene importer.

### The Trap / Symptom
The 3D benchmark failed in every exported build with:

```text
[DS 3D Benchmark] ERROR: Model file not found: res://test_assets/steampunk_underwater_explorer.glb
```

Measured on a plaintext export mounted in a neutral project:

```text
RES res://test_assets/steampunk_underwater_explorer.glb  file=false  loader_exists=true  load=true
```

`include_filter="README.txt,*.glb"` had been in the preset the whole time and never shipped the file. The size arithmetic proves it independently: an 80 MB pack cannot contain a 50 MB source plus everything else.

The first probe missed this because it ran with `--path project`, so `res://` fell through to the live project and reported `file=true` — see Q69.

### The Rule
Never rely on `include_filter` to ship an imported source (`.glb`, `.png`); Godot substitutes the imported artifact plus a `.remap`, so raw bytes need a non-imported extension or `add_file()`.

For a reader that needs raw bytes, give the asset a non-imported name and match that in the include filter:

```text
res://test_assets/raw/steampunk_underwater_explorer.glb.bin   # not imported
include_filter="README.txt,*.bin"
```

Or inject the file with `add_file()` from `_export_begin` (Q68). Note that `include_filter="*.glb"` is a silent no-op — worth deleting from presets because it reads like it works.

## 72. `add_autoload_singleton()` Marks the Editor Unsaved

### The Engine Reality
`EditorPlugin::add_autoload_singleton()`/`remove_autoload_singleton()` do not write a project setting directly; they hand off to `EditorAutoloadSettings::autoload_add()`/`autoload_remove()` (`editor/settings/editor_autoload_settings.cpp:762`, `:806` in 4.7.2), and both wrap the change in an `EditorUndoRedoManager` action:

```cpp
EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
undo_redo->create_action(TTR("Remove Autoload"));   // no history id -> GLOBAL_HISTORY
...
undo_redo->commit_action();
```

`EditorNode::_update_unsaved_cache()` ORs `is_history_unsaved(GLOBAL_HISTORY)` into the title star (`editor_node.cpp:386-388`), the quit flow gates "Save modified resources before closing?" on the same flag (`:3779`), and committing sets `saved_version = UNSAVED_VERSION` (`editor_undo_redo_manager.cpp:390-394`), which `is_history_unsaved()` treats as permanently dirty. Only a save path calls `set_history_as_saved(GLOBAL_HISTORY)` (`editor_node.cpp:2426`), and that method is not exposed to GDScript, so a plugin cannot clear it.

### The Trap / Symptom
Disabling an addon that manages its own autoload left the editor showing a modified project, with no scene touched:

```text
(*) test_3d_steampunk_benchmark.tscn - DirectStorage Accelerator Demo - Godot Engine
```

Quitting then asked to save modified resources, and undo did nothing because the action lives in the global history rather than the scene's. The mark is easy to misread as "the scene has unsaved edits", which sends you looking at whatever was edited last — and because `project.godot` may not be written yet, the autoload state on disk can disagree with the editor while the star is showing.

### The Rule
Never call `add_autoload_singleton()`/`remove_autoload_singleton()` from a plugin's enable/disable path; write the `autoload/<name>` entry with `ProjectSettings.set_setting()`/`clear()` + `save()` instead.

```gdscript
func _sync_autoload(p_name: String, p_path: String) -> void:
    var key := "autoload/" + p_name
    if p_path.is_empty():
        if not ProjectSettings.has_setting(key):
            return
        ProjectSettings.clear(key)
    elif ProjectSettings.has_setting(key):
        return                      # already registered; keep its *uid:// form
    else:
        ProjectSettings.set_setting(key, "*" + p_path)
        ProjectSettings.set_as_basic(key, true)
    ProjectSettings.save()
```

Our implementation: `project/addons/directstorage_accelerator/scripts/ds_plugin.gd` `_sync_autoload()`, called from `_enter_tree()` (legacy purge + register) and from `_disable_plugin()` (unregister). Never from `_exit_tree()`: that runs on a normal editor shutdown too, and unregistering there deletes the `autoload/<name>` entry from `project.godot` whenever the editor closes, so the next standalone or exported run has no autoload node at all. `_disable_plugin()` is the only callback the engine fires exclusively for a user-initiated disable (`EditorNode::set_addon_plugin_enabled()` calls `disable_plugin()` before `remove_child()` only when `p_config_changed` is true; `EditorNode::unload_editor_addons()` on quit passes `false`). Edits made through the Project Settings -> Autoload UI still take the undoable path; only the plugin's own enable/disable writes bypass it, which is the intent.

Two accepted costs: the Project Settings -> Autoload list does not refresh until it is reopened, and the live autoload node stays in the editor tree until restart. Also note that editor plugin scripts are not hot-reloaded from disk (there is no reload hook in `editor_node.cpp`), so restart the editor before judging a change to plugin startup code — otherwise you are testing the old script.

## 73. A Runtime-Assigned Editor Theme Is Serialized Into the Scene

### The Engine Reality
Saving a scene runs `PackedScene::pack()`, which walks every node property and stores any `Resource` reference that differs from the class default. The editor theme is built at runtime by `EditorThemeManager` and has no `resource_path`, so it cannot become an `[ext_resource]`; it is inlined as a `[sub_resource]` together with its whole dependency graph. `Node::NOTIFICATION_EDITOR_PRE_SAVE` (9001) and `NOTIFICATION_EDITOR_POST_SAVE` (9002) fire immediately before and after that write, in the editor only.

### The Trap / Symptom
A dialog scene that was ~100 lines on disk became 6,826,613 bytes / 22,550 lines, with Godot warning that the text scene is large:

| sub-resource | count | bytes |
| --- | --- | --- |
| `FontFile` (embedded TTFs: Noto/Vazirmatn/Inter/JetBrains Mono) | 29 | 4,158,429 |
| `Image` (256x256 `LumAlpha8` MSDF atlases) | 10 | 1,749,190 |
| `DPITexture` (inline SVG icon sources) | 1,045 | 680,751 |
| `EditorTheme` (320 colors / 428 styles / 1,200 icons) | 1 | 149,312 |

The fingerprints pointed at the script rather than an import: `theme = SubResource("EditorTheme_...")` sat on exactly the three nodes `_apply_editor_theme()` assigns it to, `theme_override_styles/panel` was the `AcceptDialog` panel StyleBox, and the four layout offsets equaled that StyleBox's margins. The editor was faithfully recording the live tree, so the file looked corrupt while the saved text had never contained those resources.

### The Rule
Never leave `EditorInterface.get_editor_theme()` (or a StyleBox taken from it) assigned to a node property in a scene the editor can save; clear it in `NOTIFICATION_EDITOR_PRE_SAVE` (9001) and restore it in `NOTIFICATION_EDITOR_POST_SAVE` (9002).

```gdscript
func _notification(what: int) -> void:
    if not Engine.is_editor_hint() or not is_node_ready():
        return
    if what == NOTIFICATION_EDITOR_PRE_SAVE:
        theme = null
        _layout.theme = null
        _file_dialog.theme = null
        _background.remove_theme_stylebox_override("panel")
    elif what == NOTIFICATION_EDITOR_POST_SAVE:
        _apply_editor_theme_look()      # theme half only, never the UI-scale resize
```

Deleting the baked block without the guard does not stick: opening the scene re-runs `_ready()`, so the next save re-adds ~6.4 MB. Saving the scene as `.scn` only hides the diff. Related: Q70 (the window panel that needs the theme in the first place), Q72.

The same leak applies to any state a `@tool` script computes at load time — `content_scale_factor`/`size`/`min_size` multiplied by `EditorInterface.get_editor_scale()` are node properties too, so saving from a non-1.0 editor scale bakes the multiplied values and they compound on the next open.

## 74. `slices.size() < 7` Is a Filesystem-Cache Parse, Not a Scene Fault

### The Engine Reality
`EditorFileSystem::_scan_filesystem()` (`editor/file_system/editor_file_system.cpp:409` in 4.7.2) first loads the on-disk scan cache at `:425-488`. Line 1 is the import-settings hash, `::<dir>::<uid>` lines are directory headers, and every other line is one file:

```text
name::type::uid::mtime::import_mtime::import_valid::group::<name<>extends<>icon<>abstract<>tool<>import_md5<>dest_paths>::deps
```

Field 7 must split into 7 `<>` slices; `:476` is `ERR_CONTINUE(slices.size() < 7)`, so a malformed record is skipped and its file rescanned. `_save_filesystem_cache()` always writes 7, and the format is identical from 4.5 through 4.7.3, so a version difference is not a plausible cause — a truncated or interleaved write is.

### The Trap / Symptom
Right after an unrelated edit, the editor printed one of these per bad record at startup:

```text
ERROR: (233) editor/file_system/editor_file_system.cpp:476 - Condition "slices.size() < 7" is true. Continuing.
```

The obvious reading — "the scene I just changed corrupted the project" — is wrong, and timestamps settled it here: the scene was written at 20:03:54, the editor started at 20:07:35 and rewrote a clean cache 5 s later, while the malformed cache had been written by the previous session before 19:53. Scene size or content never enters that file; a record holds only name, type, uid, timestamps, import flags and dependency paths, so a 6.5 MB -> 3.4 KB scene rewrite cannot move the needle.

### The Rule
Never debug scene or resource content for `editor_file_system.cpp:476 Condition "slices.size() < 7"`; it is a malformed record in `.godot/editor/filesystem_cache10`, so rescan or delete the cache instead.

`ERR_CONTINUE` makes the damage cosmetic: one error per bad record, only on a full scan, and the scan that follows rewrites the file. Confirm by parsing the current cache (233 records, 0 malformed in our case), or delete `.godot/editor/filesystem_cache10` to force a clean rebuild. Related: Q56 (another stale editor-cache trap), Q47.

## 75. Slow Quit Is Scene Teardown Under Memory Pressure, Not Eviction

### The Engine Reality
`SceneTree::_flush_delete_queue()` destroys every node queued for deletion in one frame, so a level swap pays `Object` destruction plus the RenderingServer release of everything those objects owned, on the main thread, in the same frame before the draw. Measured on the demo side (Godot 4.7.2, D3D12, GTX 1050 Ti sharing the desktop with the editor), that single flush is where the exit time goes - not the texture cache, not eviction, and not the editor plugin's autoload bookkeeping.

### The Trap / Symptom
The same ~976 MiB level produced wildly different exit times with an unchanged byte count:

| condition | tree flush |
| :--- | :--- |
| RAM headroom | 16.7-17.6 ms |
| commit charge >= RAM, pagefile on an almost-full drive | 6.9 s and 13.4 s (two separate runs) |

The draw that follows stayed in the tens of milliseconds in every run, so the whole variance sits in the flush. For scale, the addon's eviction path on the same machine released 118 textures via `DSTextureCache.clear_unused()` in 859 us on the main thread plus one ~24 ms render-thread drain frame. Because it also releases level textures, it took the blame for the multi-second quit for a while - three orders of magnitude apart, and the byte count never changed.

### The Rule
Never diagnose a slow quit from the texture cache, eviction count, or plugin state; measure the tree flush separately from the draw and compare the freed byte count between runs.

Split the exit frame with `RenderingServer.frame_pre_draw` (or log around the flush) and correlate with `RENDER_VIDEO_MEM_USED` / `OS.get_static_memory_usage()` deltas. Identical bytes with wildly different wall time is the environment: check commit charge and where the pagefile lives before touching code. To amortize a genuinely large teardown, detach the level immediately and free a bounded number of nodes per frame instead of `remove_child()` + `queue_free()` on the whole subtree in one frame.

The addon deliberately does not observe scene teardown and emits no warnings about it (documented in the addon README under "Async Prewarm: Who Owns What"), so a game that wants the cost spread must drive that itself. Related: Q43 (eviction semantics), Q63 (exit ordering with an autoload `quit()`).

## 76. Cold `--import --quit` With a GDExtension Exits 0xC0000005

Status: unverified on 4.8 (4.7.2 symptom; teardown ordering not re-tested).

### The Engine Reality
On a cold first import the editor queues extension documentation generation as a deferred main-thread call (`editor/doc/editor_help.cpp:3041`, `callable_mp_static(&EditorHelp::_gen_extensions_docs).call_deferred()`, commented "Extensions' docs are not cached"). Teardown then frees the data that call depends on: `EditorNode::~EditorNode()` calls `EditorHelp::cleanup_doc()` (`editor/editor_node.cpp:9640`), which does `memdelete(doc); doc = nullptr;` (`editor_help.cpp:3365-3369`). `SceneTree::finalize()` deletes the root (`scene/main/scene_tree.cpp:863`), and the message queue is flushed during `Main::cleanup()`'s `delete_main_loop()` (`main/main.cpp:5259`), so the still-queued callable runs against a null `doc`.

Symbolized stack (custom build of the same commit `ed1daf0bf`, `debug_symbols=yes dev_build=yes lto=none`; the shipped binary reproduces the same fault at its own `+0x53fd042`):

```text
read on 0x8   godot.windows.editor.dev.x86_64.exe + 0x230d133
[0] core/templates/hash_map.h:561        HashMap::operator[] on a null 'this'
[1] editor/doc/doc_tools.cpp:452         class_list[name] = DocData::ClassDoc();
[2] editor/doc/editor_help.cpp:3084      _gen_extensions_docs(): doc->generate(...)
[3] core/variant/binder_common.h:530
[5] core/object/callable_mp.h:245
[6] core/variant/callable.cpp:58         Callable::callp
[8] core/object/message_queue.cpp:266    MessageQueue::flush -> _call_function
[9] main/main.cpp:5259                   Main::cleanup -> delete_main_loop()
```

### The Trap / Symptom
`godot --headless --path <fresh project, no .godot> --import --quit` writes `.godot/`, prints `[ DONE ] loading_editor_layout`, and then exits `-1073741819` (`0xC0000005`) with no engine backtrace. It is an engine defect, not ours: the extension DLL is already unloaded by `GDExtensionManager::shutdown()` (`main.cpp:5234`) before the flush, and renaming the `.gdextension` file away makes the same project exit 0.

Three properties make it look like our regression and waste a day if you do not know them:

- **Any GDExtension triggers it.** With an empty extension class list `DocTools::generate()` never touches `class_list`, so the null `doc` is harmless; the first extension class makes the loop body run. Reproduced 2/2 with this addon, 2/2 with an unrelated `gdextest` library, and 0/2 with no addon or without the `.gdextension` file.
- **Cold first import only.** Re-running the identical command on the same project (now with `.godot/`) exits 0, because no doc-generation callable is pending. Normal interactive editor use is unaffected - the queue is flushed every frame while `doc` is still alive.
- **The engine stays silent.** On Windows the crash handler is a `__try/__except` around `main` (`platform/windows/godot_windows.cpp:145`), and the fault happens inside `Main::cleanup`, so no `CrashHandlerException` / `Dumping the backtrace` output is produced on the shipped binary or on a `dev_build=yes` build with a PDB.

Measured cost: every CI job that imports a fresh checkout of a project containing a GDExtension reports failure on a successful import (exit code only; no artifacts are wrong).

### The Rule
Gate on your own sentinel (`DSPKG_BOOT`, the scan output, or an `[ DONE ]` line), never on `$LASTEXITCODE`, and pre-seed `.godot/extension_list.cfg` or run gates against a warm fixture - which is what the export-contract harness already does, and why it never hit this.

Upstream fix options, cheapest first: return early when `doc == nullptr` in `_gen_extensions_docs()` / `generate_doc()`; cancel the queued documentation callables in `EditorHelp::cleanup_doc()`; or do not defer doc work while the editor is quitting.

To reproduce, build a fresh project with no `.godot/`, add any `addons/<name>/<name>.gdextension` plus the library it names (nothing needs to be enabled, autoloaded or referenced by a scene), then run `godot --headless --path <project> --import --quit`: the first run exits `0xC0000005`, a second identical run exits `0`, and renaming the `.gdextension` away makes the first run exit `0`. The symbolized stack above comes from a custom `debug_symbols=yes dev_build=yes lto=none` build of the same commit with the debugger attached after the import starts - attaching from process start perturbs the teardown timing and can hide the fault. Related: Q59 (CLI harness traps), Q56 (`--script` only loads extensions from `.godot/extension_list.cfg`).

## 77. `_process(delta)` Is Not the Frame Duration; Long Frames Are Cut

### The Engine Reality
The delta handed to `Node._process()` is not the real frame duration. `Main::iteration()` builds it from `MainTimerSync::advance()` (`main/main.cpp:4938`), and the decisive cut is `main/main.cpp:4955-4959`: when `fixed_fps == -1` and a frame needed more physics steps than `physics/common/max_physics_steps_per_frame` (default 8, `main/main.cpp:2253`), it subtracts `(physics_steps - max_physics_steps) * physics_step` from the step - a 5 s frame reaches `_process()` as ~0.15 s. That time is discarded, not deferred: `time_deficit` (`main_timer_sync.cpp:441`, `:498`) is computed from the pre-subtraction value, so nothing repays it on later frames. The three `advance_checked()` clamps do not bind in that case: `:455` runs only when `get_average_physics_steps()` reports more than 3 consistent frames (after a long frame `advance_core` has already rewritten `typical_physics_steps` to the observed ~299 steps, which makes it bail at `i == 1`), `:461` is a `+/- physics_jitter_fix * physics_step` band (default 0.5 -> +/- 8.3 ms, `main/main.cpp:2254`) around the raw value, and `:464`'s upper bound is the raw value itself. The observable ceiling is therefore about `(max_physics_steps + leftover) * physics_step` = 133-150 ms at 60 Hz, independent of how long the frame really was.

### The Trap / Symptom
A background teardown drain (3302 nodes, 971 MiB of VRAM released) reported both of these in the same run:

```text
[Transition] level teardown drained in 11.76 s (0.87 s of release work, ...)
[Transition] drain pacing: frames 48 | 68.8 objects/frame | frame ms median 8.7, p95 126.3, max 135.8
```

48 frames times the recorded 135.8 ms maximum is 6.5 s, so roughly 5 s of stall never appeared in any sample - and 135.8 ms is 133.3 ms (8 x 16.67) plus a 2.5 ms remainder, i.e. the `max_physics_steps_per_frame` ceiling, not the real frame. Two consequences, both real:

- A frame-budget controller that sized its per-frame work from `delta` believed every frame was ~9 ms and grew its batch to 68.8 objects/frame, which really cost ~245 ms each. The menu froze 2-3 times for the whole 11.76 s drain instead of staying smooth.
- The demo's benchmark hitch tracker built every `FREEZE (>100 ms)` entry from `delta`, so it systematically under-reported the worst frames. The only reason the earlier 12 s freeze was ever measured is that the exit benchmark probed it with explicit `Time.get_ticks_usec()` timestamps instead.

General detection heuristic: if the sum of the recorded frame times is smaller than the wall-clock duration of the same window, the samples are clamped, not missing.

### The Rule
Never measure a frame's duration, or sum deltas over a window, from `_process(delta)`; the step is vsync-smoothed and physics-clamped, and any frame needing more than `physics/common/max_physics_steps_per_frame` (default 8) has the excess subtracted and discarded. Measure with `Time.get_ticks_usec()` between frames.

```gdscript
func _process(_delta: float) -> void:
	var now := Time.get_ticks_usec()
	var frame_ms := 0.0
	if _last_frame_usec > 0:
		frame_ms = float(now - _last_frame_usec) / 1000.0
	_last_frame_usec = now
```

Re-arm `_last_frame_usec = 0` whenever the sampler restarts (benchmark start, drain start) so a long idle gap is not attributed to the first frame, and drop the first interval when the restart point is not itself a frame boundary - `main.gd` arms its drain clock inside the scene swap, so interval #1 covers only the remainder of that swap (which includes the incoming scene's `_ready()`) and must not seed the menu baseline, or the baseline stays artificially low for the whole drain. Use `delta` only for things that genuinely want smoothing (animation, EMA baselines). Implemented in `tps-demo/main/main.gd` (`_measure_drain_frame()`, `_drain_last_tick_usec`, `_record_drain_frame()`) and `tps-demo/menu/settings.gd` (`_last_frame_usec`). Any per-frame budget expressed in milliseconds (Q13, Q41) must use the same measurement or it will overshoot by the same factor. Related: Q75 (the teardown this was measured on), Q41 (frame hitching from batch sizes).

## 78. `RENDER_VIDEO_MEM_USED` Is a Stale Per-Frame Throttling Signal

### The Engine Reality
`Performance.get_monitor(Performance.RENDER_VIDEO_MEM_USED)` is refreshed after the draw, so a value read in `_process()` describes the previous frame's state, not the current one. Destroying nodes in `_process` queues `free_rid` work that the render thread executes inside the same frame's draw, which means the byte drop caused by this frame's batch is only visible to a sample taken one frame later - and is mixed with whatever the new scene allocated in between.

### The Trap / Symptom
A teardown throttle written as "release at most `TEARDOWN_VRAM_CAP_MIB = 4.0` MiB per frame", gated on `last_sample - current_sample >= cap`, actually released 975 MiB across ~104 frames, i.e. **9.4 MiB per frame - 2.3x over its own cap**. The under-read meant the gate rarely tripped, so the real control was the unrelated 32-objects-per-frame limit, and each frame's draw carried ~134 ms of render-thread destruction. The same counter produced the nonsense `released ... in 0.000 s = 0.0 MiB/s` line in the exit benchmark, because the frame-1 sample still read the pre-teardown value.

### The Rule
Never throttle per-frame GPU work on `Performance.get_monitor(RENDER_VIDEO_MEM_USED)` read in `_process`; the counter is refreshed after the draw, so a per-frame delta under-reads and a byte cap behaves like a much larger one - and the release itself is spent by the render thread inside that same draw, after your throttling decision.

Sample it only at window boundaries (drain start, drain end, menu arrival) for reporting, where the level-minus-menu delta is valid, and drive any pacing from measured frame time instead (Q77). Implemented in `tps-demo/main/main.gd`: `_drain_vram_start_mib` / `_menu_vram_mib` are boundary samples for the report, while `DRAIN_TARGET_FRAME_MSEC` pacing sizes the batch from real frame duration. Related: Q77 (the pacing that replaced it), Q75 (memory-pressure teardown), Q35 (eviction/capacity accounting).

## 79. `Texture2DRD` Has No Size Override

### The Engine Reality
`Texture2DRD::get_width()` / `get_height()` return an internal `size` member copied from the
device texture format in `_set_texture_rd_rid()` (`scene/resources/texture_rd.cpp`), and the
class exposes no setter for it. `ImageTexture`, by contrast, ships a bound
`set_size_override(Size2i)` that updates its `w`/`h` and forwards to
`RenderingServer::texture_set_size_override()` (`scene/resources/image_texture.cpp`), and
`CompressedTexture2D::load()` does the same pairing manually (`w = lw; h = lh;` plus the RS
override). So of the three 2D texture types, `Texture2DRD` is the only one that cannot present
logical dimensions different from its storage dimensions. Two further traps compose with it:
the RS override never affects `Texture2DRD::get_width()` (the getter never consults the
server), and `RenderingDevice` RIDs live in a separate ID space from `RenderingServer` RIDs,
so passing a device RID to `texture_set_size_override()` risks overriding an unrelated live
RS texture on numeric collision instead of failing loudly.

### The Trap / Symptom
A 100x50 NPOT source imports to a 100x52 block footprint (4-pixel alignment, same rounding
Godot's own `cvtt`/`etcpak`/`betsy` codecs apply). The CPU load path reports 100x50; the GPU
`Texture2DRD` wrap of the identical payload reports 100x52 with no API to correct it. During
implementation the GPU branch first applied the override to the device RID — wrong namespace,
caught only by reading the engine source before any symptom appeared.

### The Rule
Never expect `Texture2DRD.get_width()` to report logical dims or pass a device RID to `texture_set_size_override`; use `ImageTexture.set_size_override` on CPU paths and document storage-dims on GPU wraps.

```cpp
godot::Ref<godot::ImageTexture> img_tex = godot::ImageTexture::create_from_image(image);
img_tex->set_size_override(godot::Vector2i(logical_w, logical_h));
```

GPU wraps override the RS wrapper RID from `get_rid()`, and only where the wrap already
executed (the render thread — `set_texture_rd_rid` is async elsewhere, so preloader GPU
completion documents storage dims). The addon exposes the CPU escape as `compatibility/as_image_texture`: enabling it forces an `ImageTexture` with `set_size_override`, which is the supported way to get authoring dimensions for non-multiple-of-4 sources. Implemented in
`src/integration/ds_resource_format_loader.cpp` (sync loader) and
`src/integration/ds_preloader.cpp` (prewarm build). Related: Q05 (Texture2DRD CPU-pixel
gaps), Q27 (Texture2DRD RID ownership), Q36 (which RID to validate). Upstream report:
`.agents/godot-bug-reports/texture2drd-no-size-override.md`.

---

## 80. D3D12 RenderingDevice defers texture VRAM release past frame 2

### The Engine Reality
On Godot 4.7's D3D12 `RenderingDevice`, calling `free_rid()` (or dropping `Texture2DRD` owners via `DSTextureCache.clear_unused()`) does not immediately retire the underlying GPU allocation. Freed texture resources remain in the deferred deletion queue until the multi-frame GPU command-buffer fence ring completes, which takes more than 2 frames.

### The Trap / Symptom
Scenario C in `benchmark/benchmark_runner.gd` waited 2 `process_frame`s + `RenderingServer.frame_post_draw` after `clear_unused()` and reported only `-4.3 MiB` (`standard`) / `-44.2 MiB` (`arena`) reclaimed out of `1474.8–2067.0 MiB` allocated. Isolating 512 MiB of `Texture2DRD` / `RenderingDevice` textures in `.agents/scratch/diag_vram_evict.gd` showed both `RENDER_VIDEO_MEM_USED` (`527.6 MiB`) and `RENDERING_INFO_TEXTURE_MEM_USED` (`517.7 MiB`) still at full allocation at frame 2, then dropping completely back to baseline (`13.4 MiB` / `5.7 MiB`) by frame 10.

### The Rule
Never assert or measure VRAM reclamation after `free_rid()` / `clear_unused()` with only a 2-frame drain; wait at least 10 frames (past the D3D12 GPU fence ring) before sampling `RENDER_VIDEO_MEM_USED` or `RENDERING_INFO_TEXTURE_MEM_USED`.

Implemented as a 10-frame + `RenderingServer.frame_post_draw` drain in `benchmark/benchmark_runner.gd` (`_run_scenario_c()`). Related: Q27 (`Texture2DRD` RID ownership), Q78 (`RENDER_VIDEO_MEM_USED` refresh timing).

---

## 81. Sub-25 ms frame spikes are invisible to _process(delta)

### The Engine Reality
`MainTimerSync::advance_checked()` (`godot/main/main_timer_sync.cpp:449-464`) clamps the `process_step` that becomes `delta` to at most one 60 Hz physics step (16.667 ms) as long as `abs(time_deficit) <= physics_jitter_fix * p_physics_step` (default jitter fix 0.5 -> 8.333 ms). An isolated wall-clock spike below roughly 25 ms therefore never reaches `_process(delta)` as a long frame: it is absorbed into `time_deficit` and delivered as an ordinary 16.667 ms step. This is the small-spike counterpart of Q77's >133 ms truncation — both make `delta` unusable as a frame-duration measurement, but this regime silently disables the 17-18 ms backoff thresholds a frame-budgeted streamer would naturally choose.

### The Trap / Symptom
An A/B experiment on the GTX 1050 Ti tightened the frame-capped `warm_at` / `mild_at` thresholds in `ds_runtime.gd` from 17.67 / 18.33 ms to 17.17 / 17.67 ms, believing backoff was engaging too late at the 18.3 ms drop mark. Across all 264 archived B2 iteration JSONs (`dsgd-benchmark/benchmark/results/ab_runs/r{1,2}_{baseline,fixed}/`), `slice_stats.mild == 0` and `slice_stats.heavy == 0` — including runs with 26 dropped frames at up to 24.5 ms measured by `benchmark_runner.gd` via `Time.get_ticks_usec()`. The thresholds were dead code. The mistaken diagnosis cost a full fix commit and two 11-iteration A/B rounds (~40 minutes of benchmarking) before the change was reverted; the real residual was 6-SM GDeflate compute contention, not a late backoff.

### The Rule
Never build frame-time backoff on `_process(delta)` alone under a frame cap; Godot's `MainTimerSync` absorbs spikes up to about 25 ms into `time_deficit` and delivers `delta * 1000.0 == 16.67 ms`, so thresholds below roughly 25 ms never fire — measure with `Time.get_ticks_usec()`.

```gdscript
func _process(delta: float) -> void:
    var now: int = Time.get_ticks_usec()
    var wall_ms: float = float(now - _last_frame_usec) / 1000.0
    _last_frame_usec = now
    # Use wall_ms for pacing/backoff; keep delta only for physics-like stepping.
```

Re-arm the sampler when it restarts (a frame with no previous sample is meaningless). Godot still applies its own frame pacing and `OS::add_frame_delay()` jitter to the wall-clock interval, so a 17 ms "threshold" sits inside normal jitter even with the correct clock source; use sustained multi-frame evidence, not a single spike, to trigger backoff. Related: Q77 (long frames are cut above 133 ms), Q13 (budget by usec, not frames), Q41 (poll by usec budget). Diagnosed during the November 2026 review of the `ds_runtime.gd` pacing fix.

---

## 82. `PackedByteArray::resize()` Eagerly Zero-Fills on the Calling Thread

### The Engine Reality
Godot 4.7 implements `Vector<uint8_t>::resize_uninitialized()` internally (and binds it for `String` in `godot/core/extension/gdextension_interface.cpp:1065`), but `PackedByteArray::resize()` in `godot-cpp` (`godot-cpp/gen/src/variant/packed_byte_array.cpp:89-90`) binds to `PackedByteArray::resize_initialized` (`godot/core/variant/variant_call.cpp:2761`) -> `CowData<uint8_t>::resize<true>()` -> `memnew_arr_placement` (`godot/core/templates/cowdata.h:438-440`). No uninitialized resize is exposed to GDExtension, so growing a `PackedByteArray` synchronously zero-fills every byte on the calling thread and forces Windows OS zero-page faults across all freshly `VirtualAlloc`'d 4 KiB pages.

### The Trap / Symptom
Measured on the GTX 1050 Ti / i3-12100F host, a single 64 MiB `PackedByteArray::resize()` takes **14.1 ms** (~220 us/MiB; documented in `src/integration/ds_preloader.cpp:2345-2348`). When `Win32Backend::enqueue_request()` (`src/platform/win32/ds_win32_backend.cpp:5061`) called `ensure_destination_buffer_capacity()` on the main thread while holding `batch_mutex`, Mode 4 (`T1_DS_RAM_RAW` uncompressed and `T2_DS_RAM_GDEFLATE`) suffered 10-14 dropped frames / 27-33 ms spikes in Bistro 60 FPS Paced B2 and `31.08 ms` `_process` p95 in Arena v2 B1, whereas `FallbackBackend` (`src/platform/fallback/ds_fallback_backend.cpp:365,394`) allocated on worker threads and had 0 streaming drops.

### The Rule
Never call `PackedByteArray::resize()` for multi-MiB buffers on the main thread or while holding a mutex polled by the main thread (e.g. `batch_mutex`); GDExtension exposes only `resize_initialized()`, which synchronously zero-faults every page (~220 us/MiB, ~14 ms per 64 MiB).

```cpp
// Pre-size DESTINATION_MEMORY buffers off the main thread and BEFORE acquiring batch_mutex
// (after validate_gdeflate_stream_size() so corrupt headers are rejected first).
p_request->ensure_destination_buffer_capacity(uncompressed_size);
```

See Q41 (`kCpuBuildUsecPerMiB` in `src/integration/ds_preloader.cpp`) and `win32_memory_prewarm_main_thread_stutter_plan.md`.

## 83. Renderer-Owned VRAM Floor Is Not a Texture-Cache Leak

### The Engine Reality
Godot allocates render-feature textures once, on first use, in renderer singletons rather than on the scene node: the directional shadow atlas (`servers/rendering/renderer_rd/storage_rd/light_storage.cpp:2761`, 4096x4096 D32 by default), volumetric fog maps (`servers/rendering/renderer_rd/environment/fog.cpp:476-511`, six 128^3 3D textures), the decal and area-light atlases (`servers/rendering/renderer_rd/storage_rd/texture_storage.cpp:3887`, `:3484`), reflection probe cubemaps (`light_storage.cpp:1755-1773`), sky radiance (`servers/rendering/renderer_rd/environment/sky.cpp:351,651,1574`), and the viewport's own color/depth/effect targets (`servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.cpp:186-200`). Unloading the level therefore does not free them. `RenderSceneBuffersRD::clear_context()` is bound (`render_scene_buffers_rd.cpp:61,495`) and called internally when effects are disabled (`ss_effects.cpp:1097,1430`), but the object is an internal rendering-server object reachable from script only transiently through `RenderData.get_render_scene_buffers()` in a `CompositorEffect` callback; `RenderingServer` has no clear/finalize binding and `ResourceLoader` has no cache-clear method.

### The Trap / Symptom
A standalone D3D12 probe in the benchmark repository (`benchmark/probes/vram_rid_probe.gd`, derived from that repo's benchmark runner) measured Arena v2 main-level texture VRAM: baseline `22,405,120` bytes -> loaded `2,046,681,088` -> after scene free and a 30-frame drain `595,320,832` bytes, leaving ~546 MiB on a 4 GiB card. The loaded and post-free numbers were byte-for-byte identical between DirectStorage Mode 5 and vanilla Mode 1 with DirectStorage shut down via `_configure_mode_environment(1, true)`. After eviction, 0/324 prewarmed `Texture2DRD` RIDs were still valid, 0/329 texture paths were cached, `stream_gpu_pending` was 0, two full cycles returned to the exact same floor, a 4-second idle did not lower it, and synthetic RD texture cycles (BC1/BC3/BC4/BC5/BC7, with/without mipmaps and shareable sRGB formats) reclaimed 100%. The original diagnosis wrongly blamed `DSTextureCache` eviction and cost several hours of probing.

### The Rule
Never diagnose a fixed post-unload texture-VRAM remainder as a cache leak; renderer-owned shadow/fog/decal/effect allocations persist for the process lifetime and have no public GDScript release API.

```gdscript
# Discriminate before changing eviction code: run the same scene with DS shut down.
_configure_mode_environment(1, true) # vanilla Mode 1
# Compare RENDER_TEXTURE_MEM_USED baseline / loaded / post-free against Mode 5.
# Identical floors => engine working set (Q83), not a leak in DSTextureCache.
```

Treat the number as a benchmark measurement caveat rather than a defect (see Q78, Q80). Reducing it requires disabling the responsible Environment features *before* they first render, or a smaller shadow/fog configuration; the only guaranteed full release is a process restart. Script cannot enumerate or free these internal RIDs: `RenderingDevice.free_rid()` requires an RID you own, and `RenderSceneBuffers` is documented as an internal object.

---

## 84. `RendererDummy` `texture_owner` Is Not Thread-Safe (`--headless`)

Status: fixed in 4.8 (godotengine/godot#121958); applies to 4.7 and older.
Retire when: compatibility_minimum >= 4.8.

### The Engine Reality
`RenderingServerDefault::texture_2d_create()` (`servers/rendering/rendering_server_default.h:147-156`, `:214`) calls `RSG::texture_storage->texture_allocate()` directly on the caller's thread before pushing `texture_2d_initialize()` to `command_queue`. Both real renderers (`RendererRD` at `servers/rendering/renderer_rd/storage_rd/texture_storage.h:209` and `GLES3` at `drivers/gles3/storage/texture_storage.h:433`) declare `RID_Owner<Texture, true>` (`THREAD_SAFE = true`). In Godot < 4.8, `RendererDummy::TextureStorage` (`servers/rendering/dummy/storage/texture_storage.h:45`) instead declares `mutable RID_PtrOwner<DummyTexture> texture_owner;` (`THREAD_SAFE = false`), leaving `make_rid()` and `free()` completely unlocked. Tracked upstream in `godotengine/godot#124139` and fixed in Godot 4.8 via `godotengine/godot#121958`.

### The Trap / Symptom
Under `--headless` (such as GUT unit tests or dedicated-server runs), when a `WorkerThreadPool` task (e.g., `DSRuntime` / `DSPreloader` CPU texture building) calls `ImageTexture::create_from_image()` concurrently with main-thread `ImageTexture::create_from_image()` or `~ImageTexture() -> free_rid()`, two threads can collide on the same `free_index` or `alloc_count` inside `RID_Alloc`. One thread overwrites the other's `validator`, causing `texture_2d_initialize()` to see `nullptr` and emit:
```text
ERROR: Parameter "t" is null.
   at: texture_2d_initialize (./servers/rendering/dummy/storage/texture_storage.h:85)
```
followed by `ERROR: 1 RID allocations of type 'DummyTexture' were leaked at exit.` Because the collision window inside `make_rid()` is sub-microsecond, the failure reproduces intermittently (e.g., on `test_ds_preloader.gd::test_async_prewarm_archive_import_and_cancel`).

### The Rule
Never call `ImageTexture::create_from_image()` / `RenderingServer::texture_2d_create()` concurrently across threads under `--headless` (`RendererDummy`) on Godot < 4.8; detect headless/dummy via `DisplayServer.get_name() == "headless"` (not `get_current_rendering_driver_name()` alone) and serialize `DummyTexture` RID allocation/freeing or keep CPU texture builds on the main thread.

```cpp
bool is_dummy_renderer() {
    DisplayServer *ds = DisplayServer::get_singleton();
    if (ds != nullptr && ds->get_name().nocasecmp_to("headless") == 0) {
        return true; // --headless leaves get_current_rendering_driver_name() at project setting ("d3d12")
    }
    RenderingServer *rs = RenderingServer::get_singleton();
    return rs != nullptr && (rs->get_current_rendering_driver_name().nocasecmp_to("dummy") == 0 ||
            rs->get_current_rendering_method().nocasecmp_to("dummy") == 0);
}
```

Implemented in `src/integration/ds_texture_pipeline_common.cpp` (used by `ds_preloader.cpp` and `ds_resource_format_loader.cpp`), `src/integration/ds_texture_cache.cpp` (`ds_texture_cache_release_evicted()`), and `project/addons/directstorage_accelerator/scripts/ds_runtime.gd` (inline main-thread `poll_completed()` when `DisplayServer.get_name() == "headless"` or `"dummy"` driver/method). Related: Q25 (`ImageTexture` worker-safety on real renderers), Q09 (`--headless` uses `RasterizerDummy`).

---

## 85. `shader_baker` Does Not Prevent D3D12 First-Frame PSO Stalls

### The Engine Reality
Godot's `shader_baker/enabled=true` export option pre-compiles shader source into backend shader bytecode (DXIL on D3D12), which avoids runtime HLSL/SPIR-V compilation, but it does **not** pre-create D3D12 driver `ID3D12PipelineState` (PSO) objects. Driver PSOs depend on the exact combination of shader permutation, material features, vertex layout, render-pass attachment formats, MSAA, HDR 2D, and AA/scaling settings, so the GPU driver still compiles each unseen PSO synchronously on the first draw call that uses it (extending Q16).

### The Trap / Symptom
An exported Windows D3D12 Forward+ build of `tps-demo` with `shader_baker/enabled=true` (`tps-demo/export_presets.cfg:36`) still stalled for over 6 seconds on the first rendered level frame on a GTX 1050 Ti (`tps-demo/logs/standalone/run_20261125_051817.log:37`):
```text
[Benchmark] Level First-Frame Split: ready->pre1=28.44 ms | draw1=6205.23 ms | gap->pre2=7.90 ms | draw2=19.86 ms
```
Even after decoupling `VoxelGI` and staging scene loads, the first rendered frame (`draw1`) remained the dominant single-frame freeze until material probes were pre-rendered offscreen.

### The Rule
Never rely on `shader_baker/enabled=true` alone to eliminate first-frame D3D12 PSO stalls; pre-warm unique material/shader permutations offscreen in an isolated `SubViewport` (`own_world_3d = true`) whose render-target flags (`use_hdr_2d`, `msaa_3d`, `screen_space_aa`, `use_taa`, `scaling_3d_mode`, `scaling_3d_scale`) match the main viewport.

```gdscript
# Extract unique material/shader permutations from PackedScene.get_state() without instantiating Level,
# then render 1-3 probes per frame into an offscreen 256x256 SubViewport (UPDATE_ONCE) with mirrored
# viewport flags and a cached hardware/driver/exe-mtime/settings fingerprint.
```

Implemented in `tps-demo/menu/pso_warmer.gd` and wired into `tps-demo/menu/menu.gd` (Phase 1c, `80% -> 100%`), reducing cold `-ForcePsoWarmup` `draw1` to `199.0 ms` (`draw2=16.2 ms`, max hitch `205.7 ms`) in `tps-demo/logs/standalone/run_20261125_061500_COLD.log`. Related: Q16 (keep loading overlay over `instantiate + add_child + 1 frame`).

## 86. Fresh D3D12 Texture State Is Capability-Dependent and Not Queryable

### The Engine Reality
Godot 4.7.2 chooses the resource-creation path from `D3D12_FEATURE_DATA_D3D12_OPTIONS12`. When `EnhancedBarriersSupported` is set, or when cross-family relaxed casting applies, it calls `CreateResource3` with `D3D12_BARRIER_LAYOUT_UNDEFINED`/`COMMON` and records `initial_state = D3D12_RESOURCE_STATE_COMMON`; otherwise it calls `CreateResource` with `D3D12_RESOURCE_STATE_COPY_DEST` (`drivers/d3d12/rendering_device_driver_d3d12.cpp:1381-1402`, capability probe at `:6215-6220`). The state Godot tracks internally is not exposed through `RenderingDevice::get_driver_resource()`.

### The Trap / Symptom
On the GTX 1050 Ti test host the capability probe reported `EnhancedBarriersSupported=0`, `RelaxedFormatCastingSupported=1`, and the production format's base plus sRGB shareable formats are in the same DXGI family, so every fresh GPU destination texture starts in `COPY_DEST` - a state Microsoft's `dstorage.h:359` forbids. The windowed `gpu_*` suite still passed 34/0/1, but without a working validation layer there was no evidence about whether that state is harmless. Cost: the investigation behind audit finding A20261125-MED-02 and three documentation edits.

### The Rule
Never assume a freshly created RenderingDevice texture is in D3D12_RESOURCE_STATE_COMMON; Godot only creates it in COMMON with Enhanced Barriers (or cross-family relaxed casting), and get_driver_resource() does not expose the tracked state.

Treat "fresh and unused" as a documented caller precondition in `project/addons/directstorage_accelerator/doc_classes/DSRequest.xml`, `DSContext.xml` and the addon `README.md`, not as a runtime-enforced invariant. A hard capability gate would disable GPU textures entirely on legacy-barrier adapters. Related: Q80, Q85.

## 87. --gpu-validation Can Silently Lose D3D12 or Crash in the Debug Layer

### The Engine Reality
Godot enables its D3D12 validation path only when `--gpu-validation` is passed. `RenderingContextDriverD3D12::initialize()` calls `_initialize_debug_layers()`, which requires `D3D12GetDebugInterface` to succeed and then calls `EnableDebugLayer()` (`drivers/d3d12/rendering_context_driver_d3d12.cpp:124-139, 217-224`). If the layer is missing, device creation under D3D12 cannot proceed and the engine falls back to another driver; if the layer DLL and the runtime are different builds, the validation layer itself crashes.

### The Trap / Symptom
With no Graphics Tools layer: `ERROR: Condition "!((HRESULT)(res) >= 0)" is true ... at: _initialize_debug_layers (...:137)`, followed by `Win32Backend initialization failed: Rendering driver is 'vulkan'` and `skipped: D3D12 GPU decompression unavailable (headless or non-D3D12 driver)` - a skip that looks like a green run. After installing Graphics Tools, `d3d12sdklayers.dll` was `10.0.22621.1` while `D3D12.dll` and `D3D12Core.dll` were `10.0.22621.5415`, and Godot died with `CrashHandlerException: Program crashed with signal 11` with the backtrace inside `d3d12sdklayers.dll` before any case ran. Putting a version-matched app-local Agility SDK 1.618.5 beside Godot then made DirectStorage GPU requests fail with queue HRESULT `0x80070057 (E_INVALIDARG)` both with and without the flag, so it was reverted.

### The Rule
Never treat a skipped GPU test under --gpu-validation as a pass; confirm the D3D12 device line in stdout and that d3d12sdklayers.dll matches D3D12Core.dll before trusting the run.

Check `Settings > Optional features > Graphics Tools` and compare layer/runtime file versions before a validation run. Do not install an app-local Agility SDK merely to obtain a layer: it changes the runtime and broke DirectStorage independently of validation here. Related: Q84.

## 88. `EditorFileSystem.is_scanning()` Ignores Reimporting and Pumps Frames Re-Entrantly

### The Engine Reality
`EditorFileSystem::is_scanning()` returns `scanning || scanning_changes || first_scan` and does not check the `importing` flag (`editor/file_system/editor_file_system.cpp:1838-1840`). Once scanning ends, Godot enters `EditorFileSystem::reimport_files()`, which runs a modal `EditorProgress` (`ProgressDialog`) and calls `ep->step(...)` per asset — pumping UI events and `SceneTree` `process_frame` ticks while `reimport_files()` is still on the C++ call stack (`editor_file_system.cpp:3420-3442`). Only after `importing = false` does Godot emit `resources_reimported` (`:3440`) and unwind.

### The Trap / Symptom
In an `EditorScript` (`generate_demo_assets_tool.gd`) that writes `.png` + `.import` sidecars and calls `fs.scan()`:
- `while fs.is_scanning(): await get_tree().process_frame` exited before 98 generated textures finished importing (~50 s), so `DemoAssetGenerator.build_level_scenes()` immediately failed with `ERR_FILE_NOT_FOUND`.
- Polling `not fs.is_scanning() and DemoAssetGenerator.textures_imported()` on `process_frame` instead resumed **inside** `reimport_files()` during `EditorProgress::step()`, while a modal `AcceptDialog` stayed open underneath `ProgressDialog`; re-initializing `DSContext`, building scenes, and calling `fs.scan()` re-entrantly crashed the Godot 4.7.2 Editor.

### The Rule
Never treat `not EditorFileSystem.is_scanning()` (or on-disk `.import` polling on `process_frame`) as proof that `fs.scan()` finished reimporting; hide any modal `AcceptDialog` first, wait for `fs.resources_reimported`, and yield two `process_frame`s before calling `fs.scan()` or loading reimported assets.

```gdscript
hide()
await get_tree().process_frame
var reimport_state := {"done": false}
var on_reimported := func(_resources: PackedStringArray) -> void:
    reimport_state["done"] = true
fs.connect("resources_reimported", on_reimported)
fs.scan()
while not (bool(reimport_state["done"]) and not fs.is_scanning()):
    await get_tree().process_frame
if fs.is_connected("resources_reimported", on_reimported):
    fs.disconnect("resources_reimported", on_reimported)
await get_tree().process_frame
await get_tree().process_frame
```

Implemented in `project/demo/editor_scripts/generate_demo_assets_tool.gd` (alongside setting `detect_3d/compress_to = 0` on generated Vanilla `.import` sidecars in `demo_asset_generator.gd` so saving 3D scenes does not trigger a second reimport). Related: Q74, Q47.

## 89. Separate Thread Model Hides GPU Path From Sync Load

### The Engine Reality
`rendering/driver/threads/thread_model = 1` (Safe, the 4.7 default) runs rendering on the main thread, so `RenderingServer::is_on_render_thread()` is true there. Setting it to `2` (Separate) moves rendering to its own thread and the same call returns false on main. `DSResourceFormatLoader::_load_texture_payload()` gates GPU DirectStorage decompression on `rs->is_on_render_thread()` (`src/integration/ds_resource_format_loader.cpp:622-626`) and records `LOADER_FALLBACK_SEPARATE_THREAD`. godot-proposals#14578 proposes making Separate the default for new projects, with Safe as the fallback.

### The Trap / Symptom
Set the project setting to `2`, call `load("res://texture.dstex")` from `_ready()`, and the loader records `LOADER_FALLBACK_SEPARATE_THREAD` instead of a GPU load. A DSGD-committed project therefore loses GPU decompression silently, with no error. Upstream reports under Separate also mention texture_2d errors and non-deterministic `call_on_render_thread` timing; making the current default switch would turn this from an opt-in edge case into the common path.

### The Rule
Never assume a main-thread `load()` reaches the GPU DirectStorage path under `rendering/driver/threads/thread_model = 2` (Separate); `is_on_render_thread()` is false on main there and `_load_texture_payload()` takes `LOADER_FALLBACK_SEPARATE_THREAD`. Safe (1, default) is unaffected.

Fail closed with a clear diagnostic or route GPU loads through the prewarm path / `DSGD.load_async()` under Separate; never post one blocking `call_on_render_thread` per load (Q02). Related: Q02, Q25, Q09.

## 90. `ArrayMesh::get("_surfaces")` Triggers D3D12 `RenderingServer` Readback Stalls

### The Engine Reality
`ArrayMesh` exposes `"_surfaces"` as a `PROPERTY_USAGE_STORAGE` `Variant::ARRAY` property in `get_property_list()`. Reading `"_surfaces"` via `Object::get()` invokes `ArrayMesh::_get("_surfaces")`, which calls `RenderingServer::mesh_get_surface()` to pull vertex and index buffers back from the renderer for every surface. Under `--headless` (`RendererDummy`), this readback is a fast no-op, masking the cost in headless unit tests; under D3D12, it synchronizes with the `RenderingServer` / GPU buffer storage on every unique mesh.

### The Trap / Symptom
When `DSSceneSlicer::_remap_local_resource_impl()` scanned `res->get_property_list()` on non-local `MeshInstance3D` properties to detect nested `resource_local_to_scene` sub-resources, each unique external `ArrayMesh` (`.res`) triggered `res->get("_surfaces")`. On the 1,417-node `bistro_v2` `zone_b` scene (1,415 unique external `ArrayMesh`es):
- **Headless (`RendererDummy`):** 4-8 frames total on a 1,417-node scene.
- **D3D12 (`GTX 1050 Ti`):** `~12.4-12.7 ms` per mesh inside `_remap_local_resource`, forcing `DSSceneSlicer::tick()` to exhaust its 2-4 ms budget after 1 node per frame (`1,391-1,418` frames, `17.26-17.45 s` CPU, `19.64-24.65 s` benchmark wall time).

### The Rule
Never read `ArrayMesh`'s `"_surfaces"` storage property during runtime `Resource` traversal; use `ArrayMesh::get_surface_count()` and `surface_get_material()` for materials, and skip external standalone resources (`!res->get_path().is_empty() && !res->get_path().contains("::")`) when scanning for `local_to_scene` sub-resources.

Exclude `"_surfaces"` in property-scanning filters, skip non-local external standalone resources and leaf GPU/media resources (`Texture`, `Shader`, `Shape3D`, `Shape2D`, `AudioStream`, `Font`), and inspect/remap `ArrayMesh` surface materials directly via `surface_get_material()` / `surface_set_material()`. In `src/integration/ds_scene_slicer.cpp` (`DSSceneSlicer::_remap_local_resource_impl`), this reduced `zone_b` mounting from `1,391` frames (`17.26 s`) to `15` frames (`66.63 ms`) at `budget=4000` and from `1,418` frames (`17.45 s`) to `45` frames (`112.27 ms`) at `budget=2000`. Related: Q80, Q85.

## 91. Synthetic PSO Warmers Do Not Guarantee the Real Swap Pipeline

### The Engine Reality
Godot Forward+ hashes `vertex_format_id`, `framebuffer_format_id`, `cull_mode`, `primitive_type`, `color_pass_flags`, `shader_specialization.packed_0/1/2` and `ubershader` into `PipelineKey` (`scene_shader_forward_clustered.h:191-215`). Matching several of those in an offscreen probe still does not guarantee the real draw reuses the pipeline. Godot's own path tries the specialized key without waiting and then a ready ubershader with waiting (`render_forward_clustered.cpp:496-532`); `mesh_generate_pipelines` (`rendering_server_default.h:376/383`) compiles ubershader variants in the background, but it has no GDScript binding and there is no deterministic wait for that background compile before the first draw.

### The Trap / Symptom
`DSPsoWarmer` compiled 12 pipelines per iteration while the mount still compiled its own 5, stable across five iterations and four sliced modes; warm cost 10-29 s with a worst frame of 104-278 ms, and the swap frame stayed at 60-96 ms while settled gameplay was clean. Four experiments failed: making `ArrayMesh::surface_get_format()` authoritative gave `2289/2289` surfaces with `tracked=0x36` and `rid_fmt == array_fmt` but left the counter at `12/17`; taking the main world's `Environment` also left it at `12/17`; sharing the main `World3D` with a far-away camera moved it to `10/19` yet a follow-up capture showed the mount creating the same four byte-identical zone_b pipelines; and RenderDoc never captured a probe PSO because the warm marker fires before a 2289-surface scan that consumes roughly 1400 frames, with the actual probe draws confined to one frame just before `mount_begin`. The layouts without UV2 that started the investigation were the main gallery scene, not the probes.

### The Rule
Never ship an offscreen synthetic-mesh PSO warmer as a stutter fix; matching vertex format, environment or World3D does not guarantee the real first draw reuses the pipeline, and the mount can still build its own key.

Mask the swap with a transition or loading beat instead; gameplay after the swap is already clean. Do not ship `--pso-warm-zone-b` as a stutter fix. If the flag is kept for diagnostics, move the warm before `runner._begin_frame_recording()` so its own frames do not pollute `streaming_frames` and the B2 bucket (issue #0043). Full evidence: `dsgd-benchmark/.agents/bug_report/might_be_fixed/pso_warmer_never_hits_swap_stall_2026-12-10.md`. Related: Q85, Q16.

## 92. Editor Builds Skip All Project-Setting Overrides

### The Engine Reality
`ProjectSettings::setup(p_path, p_main_pack, p_upwards, p_ignore_override)` wraps every `override.cfg` and `application/config/project_settings_override` load in `#ifdef OVERRIDE_ENABLED`, and each block additionally requires `!p_ignore_override` (4.7.3 `core/config/project_settings.cpp:689-705, 746-761, 870-882`; 4.8 `:710-719, 765-775, 886-898`). `Main::setup` passes `editor` as that flag, so an editor build ignores every override, while an exported debug or release template applies them (4.7.3 `main/main.cpp:2107`; 4.8 `main/main.cpp:2091`). `OVERRIDE_ENABLED` is on by default (`SConstruct` `disable_overrides=False`, 4.7.3 `:271` + `:1098-1099`, 4.8 `:286` + `:1118-1119`), and nothing in either tree disables it for export templates.

### The Trap / Symptom
A DOGWALK benchmark leg set `dsgd_extension/prewarm_resolution` through `override.cfg` and saw no change in an editor-hosted run. The same failure was attributed to "release templates ignore the `user://project_overrides.cfg` override", which the source does not support: both files sit behind the same define, so if the define were absent the executable-side file could not have worked either. The editor-side miss is the `p_ignore_override = editor` rule above, plus one extra placement detail: when a pack is passed explicitly (`--main-pack`), the override is read beside the **pack** (`project_settings.cpp:700` in 4.7.3), not beside the executable.

### The Rule
Never verify `override.cfg` or `application/config/project_settings_override` in an editor or editor-hosted run, including `--headless --editor` and the gdextest editor host; `Main::setup` passes `editor` as `p_ignore_override`, so both are skipped, while an exported debug or release template applies them.

Test overrides from a template export, and in editor-hosted tests set the key through `ProjectSettings` directly (Q49). An override probe that does nothing under an editor proves nothing about a template. Related: Q49, Q93.

## 93. One Unquoted Value Silently Aborts the Rest of override.cfg

### The Engine Reality
`ProjectSettings::_load_settings_text()` feeds the file through `VariantParser::parse_tag_assign_eof()`. A bare identifier is not a `String`, so `_parse_value()` fails with `Unexpected identifier '<id>'` (4.7.3 `core/variant/variant_parser.cpp:1620`; 4.8 `:1521`). The parse loop then `ERR_FAIL_COND_V_MSG`s at the first error (4.7.3 `core/config/project_settings.cpp:978`; 4.8 `:994`), so parsing stops at that line: keys already parsed are applied, every later line is dropped, and the caller ignores the return value (`setup()` 4.7.3 `:878` / 4.8 `:894`; the executable-side load 4.7.3 `:756` / 4.8 `:771`).

### The Trap / Symptom
DOGWALK wrote `[dsgd_extension]` plus `prewarm_resolution=index` beside the executable. The leg stayed on the default tier, and a numeric cache-cap key written after it also did nothing, which made the failure look like "the file is not read at all". Quoting the value produced `prewarm_source=index`, 0 fallbacks, 193 cached. Booleans are unaffected: `dsgd_extension/protected=false` parses because `false` is a keyword, which is why `project/tests/gates/export_contract/run_export_contract.ps1:1181` writes it bare. A debug template prints `Error parsing '<path>' at line N: Unexpected identifier 'index'`; a release GUI binary prints to stderr that Windows discards, so the miss is silent there.

### The Rule
Always quote string values in `override.cfg` and `application/config/project_settings_override` (`prewarm_resolution="index"`); a bare identifier is `Unexpected identifier`, which aborts parsing of the remaining file, and `ProjectSettings::setup()` discards the returned error.

Leave numbers and booleans bare. Treat one parse error as "the rest of the file is gone" instead of "the key is wrong", write the file with a quoting writer, and assert the resolved value at runtime (for prewarm tiers, `DSTextureCache.get_last_prewarm_source()`), never the file text. Related: Q92, Q49.

