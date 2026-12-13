extends GutTest

## Regression for scene-local animation graphs in the sliced path.
##
## An AnimationNodeStateMachine .tres marked resource_local_to_scene, shared by
## instanced scenes, must be copied per slice. The slicer used to re-apply
## "states/<name>/node" through AnimationNodeStateMachine::add_node, which
## refuses a name that already exists: the duplicate kept pointing at the shared
## original and the engine logged one "Condition states.has(p_name) is true"
## error per instance (41 of them on the DOGWALK boot path).

const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const TMP_DIR := "user://gut_tmp_slicer_local/"
const SM_PATH := TMP_DIR + "bird_sm.tres"
const BIRD_PATH := TMP_DIR + "bird.tscn"
const WORLD_PATH := TMP_DIR + "world.tscn"
const BIRD_COUNT := 4
const FILLER_COUNT := 40
const SLICE_BUDGET_USEC := 0
const SOURCE_STATE := "states/Idle Loops/node"


func before_each() -> void:
	Helpers.ensure_clean_dir(TMP_DIR)


func after_each() -> void:
	Helpers.rm_dir_recursive(TMP_DIR)


func _save_machine() -> Resource:
	var sm := AnimationNodeStateMachine.new()
	for state_name in ["Idle Loops", "Fly Away"]:
		var anim := AnimationNodeAnimation.new()
		anim.animation = "idle"
		sm.add_node(state_name, anim, Vector2.ZERO)
	# One state is itself scene-local, which is what forces the slicer to remap
	# the duplicate's "states/<name>/node" property.
	var local_state: AnimationNode = sm.get(SOURCE_STATE)
	assert_not_null(local_state, "fixture state must exist")
	local_state.resource_local_to_scene = true
	sm.resource_local_to_scene = true
	assert_eq(ResourceSaver.save(sm, SM_PATH), OK, "state machine fixture must save")
	return load(SM_PATH)


func _build_world() -> PackedScene:
	var sm: AnimationNodeStateMachine = _save_machine()
	var bird := Node3D.new()
	bird.name = "Bird"
	var player := AnimationPlayer.new()
	player.name = "AnimationPlayer"
	var lib := AnimationLibrary.new()
	var anim := Animation.new()
	anim.length = 1.0
	lib.add_animation("idle", anim)
	player.add_animation_library("", lib)
	bird.add_child(player)
	player.owner = bird
	var tree := AnimationTree.new()
	tree.name = "AnimationTree"
	tree.tree_root = sm
	tree.anim_player = NodePath("../AnimationPlayer")
	bird.add_child(tree)
	tree.owner = bird
	var bird_packed := PackedScene.new()
	bird_packed.pack(bird)
	bird.free()
	assert_eq(ResourceSaver.save(bird_packed, BIRD_PATH), OK, "bird fixture must save")
	var bird_scene: PackedScene = load(BIRD_PATH)

	var world := Node3D.new()
	world.name = "World"
	for i in range(FILLER_COUNT):
		var filler := Node3D.new()
		filler.name = "F%d" % i
		world.add_child(filler)
		filler.owner = world
	for i in range(BIRD_COUNT):
		var inst: Node = bird_scene.instantiate()
		inst.name = "Bird%d" % i
		world.add_child(inst)
		inst.owner = world
	var world_packed := PackedScene.new()
	world_packed.pack(world)
	world.free()
	assert_eq(ResourceSaver.save(world_packed, WORLD_PATH), OK, "world fixture must save")
	return load(WORLD_PATH)


func _assert_local_graph(p_root: Node, p_source: Resource) -> void:
	var source_state: Variant = p_source.get(SOURCE_STATE)
	var checked := 0
	for child in p_root.get_children():
		if not String(child.name).begins_with("Bird"):
			continue
		var tree: AnimationTree = child.get_node_or_null("AnimationTree")
		assert_not_null(tree, "bird must carry an AnimationTree")
		var root_res: Resource = tree.tree_root
		assert_not_null(root_res, "bird must keep a state machine")
		assert_ne(root_res, p_source, "each instance must own its state machine copy")
		assert_ne(root_res.get(SOURCE_STATE), source_state, "each instance must own its scene-local state node")
		checked += 1
	assert_eq(checked, BIRD_COUNT, "every bird instance must be checked")


func test_sliced_instantiate_keeps_scene_local_state_machine_per_instance() -> void:
	var world := _build_world()
	var state: SceneState = world.get_state()
	assert_gte(DSGD._count_state_nodes_bounded(state, 4096), DSGD.SLICE_NODE_THRESHOLD, "fixture must take the sliced path")
	var root: Node = await DSGD.instantiate_packed_scene_async(world, PackedScene.GEN_EDIT_STATE_DISABLED, SLICE_BUDGET_USEC)
	assert_not_null(root, "sliced instantiate must return a root")
	_assert_local_graph(root, load(SM_PATH))
	root.free()


func test_native_instantiate_control_keeps_scene_local_state_machine_per_instance() -> void:
	var world := _build_world()
	var root: Node = world.instantiate()
	assert_not_null(root, "native instantiate must return a root")
	_assert_local_graph(root, load(SM_PATH))
	root.free()
