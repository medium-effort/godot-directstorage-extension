extends GutTest

## Regression for the slice gate in [DSGD].
##
## A scene whose root is thin but whose content lives in instanced sub-scenes
## must be measured by the nodes it actually instantiates, not by
## [method SceneState.get_node_count], which reports each instance as a single
## node. Before the recursive count, a 7-node root holding six 8-node sub-scenes
## (55 nodes in total) never reached [constant DSGD.SLICE_NODE_THRESHOLD] and
## was instantiated synchronously in a single frame.

const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const TMP_DIR := "user://gut_tmp_ds_slice_gate/"
const BRANCH_PATH := TMP_DIR + "branch.tscn"
const BRANCH_NODES := 8
const BRANCH_COUNT := 6
## Budget small enough that the sliced path cannot finish inside one tick, so a
## synchronous fallback is distinguishable from frame-budgeted instantiation.
const SLICE_PROBE_BUDGET_USEC := 200


func before_each() -> void:
	Helpers.ensure_clean_dir(TMP_DIR)


func after_each() -> void:
	Helpers.rm_dir_recursive(TMP_DIR)


## Saves the sub-scene to disk before returning it: only a [PackedScene] with a
## resource path is recorded as a [code]node_instance[/code] when the parent is
## packed, which is the shape a real project or exported game has.
func _make_branch(node_count: int) -> PackedScene:
	var root := Node.new()
	root.name = "Branch"
	for i in range(node_count - 1):
		var child := Node.new()
		child.name = "N%d" % i
		root.add_child(child)
		child.owner = root
	var packed := PackedScene.new()
	packed.pack(root)
	root.free()
	assert_eq(ResourceSaver.save(packed, BRANCH_PATH), OK, "branch fixture must save")
	return load(BRANCH_PATH) as PackedScene


func _make_thin_root(branch_nodes: int = BRANCH_NODES, branch_count: int = BRANCH_COUNT) -> PackedScene:
	var branch := _make_branch(branch_nodes)
	var root := Node.new()
	root.name = "ThinRoot"
	for i in range(branch_count):
		var instanced: Node = branch.instantiate()
		instanced.name = "Branch%d" % i
		root.add_child(instanced)
		instanced.owner = root
	var packed := PackedScene.new()
	packed.pack(root)
	root.free()
	return packed


func test_raw_state_count_undersells_thin_root() -> void:
	var packed := _make_thin_root()
	var state: SceneState = packed.get_state()
	var state_nodes := state.get_node_count()
	assert_eq(state_nodes, BRANCH_COUNT + 1, "state must hold the root plus one entry per instanced sub-scene")
	assert_lt(state_nodes, DSGD.SLICE_NODE_THRESHOLD, "raw state count must look small enough to skip slicing")


func test_recursive_state_count_reaches_slice_threshold() -> void:
	var packed := _make_thin_root()
	var state: SceneState = packed.get_state()
	var expected := (BRANCH_COUNT + 1) + BRANCH_COUNT * BRANCH_NODES
	assert_eq(DSGD._count_state_nodes_bounded(state, 4096), expected, "recursive count must include every node of each instanced sub-scene")
	assert_gte(DSGD._count_state_nodes_bounded(state, DSGD.SLICE_NODE_THRESHOLD), DSGD.SLICE_NODE_THRESHOLD, "a thin root with heavy sub-scenes must reach the slice threshold")


func test_recursive_state_count_stops_at_the_bound() -> void:
	var packed := _make_thin_root()
	var state: SceneState = packed.get_state()
	var bounded := DSGD._count_state_nodes_bounded(state, 10)
	assert_gte(bounded, 10, "the bound must be reached")
	assert_lt(bounded, (BRANCH_COUNT + 1) + BRANCH_COUNT * BRANCH_NODES, "counting must stop early instead of walking the whole graph")


func test_flat_scene_counts_only_its_own_nodes() -> void:
	var branch := _make_branch(BRANCH_NODES)
	var state: SceneState = branch.get_state()
	assert_eq(DSGD._count_state_nodes_bounded(state, 4096), BRANCH_NODES, "a scene without instanced sub-scenes keeps its raw node count")
	assert_eq(DSGD._count_state_nodes_bounded(state, 4096), state.get_node_count(), "flat counts must agree with the SceneState")


## The wiring guard: the gate itself, not just the helper. A thin root with heavy
## instanced sub-scenes must be sliced across frames; if the gate falls back to
## [method SceneState.get_node_count] the whole scene appears in one frame and
## [code]frames[/code] stays 0.
func test_mount_of_thin_root_yields_frames() -> void:
	var packed := _make_thin_root(200, BRANCH_COUNT)
	var parent := Node.new()
	parent.name = "MountParent"
	add_child_autofree(parent)
	var out := {"done": false, "node": null}
	_run_mount(packed, parent, out)
	var frames := 0
	while not bool(out["done"]) and frames < 2000:
		frames += 1
		await get_tree().process_frame
	assert_true(bool(out["done"]), "mount must complete")
	var mounted: Node = out["node"]
	assert_not_null(mounted, "thin root must mount")
	assert_gt(frames, 0, "a thin root with heavy instanced sub-scenes must be sliced across frames, not instantiated synchronously")
	assert_eq(mounted.get_child_count(), BRANCH_COUNT, "every instanced sub-scene must be attached")


func _run_mount(packed: PackedScene, parent: Node, out: Dictionary) -> void:
	var options := DSMountOptions.new()
	options.budget_usec = SLICE_PROBE_BUDGET_USEC
	out["node"] = await DSGD.mount_scene_async(parent, packed, options)
	out["done"] = true
