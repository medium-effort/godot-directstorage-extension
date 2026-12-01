extends SceneTree

## Headless single-scene load validator for tools/check_scenes.py.
##
## Invoked as:
##   godot --path <project> --headless --script <absolute path to this file> -- res://foo.tscn
##
## The Python wrapper judges the load by Godot's output, not by this exit code:
## ResourceLoader.load() returns a non-null PackedScene and Godot exits 0 even
## when an ext_resource in the scene is missing.

func _init() -> void:
	var args := OS.get_cmdline_user_args()
	if args.is_empty():
		printerr("[check_scenes] no scene argument")
		quit(2)
		return

	var path: String = args[0]
	var scene := ResourceLoader.load(path, "PackedScene", ResourceLoader.CACHE_MODE_IGNORE)
	if scene == null:
		printerr("[check_scenes] null load: %s" % path)
		quit(1)
		return

	print("[check_scenes] loaded %s" % path)
	quit(0)
