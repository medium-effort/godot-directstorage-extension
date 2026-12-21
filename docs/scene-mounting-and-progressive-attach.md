# Scene Mounting & Progressive Attach

`DSGD.mount_scene_async()` spreads instantiation, attachment, and optional reveal across frames through `DSSceneSlicer`; `DSGD.instantiate_packed_scene_async()` slices only Phase 1 instantiation (`start_instantiate_only`) and returns a detached node. The gate counts nodes recursively through instanced sub-scenes (up to depth 32, excluding inherited base scenes), so both large flat scenes and thin roots with heavy instanced sub-scenes take the sliced path automatically once they reach 32 nodes.

This guide explains how sliced mounting differs from Godot's synchronous scene entry and how to design game code that stays safe on both paths.

---

## 1. What Changes Under Sliced Mounting

Godot's native `PackedScene.instantiate()` followed by `add_child()` enters the whole tree in one call. Every branch runs `_ready()` before any `call_deferred()` flushes and before the first `_process()` tick.

A sliced mount runs in phases over multiple frames:

1. **Instantiation**: builds the scene hierarchy from `SceneState` under a microsecond budget.
2. **Attachment**: attaches the root, then moves parked branches into place (continuing in the same tick if budget remains, then across subsequent ticks).
3. **Reveal** (optional, with `staged_reveal`): after a frame boundary, restores visibility on `Node3D`/`CanvasItem` branches where parking recursion stopped (leaves, containers at `max_slice_depth`, and scripted containers when `slice_scripted_containers` is `false`).

Consequences for game code:

- The root can enter the tree and run `_ready()` while some child branches are still parked off-tree.
- A deferred call scheduled from one branch's `_ready()` can run at the end of the current frame before a sibling branch has entered the tree and assigned shared state.
- `_process()` and `_physics_process()` can run on already-attached nodes while dependencies in parked branches do not exist yet.
- Scripted scene roots and scripted containers stay atomic by default (`DSMountOptions.slice_scripted_containers = false` / `DSSceneSlicer.slice_scripted_containers = false`). A large scripted subtree therefore still enters the tree and runs its `_ready()` cascade in one native `add_child()` call, which can leave a single-frame spike even on the sliced path. Setting `slice_scripted_containers` to `true` splits scripted nodes across ticks, with the cooperation requirement described below.

The synchronous fallback path still exists for small or unsupported scenes. Game code must work on both paths, but the sliced path is the one that exposes ordering assumptions.

