extends Node

## Records whether _ready observed this node as the tree's current scene.
## The mount test asserts this, so the retarget has to happen before _ready,
## not after mount_scene_async returns.

var ready_saw_current := false


func _ready() -> void:
	var tree := get_tree()
	ready_saw_current = tree != null and tree.current_scene == self
