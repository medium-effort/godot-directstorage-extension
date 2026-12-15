extends GutTest

## DGWK-FIX-02: DSGD.mount_scene_async must make the mounted root the tree's
## current_scene before its _ready runs when DSMountOptions.make_current is set,
## for both the fallback and the sliced path, and keep the previous current
## scene otherwise.

const PROBE := preload("res://tests/fixtures/scene_current_probe.gd")

var _old_current: Node = null
var _mounted: Node = null
var _extra_nodes: Array[Node] = []


func before_each() -> void:
	_old_current = get_tree().current_scene


func after_each() -> void:
	if is_instance_valid(_mounted):
		_mounted.queue_free()
		_mounted = null
	_restore_current()
	for node in _extra_nodes:
		if is_instance_valid(node):
			node.queue_free()
	_extra_nodes.clear()


func _restore_current() -> void:
	var tree := get_tree()
	if is_instance_valid(_old_current) and _old_current.is_inside_tree() and _old_current.get_parent() == tree.root:
		tree.current_scene = _old_current
	elif tree.current_scene != _old_current:
		tree.current_scene = null


func _make_scene(child_count: int) -> PackedScene:
	var root := Node.new()
	root.name = "ProbeRoot"
	root.set_script(PROBE)
	var marker := Node.new()
	marker.name = "Marker"
	root.add_child(marker)
	marker.owner = root
	for i in child_count:
		var child := Node.new()
		child.name = "Child%02d" % i
		root.add_child(child)
		child.owner = root
	var packed := PackedScene.new()
	assert_eq(packed.pack(root), OK)
	root.free()
	return packed


func _current_options() -> DSMountOptions:
	var options := DSMountOptions.new()
	options.make_current = true
	return options


func _set_disposable_current() -> Node:
	var previous := Node.new()
	previous.name = "DisposableCurrent"
	get_tree().root.add_child(previous)
	get_tree().current_scene = previous
	_extra_nodes.append(previous)
	return previous


func test_small_scene_fallback_becomes_current_before_ready() -> void:
	var packed := _make_scene(0)
	var options := _current_options()
	_mounted = await DSGD.mount_scene_async(get_tree().root, packed, options)
	assert_not_null(_mounted)
	assert_true(bool(_mounted.get("ready_saw_current")), "_ready must see the mounted root as current_scene")
	assert_eq(get_tree().current_scene, _mounted)
	assert_ne(get_tree().current_scene, _old_current, "the previous current scene must no longer be current")
	assert_true(options.make_current, "the facade must not mutate the caller's options")
	var probe := Node.new()
	get_tree().current_scene.add_child(probe)
	assert_eq(probe.get_parent(), _mounted, "current_scene.add_child must parent into the mounted scene")
	probe.queue_free()


func test_default_options_keep_previous_current() -> void:
	var packed := _make_scene(0)
	_mounted = await DSGD.mount_scene_async(get_tree().root, packed)
	assert_not_null(_mounted)
	assert_false(bool(_mounted.get("ready_saw_current")))
	assert_eq(get_tree().current_scene, _old_current)


func test_sliced_scene_becomes_current_before_ready() -> void:
	var packed := _make_scene(40)
	assert_gt(packed.get_state().get_node_count(), DSGD.SLICE_NODE_THRESHOLD)
	_mounted = await DSGD.mount_scene_async(get_tree().root, packed, _current_options())
	assert_not_null(_mounted)
	assert_true(bool(_mounted.get("ready_saw_current")))
	assert_eq(get_tree().current_scene, _mounted)
	assert_ne(get_tree().current_scene, _old_current, "the previous current scene must no longer be current")
	assert_not_null(_mounted.get_node_or_null("Marker"))


func test_wrong_parent_keeps_previous_current() -> void:
	var previous := _set_disposable_current()
	var packed := _make_scene(0)
	var holder := Node.new()
	holder.name = "MountHolder"
	get_tree().root.add_child(holder)
	var options := _current_options()
	options.free_previous_scene = true
	_mounted = await DSGD.mount_scene_async(holder, packed, options)
	assert_not_null(_mounted)
	assert_false(bool(_mounted.get("ready_saw_current")))
	assert_eq(get_tree().current_scene, previous)
	assert_false(previous.is_queued_for_deletion(), "a non-root parent must not free the previous current scene")
	holder.queue_free()


func test_fallback_free_previous_scene_frees_old_current() -> void:
	var previous := _set_disposable_current()
	var options := _current_options()
	options.free_previous_scene = true
	_mounted = await DSGD.mount_scene_async(get_tree().root, _make_scene(0), options)
	assert_not_null(_mounted)
	assert_eq(get_tree().current_scene, _mounted)
	assert_true(previous.is_queued_for_deletion(), "free_previous_scene must queue_free the previous current scene")
	await get_tree().process_frame
	await get_tree().process_frame
	assert_false(is_instance_valid(previous))


func test_sliced_free_previous_scene_frees_old_current() -> void:
	var previous := _set_disposable_current()
	var packed := _make_scene(40)
	assert_gt(packed.get_state().get_node_count(), DSGD.SLICE_NODE_THRESHOLD)
	var options := _current_options()
	options.free_previous_scene = true
	_mounted = await DSGD.mount_scene_async(get_tree().root, packed, options)
	assert_not_null(_mounted)
	assert_eq(get_tree().current_scene, _mounted)
	assert_true(previous.is_queued_for_deletion(), "free_previous_scene must queue_free the previous current scene")
	await get_tree().process_frame
	await get_tree().process_frame
	assert_false(is_instance_valid(previous))


func test_free_previous_scene_without_make_current_keeps_previous() -> void:
	var previous := _set_disposable_current()
	var options := DSMountOptions.new()
	options.free_previous_scene = true
	_mounted = await DSGD.mount_scene_async(get_tree().root, _make_scene(0), options)
	assert_not_null(_mounted)
	assert_eq(get_tree().current_scene, previous)
	await get_tree().process_frame
	await get_tree().process_frame
	assert_true(is_instance_valid(previous))