> [!IMPORTANT]
> **What `budget_usec` does not cover:** `DSGD.mount_scene_async()` does **not** prewarm textures (pass a prewarmed `PackedScene` or call `DSGD.load_and_mount_async()` instead), and `budget_usec` slices only node instantiation and attachment, not heavy `_ready()` cascades (especially inside atomic scripted subtrees) or first-frame shader/PSO compilation. To smooth mount-frame spikes on real worlds, pair slicing with `warm_pso = true` and/or `staged_reveal = true` and keep `_ready()` work light. See [Which API Should I Use?](dsgd-facade-guide.md#which-api-should-i-use).

## 2. Design Rules

### Start gameplay after the mount returns

Treat the boot shell or transition controller as the owner of startup. Await the mount, then begin gameplay or initialize cross-branch state:

```gdscript
func _start_game() -> void:
    var options := DSMountOptions.new()
    options.make_current = true
    options.budget_usec = 4000

    var game: Node = await DSGD.mount_scene_async(get_tree().root, packed_scene, options)
    if game == null:
        return
    # Every branch is attached now. Start gameplay, wire references, or emit a
    # ready signal from here rather than from the mounted root's _ready().
    _handoff_to_game(game)
```

Keep a mounted scene's `_ready()` for structural setup that only depends on that node and its already-owned children. Do not make `_ready()` the place that assumes every sibling branch or global is complete.

### Do not wire shared state from `_ready` across branches

If one branch assigns a global or singleton that another branch reads, assign it outside the mounted scene (for example from an autoload) or assign it from the caller after `await DSGD.mount_scene_async()` returns. If the value must be assigned in a branch's `_ready()`, every consumer needs a validity guard.

### Guard deferred callbacks

A callback scheduled with `call_deferred()` from `_ready()` is not guaranteed to find sibling branches attached. The `ProjectState` names below are illustrative placeholders for your own autoload or shared state.

```gdscript
# Unsafe under progressive attach:
func _ready() -> void:
    call_deferred("_init_camera")

func _init_camera() -> void:
    # ProjectState.active_level is assigned by a sibling branch's _ready().
    ProjectState.active_level.find_child("Camera")  # may still be null
```

Guard the dependency or wait for the mount handoff:

```gdscript
func _init_camera() -> void:
    var level: Node = ProjectState.active_level
    if not is_instance_valid(level) or not level.is_inside_tree():
        return
    var camera := level.find_child("Camera")
    if camera == null:
        return
    # use camera
```

If initialization cannot run partially, expose a readiness signal from the boot shell and connect to it instead of deferring from `_ready()`.

### Guard per-frame consumers

`_process()` and `_physics_process()` can run while sibling branches are still parked. Early-return until the dependency exists and is in the tree:

```gdscript
func _process(delta: float) -> void:
    var camera: Node = ProjectState.active_camera
    if not is_instance_valid(camera) or not camera.is_inside_tree():
        return
    var target: Node = ProjectState.active_target
    if not is_instance_valid(target) or not target.is_inside_tree():
        return
    _update_camera_target(camera, target)
```

The locals above only avoid repeated property reads within one callback; `_process()` still reads the shared state every frame. They are guards for a transition period, not a cross-frame cache.

Once the mount has completed and the references are expected to stay valid, cache them once in member variables and gate processing with a readiness flag:

```gdscript
var _camera: Node
var _target: Node
var _gameplay_ready := false

func _handoff_to_game(_game: Node) -> void:
    _camera = ProjectState.active_camera
    _target = ProjectState.active_target
    _gameplay_ready = true

func _process(_delta: float) -> void:
    if not _gameplay_ready:
        return
    _update_camera_target(_camera, _target)
```

If a cached reference can be replaced or freed later (for example across scene changes), clear `_gameplay_ready` on that change or keep the lightweight validity guard.

A small helper keeps these checks readable:

```gdscript
func _node_in_tree(node: Node) -> bool:
    return is_instance_valid(node) and node.is_inside_tree()
```

Apply the same guard to `get_tree().current_scene` lookups made from deferred callbacks or per-frame code. `make_current` sets `SceneTree.current_scene` from the mounted root's `tree_entered` callback, before its `_ready()`, but sibling branches may still be parked.

### Keep `current_scene` handoff explicit

When `DSMountOptions.make_current` is `true`, the mount parent must be `SceneTree.root`. The mounted root becomes `current_scene` in its `tree_entered` callback, before `_ready()`, so game code that reads `get_tree().current_scene` in `_ready()` sees the new root.

The previous current scene is left in the tree and keeps processing by default. Two options:

- Keep `free_previous_scene = false` (default) when a boot shell owns an overlay, fade, or handoff animation, and free the shell yourself after a successful handoff. Never free the shell while the mount coroutine is still suspended.
- Set `free_previous_scene = true` to queue the previous current scene for deletion with `queue_free()` once the mount finishes and the mounted root is `current_scene` (on the sliced path, this happens after the attach/reveal loop completes, not immediately inside `tree_entered`). It requires `make_current = true`.

On mount failure, keep the shell alive so the failure stays visible instead of freeing it.

### Scripted containers and opt-in splitting

By default, scripted scene roots and scripted container nodes attach atomically with their children intact so `@onready` and child-dependent `_ready()` logic stay valid. The tradeoff is that a large scripted subtree enters the tree and runs its `_ready()` cascade in one native `add_child()` call, which can still cause a single-frame spike even on the sliced path.

If a scripted subtree is too large to attach in one frame, `DSMountOptions.slice_scripted_containers = true` lets the slicer split scripted containers across attach ticks. Only enable it when the scene's scripts cooperate:

- Do not assume children exist in `_ready()` or `@onready`; guard child lookups or defer wiring until `DSGD.mount_scene_async()` returns.
- Initialize child-dependent state from the caller or a readiness signal after the mount handoff.
- Check logs for `Node not found` errors during `_ready()` cascades after enabling it.

The first scripted container split emits a once-per-process warning naming the container and reminding you of this contract. If the scene's scripts are not written for deferred children, leave `slice_scripted_containers` disabled so the subtree stays atomic.

### Reveal and visibility

With `staged_reveal = true`, every parked `Node3D`/`CanvasItem` branch where recursion stopped stays hidden until the reveal phase advances (this includes containers stopped at `max_slice_depth` and scripted containers when `slice_scripted_containers = false`). If the scene root itself is scripted and `slice_scripted_containers = false`, no branches are parked or hidden at all. Logic that inspects visibility or depends on visible nodes should wait until `DSGD.mount_scene_async()` returns. If a scene does not need capped reveal, leave `staged_reveal = false`.

## 3. Mount Options Quick Reference

| Option | Default | Notes |
| --- | --- | --- |
| `budget_usec` | `4000` | Per-tick time budget. `0` disables the time limit per tick; with `staged_reveal = true`, Phase 2 to Phase 3 still forces a frame boundary and `max_reveals_per_tick` still caps each reveal tick. |
| `staged_reveal` | `false` | Progressive visibility reveal during sliced attach; ignored by synchronous fallback. |
| `max_slice_depth` | `4` | Clamped to 1..32. Controls how deeply container recursion descends when parking branches (scriptless containers by default, plus scripted containers when `slice_scripted_containers = true`). |
| `max_reveals_per_tick` | `2` | `0` removes the count cap for reveal ticks. |
| `warm_pso` | `false` | Runs PSO warming before mounting. |
| `make_current` | `false` | Requires `SceneTree.root` as mount parent; retargets before `_ready()`. |
| `free_previous_scene` | `false` | Requires `make_current = true`; calls `queue_free()` on the previous current scene after the mount finishes with the new root set as `current_scene`. |
| `slice_scripted_containers` | `false` | Opt-in split of scripted containers. First split emits a once-per-process warning; scripts must tolerate children entering in later ticks. Leave disabled for unaudited scenes. |

Options passed to `DSGD.mount_scene_async()` are resolved into a detached, clamped copy, so mutating the object after the call starts cannot affect the in-flight mount.

## 4. Testing Checklist

- Exercise the sliced path with a tiny budget (for example `200` usec) so attach spans multiple frames, and assert the mount completes with every branch attached.
- Exercise the synchronous fallback path (a scene below 32 nodes, or the unsliced path for your scene) and confirm both behave the same.
- Add a fixture where one branch's `_ready()` schedules `call_deferred()` to read a value assigned by a sibling branch, and verify the guard or handoff prevents null-reference errors.
- Verify `get_tree().current_scene` lookups in `_ready()` and that adding a child to `current_scene` parents under the mounted root.
- Run the full flow in a windowed D3D12 build, and inspect logs for `SCRIPT ERROR`, `Parse Error`, access violations, and leak lines.
- Check shell lifecycle on success and failure: the shell must survive a failed mount and free itself only after a successful handoff when `free_previous_scene` is `false`.
- If enabling `slice_scripted_containers`, verify scripted containers do not emit `Node not found` errors during `_ready()` cascades and that the once-per-process split warning appears as expected.

## 5. Migration Checklist

- Search for `call_deferred` calls made from `_ready()` and check whether their targets assume sibling branches exist.
- Search `_process()` and `_physics_process()` for direct game-defined shared state, singleton, or sibling node dereferences.
- Audit branches whose `_ready()` assigns globals or cross-branch references.
- Decide whether the caller starts gameplay after `await DSGD.mount_scene_async()` or uses a readiness signal.
- Choose `make_current` and `free_previous_scene` behavior and define who frees the shell and previous scene.
- Keep `slice_scripted_containers = false` unless the scripted subtrees are audited for deferred child attachment.
- Run the sliced and fallback paths under windowed D3D12 and compare logs.

## Related Documentation

- [Runtime Streaming, Prewarm & Caching](runtime-streaming-and-prewarm.md)
- [DSGD Facade Guide](dsgd-facade-guide.md)
- [`DSGD.mount_scene_async()`](../project/addons/directstorage_accelerator/scripts/dsgd.gd)
- [`DSSceneSlicer` class reference](../project/addons/directstorage_accelerator/doc_classes/DSSceneSlicer.xml)
