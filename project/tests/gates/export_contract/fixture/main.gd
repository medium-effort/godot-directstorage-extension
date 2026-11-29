extends Node

## Fixture entry scene for the export-contract gate.
##
## It reports the facts the gate cannot read from outside the shipped player:
## how the command line arrived, which display server the run used, whether the
## PCK key entry is readable (and at what size), and whether the texture payloads
## are still resolvable from the PCK. The autoload boot verdict runs before this
## scene, so a failure verdict has already been printed when this line appears.
##
## One line, one boot. The process quits after a single frame so a successful
## case never waits for a window.


func _ready() -> void:
	var key_path := "res://.dspkg/toc.key"
	var key_size := -1
	if FileAccess.file_exists(key_path):
		key_size = FileAccess.get_file_as_bytes(key_path).size()
	var user_args := ", ".join(OS.get_cmdline_user_args())
	print("DSPKG_PROBE display=%s args=%d user_args=[%s] toc_key=%d payload_used=%s payload_unused=%s" % [
		DisplayServer.get_name(),
		OS.get_cmdline_args().size(),
		user_args,
		key_size,
		str(FileAccess.file_exists("res://assets/used.dstex")),
		str(FileAccess.file_exists("res://assets/unused.dstex")),
	])
	# Opt-in second probe for the layered export case. Kept off by default so
	# the 24 existing cases keep their single-line probe grammar unchanged.
	if user_args.contains("--dspkg-layered-probe") and ClassDB.class_exists("DSPkg") and FileAccess.file_exists("res://textures.dspkg"):
		var pkg = ClassDB.instantiate("DSPkg")
		if pkg != null and pkg.has_method("open") and pkg.call("open", "res://textures.dspkg") == OK:
			var info = pkg.call("get_entry_info", "res://assets/layered.dstex")
			if info is Dictionary and not info.is_empty():
				print("DSPKG_LAYERED_PROBE version=%d depth=%d texture_type=%d caps=%d subresources=%d payload_layered=%s" % [
					int(info.get("format_version", 0)),
					int(info.get("depth_or_layers", 1)),
					int(info.get("texture_type", 0)),
					int(info.get("capabilities", 0)),
					int(info.get("subresource_count", 0)),
					str(FileAccess.file_exists("res://assets/layered.dstex")),
				])
			else:
				print("DSPKG_LAYERED_PROBE entry_missing=1")
		else:
			print("DSPKG_LAYERED_PROBE open_failed=1")
	await get_tree().process_frame
	get_tree().quit(0)
