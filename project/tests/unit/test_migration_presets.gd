extends GutTest

const CORE = preload("res://addons/directstorage_accelerator/tools/ds_migration_core.gd")
const IMPORTER = preload("res://addons/directstorage_accelerator/scripts/ds_importer.gd")
const DIALOG_SCENE = preload("res://addons/directstorage_accelerator/tools/ds_migration_dialog.tscn")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const TMP_DIR := "res://gut_tmp_migration_presets"
const SRC := TMP_DIR + "/hero.png"
const IMPORT := SRC + ".import"
const CTEX := TMP_DIR + "/hero.ctex"
const UID := "uid://ds_preset_test_hero_1234"

const FORMAT_DXT1 := 17


func before_each() -> void:
	Helpers.ensure_clean_dir(TMP_DIR)
	_clear_footprint_cache()


func after_each() -> void:
	Helpers.rm_dir_recursive(TMP_DIR)
	_clear_footprint_cache()


func _clear_footprint_cache() -> void:
	var abs := ProjectSettings.globalize_path(CORE.FOOTPRINT_CACHE_PATH)
	if FileAccess.file_exists(abs):
		DirAccess.remove_absolute(abs)


func _write_bytes(path: String, data: PackedByteArray) -> void:
	var f := FileAccess.open(path, FileAccess.WRITE)
	assert_not_null(f)
	f.store_buffer(data)
	assert_eq(f.get_error(), OK)
	f.close()


func _write_text(path: String, text: String) -> void:
	_write_bytes(path, text.to_utf8_buffer())


func _read_footprint_cache() -> Dictionary:
	var f := FileAccess.open(CORE.FOOTPRINT_CACHE_PATH, FileAccess.READ)
	if f == null:
		return {}
	var text := f.get_as_text()
	f.close()
	var parsed: Variant = JSON.parse_string(text)
	if parsed is Dictionary:
		return parsed as Dictionary
	return {}


## Minimal GST2 container: 36-byte file header plus 16-byte image header.
func _write_fake_ctex(width: int, height: int, extra_mips: int, format: int) -> void:
	var data := PackedByteArray()
	data.resize(52)
	data[0] = 0x47 # G
	data[1] = 0x53 # S
	data[2] = 0x54 # T
	data[3] = 0x32 # 2
	data.encode_u32(4, 1) # format version
	data.encode_u32(8, width)
	data.encode_u32(12, height)
	data.encode_u32(36, 0) # embedded data format
	data.encode_u16(40, width)
	data.encode_u16(42, height)
	data.encode_u32(44, extra_mips)
	data.encode_u32(48, format)
	_write_bytes(CTEX, data)


func _write_import_sidecar() -> void:
	_write_text(IMPORT, (
		"[remap]\n\n"
		+ "importer=\"texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"%s\"\n" % UID
		+ "path=\"%s\"\n\n" % CTEX
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % SRC
		+ "dest_files=[\"%s\"]\n\n" % CTEX
		+ "[params]\n\n"
		+ "compress/mode=2\n"
		+ "compress/high_quality=false\n"
	))


func _entry(plan: Array[Dictionary], source: String) -> Dictionary:
	for entry in plan:
		if str(entry.get("source", "")) == source:
			return entry
	return {}


func _file_item_for(dialog: Window, source: String) -> TreeItem:
	for item in dialog._file_items:
		var meta: Dictionary = item.get_metadata(0)
		var entry: Dictionary = meta.get("entry", {})
		if str(entry.get("source", "")) == source:
			return item
	return null


func _synthetic_entry(source: String, eligible: bool, bytes: int) -> Dictionary:
	return {
		"source": source,
		"mode": "adopt" if eligible else "skip",
		"eligible": eligible,
		"reason": "VRAM Compressed (S3TC) -> DirectStorage VRAM Compressed",
		"estimated_bytes": bytes,
		"mapped_params": {},
	}


func _lossless_entry(source: String, bytes: int, is_normal: bool = false) -> Dictionary:
	return {
		"source": source,
		"mode": "skip",
		"base_mode": "skip",
		"eligible": false,
		"reason": "Small/medium Lossless (< 16 MiB) - better kept on .ctex (override via Action)",
		"reason_category": "lossless_skipped_only_lossy",
		"estimated_bytes": bytes,
		"mapped_params": {},
		"_lossless_params": {
			"compress/mode": "0",
			"compress/normal_map": "1" if is_normal else "0",
			"compress/channel_pack": "0",
		},
	}


func test_tier_boundaries() -> void:
	assert_eq(CORE.recommendation_tier(0), "SMALL")
	assert_eq(CORE.recommendation_tier(512 * 1024 - 1), "SMALL")
	assert_eq(CORE.recommendation_tier(512 * 1024), "MEDIUM")
	assert_eq(CORE.recommendation_tier(16 * 1024 * 1024 - 1), "MEDIUM")
	assert_eq(CORE.recommendation_tier(16 * 1024 * 1024), "LARGE")


func test_recommendation_notes_match_tiers() -> void:
	assert_true(CORE.recommendation_note(16 * 1024 * 1024).begins_with("Recommended ("))
	assert_true(CORE.recommendation_note(16 * 1024 * 1024).contains("benefits both load() and DSPreloader"))
	assert_true(CORE.recommendation_note(512 * 1024).begins_with("Migrate if using DSPreloader ("))
	assert_true(CORE.recommendation_note(0).begins_with("Keep .ctex ("))


func test_preset_auto_check_thresholds() -> void:
	assert_false(CORE.should_auto_check(16 * 1024 * 1024 - 1, CORE.PRESET_DROP_IN))
	assert_true(CORE.should_auto_check(16 * 1024 * 1024, CORE.PRESET_DROP_IN))
	assert_false(CORE.should_auto_check(512 * 1024 - 1, CORE.PRESET_SCENE_PREWARM))
	assert_true(CORE.should_auto_check(512 * 1024, CORE.PRESET_SCENE_PREWARM))
	assert_true(CORE.should_auto_check(0, CORE.PRESET_ALL_ELIGIBLE))


func test_scan_attaches_footprint_from_imported_ctex() -> void:
	_write_bytes(SRC, PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10]))
	_write_import_sidecar()
	_write_fake_ctex(64, 64, 6, FORMAT_DXT1)

	var plan: Array[Dictionary] = CORE.scan()
	var found := _entry(plan, SRC)
	assert_false(found.is_empty())
	assert_true(bool(found.get("eligible", false)))
	assert_eq(int(found.get("estimated_bytes", -1)), 2730)


func test_presets_apply_checks_and_keep_small_editable() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var plan: Array[Dictionary] = []
	plan.append(_synthetic_entry("res://a/large.png", true, 16 * 1024 * 1024))
	plan.append(_synthetic_entry("res://a/medium.png", true, 512 * 1024))
	plan.append(_synthetic_entry("res://a/small.png", true, 0))
	plan.append(_synthetic_entry("res://a/skipped.png", false, 0))
	dialog._plan = plan
	dialog._rebuild_tree()

	var large := _file_item_for(dialog, "res://a/large.png")
	var medium := _file_item_for(dialog, "res://a/medium.png")
	var small := _file_item_for(dialog, "res://a/small.png")
	assert_not_null(large)
	assert_not_null(medium)
	assert_not_null(small)

	# Default Drop-in: only the large eligible row is checked.
	assert_true(large.is_checked(0))
	assert_false(medium.is_checked(0))
	assert_false(small.is_checked(0))
	assert_true(small.is_editable(0))
	assert_eq(dialog._asset_tree.columns, 3)
	assert_eq(large.get_text(1), "16.0 MiB")
	assert_eq(medium.get_text(1), "512 KiB")
	dialog._asset_tree.set_selected(large, 0)
	dialog._on_asset_item_selected()
	assert_true(dialog._detail_title.text.contains("large.png"))
	assert_true(dialog._detail_body.text.contains("Recommended ("))

	dialog._on_preset_selected(CORE.PRESET_SCENE_PREWARM)
	assert_true(large.is_checked(0))
	assert_true(medium.is_checked(0))
	assert_false(small.is_checked(0))
	assert_true(small.is_editable(0))

	dialog._on_preset_selected(CORE.PRESET_ALL_ELIGIBLE)
	assert_true(large.is_checked(0))
	assert_true(medium.is_checked(0))
	assert_true(small.is_checked(0))

	# A manual override survives until the preset changes.
	dialog._on_preset_selected(CORE.PRESET_DROP_IN)
	small.set_checked(0, true)
	assert_true(small.is_checked(0))
	dialog._on_preset_selected(CORE.PRESET_SCENE_PREWARM)
	assert_false(small.is_checked(0))


func test_detail_panel_follows_selection() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var plan: Array[Dictionary] = []
	plan.append(_synthetic_entry("res://a/large.png", true, 16 * 1024 * 1024))
	plan.append(_synthetic_entry("res://a/small.png", true, 0))
	dialog._plan = plan
	dialog._rebuild_tree()

	dialog._on_asset_item_selected()
	assert_eq(dialog._detail_title.text, "No selection")

	var large := _file_item_for(dialog, "res://a/large.png")
	dialog._asset_tree.set_selected(large, 0)
	dialog._on_asset_item_selected()
	assert_true(dialog._detail_title.text.contains("large.png"))
	assert_true(dialog._detail_body.text.contains("Path: res://a/large.png"))
	assert_true(dialog._detail_body.text.contains("Recommendation: Recommended ("))

	var small := _file_item_for(dialog, "res://a/small.png")
	dialog._asset_tree.set_selected(small, 0)
	dialog._on_asset_item_selected()
	assert_true(dialog._detail_body.text.contains("Recommendation: Keep .ctex ("))


func test_hover_updates_details_only_after_debounce() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var plan: Array[Dictionary] = []
	plan.append(_synthetic_entry("res://a/large.png", true, 16 * 1024 * 1024))
	dialog._plan = plan
	dialog._rebuild_tree()
	var large := _file_item_for(dialog, "res://a/large.png")

	dialog._update_hover_detail(large, 0.0)
	assert_false(dialog._detail_title.text.contains("large.png"))
	dialog._update_hover_detail(large, 0.1)
	assert_false(dialog._detail_title.text.contains("large.png"))
	dialog._update_hover_detail(large, 0.1)
	assert_false(dialog._detail_title.text.contains("large.png"))
	dialog._update_hover_detail(large, 0.1)
	assert_true(dialog._detail_title.text.contains("large.png"))
	assert_true(dialog._detail_body.text.contains("Path: res://a/large.png"))
	assert_eq(dialog._asset_tree.get_selected(), large)
	# Reselecting the already selected row is a no-op.
	dialog._select_item_without_echo(large)
	assert_eq(dialog._asset_tree.get_selected(), large)
	assert_false(dialog._suppress_item_selected)
	assert_true(large.is_checked(0))


func test_footprint_cache_reuses_and_reconciles() -> void:
	_write_bytes(SRC, PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10]))
	_write_import_sidecar()
	_write_fake_ctex(64, 64, 6, FORMAT_DXT1)

	CORE.scan()
	assert_true(FileAccess.file_exists(CORE.FOOTPRINT_CACHE_PATH))
	var cache: Dictionary = _read_footprint_cache()
	var entries: Dictionary = cache.get("entries", {})
	assert_true(entries.has(SRC))
	var cached_entry: Dictionary = entries.get(SRC, {})
	assert_eq(int(cached_entry.get("estimated_bytes", -1)), 2730)

	# A sentinel with the same invalidation key must be reused on the next scan.
	cached_entry["estimated_bytes"] = 12345
	entries[SRC] = cached_entry
	cache["entries"] = entries
	_write_text(CORE.FOOTPRINT_CACHE_PATH, JSON.stringify(cache, "\t"))
	var plan: Array[Dictionary] = CORE.scan()
	assert_eq(int(_entry(plan, SRC).get("estimated_bytes", -1)), 12345)

	# Removing the source prunes its cache entry.
	Helpers.rm_dir_recursive(TMP_DIR)
	CORE.scan()
	var after: Dictionary = _read_footprint_cache()
	assert_false((after.get("entries", {}) as Dictionary).has(SRC))


func test_action_popup_freezes_hover_details() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var plan: Array[Dictionary] = []
	plan.append(_synthetic_entry("res://a/large.png", true, 16 * 1024 * 1024))
	dialog._plan = plan
	dialog._rebuild_tree()
	var large := _file_item_for(dialog, "res://a/large.png")
	dialog._update_detail_panel(large)
	assert_true(dialog._detail_title.text.contains("large.png"))

	dialog._action_popup.visible = true
	dialog._update_hover_detail(null, 1.0)
	assert_true(dialog._detail_title.text.contains("large.png"))
	dialog._action_popup.visible = false


func test_action_selection_blocks_hover_until_mouse_moves() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var plan: Array[Dictionary] = []
	plan.append(_synthetic_entry("res://a/large.png", true, 16 * 1024 * 1024))
	plan.append(_synthetic_entry("res://a/small.png", true, 0))
	dialog._plan = plan
	dialog._rebuild_tree()
	var large := _file_item_for(dialog, "res://a/large.png")
	var small := _file_item_for(dialog, "res://a/small.png")
	assert_not_null(large)
	assert_not_null(small)
	dialog._update_detail_panel(large)
	assert_true(dialog._detail_title.text.contains("large.png"))
	assert_eq(dialog._asset_tree.get_selected(), large)

	dialog._current_editing_item = large
	dialog._on_action_popup_id_pressed(CORE.ACTION_VRAM_COMPRESSED)
	assert_true(dialog._hover_selection_blocked)
	assert_true(dialog._detail_title.text.contains("large.png"))

	# Without mouse movement, hovering another row must not change selection/details.
	dialog._update_hover_detail(small, 0.0)
	dialog._update_hover_detail(small, 0.2)
	dialog._update_hover_detail(small, 0.2)
	assert_eq(dialog._asset_tree.get_selected(), large)
	assert_true(dialog._detail_title.text.contains("large.png"))

	# Synthetic/tiny motion at the same pointer position must not re-arm hover.
	dialog._hover_block_mouse_pos = Vector2(DisplayServer.mouse_get_position())
	dialog._on_tree_gui_input(InputEventMouseMotion.new())
	assert_true(dialog._hover_selection_blocked)
	dialog._update_hover_detail(small, 0.0)
	dialog._update_hover_detail(small, 0.2)
	dialog._update_hover_detail(small, 0.2)
	assert_eq(dialog._asset_tree.get_selected(), large)

	# Real pointer movement re-arms hover-to-select for subsequent dwell.
	dialog._hover_block_mouse_pos = Vector2(DisplayServer.mouse_get_position()) - Vector2(5.0, 0.0)
	dialog._on_tree_gui_input(InputEventMouseMotion.new())
	assert_false(dialog._hover_selection_blocked)
	dialog._update_hover_detail(small, 0.0)
	dialog._update_hover_detail(small, 0.2)
	dialog._update_hover_detail(small, 0.2)
	assert_eq(dialog._asset_tree.get_selected(), small)
	assert_true(dialog._detail_title.text.contains("small.png"))


func test_up_to_date_actions_keep_switch_and_revert() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var up_entry := {
		"source": "res://a/test.png",
		"mode": "up_to_date",
		"base_mode": "up_to_date",
		"eligible": false,
		"reason": "Already on DirectStorage Texture",
		"reason_category": "up_to_date",
		"estimated_bytes": 0,
		"uid": "uid://test_up_to_date",
		"mapped_params": {
			"compression/mode": "0",
			"compression/high_quality": "false",
			"compress/normal_map": "1",
			"compression/color_space": "0",
		},
	}
	var up_uncompressed := {
		"source": "res://a/uncompressed.png",
		"mode": "up_to_date",
		"base_mode": "up_to_date",
		"eligible": false,
		"reason": "Already on DirectStorage Texture",
		"reason_category": "up_to_date",
		"estimated_bytes": 0,
		"mapped_params": {
			"compression/mode": "1",
			"compression/high_quality": "false",
			"compress/normal_map": "0",
			"compression/color_space": "1",
		},
	}
	var plan: Array[Dictionary] = [up_entry, up_uncompressed]
	dialog._plan = plan
	dialog._rebuild_tree()

	var item := _file_item_for(dialog, "res://a/test.png")
	assert_not_null(item)
	assert_true(item.is_editable(2))
	assert_eq(item.get_text(2), "Keep DirectStorage Texture")
	dialog._update_detail_panel(item)
	assert_true(dialog._detail_body.text.contains("Status: Already using DirectStorage"))
	assert_true(dialog._detail_body.text.contains("Action: Keep DirectStorage Texture"))
	assert_true(dialog._detail_body.text.contains("DirectStorage format: VRAM Compressed (BC5)"))
	assert_true(dialog._detail_body.text.contains("Normal map: Enabled"))
	assert_true(dialog._detail_body.text.contains("Color space: Linear"))

	var uc_item := _file_item_for(dialog, "res://a/uncompressed.png")
	assert_not_null(uc_item)
	dialog._update_detail_panel(uc_item)
	assert_true(dialog._detail_body.text.contains("DirectStorage format: VRAM Uncompressed"))
	assert_true(dialog._detail_body.text.contains("Normal map: Disabled"))
	assert_true(dialog._detail_body.text.contains("Color space: sRGB"))

	# Without a backup covering the source, Revert is disabled and ignored.
	dialog._backup_sidecar_index = {}
	dialog._populate_action_popup(up_entry)
	assert_eq(dialog._action_popup.get_item_count(), 3)
	assert_eq(dialog._action_popup.get_item_text(0), "Keep DirectStorage Texture")
	assert_eq(dialog._action_popup.get_item_text(1), "Switch to VRAM Uncompressed")
	assert_true(dialog._action_popup.get_item_text(2).begins_with("Revert to Texture2D"))
	assert_true(dialog._action_popup.is_item_disabled(2))
	dialog._handle_action_selected(item, up_entry, CORE.ACTION_REVERT_TEXTURE2D)
	assert_eq(str(up_entry.get("mode", "")), "up_to_date")
	assert_false(bool(up_entry.get("eligible", true)))

	# Switch compressed -> uncompressed preserves normal-map/color-space settings.
	dialog._handle_action_selected(item, up_entry, CORE.ACTION_VRAM_UNCOMPRESSED)
	assert_true(bool(up_entry.get("eligible", false)))
	assert_eq(str(up_entry.get("mode", "")), "upgrade")
	var mapped: Dictionary = up_entry.get("mapped_params", {})
	assert_eq(str(mapped.get("compression/mode", "")), "1")
	assert_eq(str(mapped.get("compression/high_quality", "")), "false")
	assert_eq(str(mapped.get("compress/normal_map", "")), "1")
	assert_eq(str(mapped.get("compression/color_space", "")), "0")
	assert_eq(item.get_text(2), "Switch to VRAM Uncompressed")
	assert_true(item.is_checked(0))
	dialog._update_detail_panel(item)
	assert_true(dialog._detail_body.text.contains("Action: Switch to VRAM Uncompressed"))
	assert_true(dialog._detail_body.text.contains("DirectStorage format: VRAM Uncompressed"))

	# Keep resets an override back to the original up-to-date state.
	dialog._handle_action_selected(item, up_entry, CORE.ACTION_KEEP_DIRECTSTORAGE)
	assert_false(bool(up_entry.get("eligible", true)))
	assert_eq(str(up_entry.get("mode", "")), "up_to_date")
	assert_eq(str((up_entry.get("mapped_params", {}) as Dictionary).get("compression/mode", "")), "0")
	assert_eq(item.get_text(2), "Keep DirectStorage Texture")
	assert_false(item.is_checked(0))
	dialog._update_detail_panel(item)
	assert_true(dialog._detail_body.text.contains("DirectStorage format: VRAM Compressed (BC5)"))

	# An uncompressed row gets the compressed switch option.
	dialog._populate_action_popup(up_uncompressed)
	assert_eq(dialog._action_popup.get_item_text(1), "Switch to VRAM Compressed")
	dialog._handle_action_selected(uc_item, up_uncompressed, CORE.ACTION_VRAM_COMPRESSED)
	assert_eq(
		str((up_uncompressed.get("mapped_params", {}) as Dictionary).get("compression/mode", "")),
		"0"
	)
	assert_eq(uc_item.get_text(2), "Switch to VRAM Compressed")

	# With a matching backup sidecar, Revert becomes available and configures the row.
	dialog._backup_sidecar_index = {
		"res://a/test.png": {
			"zip_res_path": "res://.dsgd_migration_backup/backup_test.zip",
			"zip_entry": "imports/0001.import",
			"uid": "uid://test_up_to_date",
			"source_sha256": "test_sha",
			"importer": "texture",
			"importer_version": 5,
		},
	}
	dialog._populate_action_popup(up_entry)
	assert_eq(dialog._action_popup.get_item_count(), 3)
	assert_eq(dialog._action_popup.get_item_text(2), "Revert to Texture2D")
	assert_false(dialog._action_popup.is_item_disabled(2))
	dialog._handle_action_selected(item, up_entry, CORE.ACTION_REVERT_TEXTURE2D)
	assert_true(bool(up_entry.get("eligible", false)))
	assert_eq(str(up_entry.get("mode", "")), "revert")
	assert_eq(str(up_entry.get("target_importer", "")), "texture")
	assert_eq(str(up_entry.get("revert_zip_entry", "")), "imports/0001.import")
	assert_eq(item.get_text(2), "Revert to Texture2D")
	dialog._update_detail_panel(item)
	assert_true(dialog._detail_body.text.contains("Action: Revert to Texture2D"))
	assert_true(dialog._detail_body.text.contains("After action: Godot Texture2D importer"))


func test_large_lossless_promoted_to_uncompressed() -> void:
	var small_res: Array = CORE.map_texture_params({"compress/mode": "0"}, 16 * 1024 * 1024 - 1)
	assert_false(bool(small_res[2]))
	assert_true(str(small_res[1]).contains("Small/medium Lossless"))

	var large_res: Array = CORE.map_texture_params({"compress/mode": "0"}, 16 * 1024 * 1024)
	assert_true(bool(large_res[2]))
	assert_eq((large_res[0] as Dictionary).get("compression/mode"), "1")

	# End-to-end scan(): 2048x2048 RGBA8 (format 5) = 16 MiB, compress/mode=0 -> promoted.
	_write_bytes(SRC, PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10]))
	_write_text(IMPORT, (
		"[remap]\n\n"
		+ "importer=\"texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"%s\"\n" % UID
		+ "path=\"%s\"\n\n" % CTEX
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % SRC
		+ "dest_files=[\"%s\"]\n\n" % CTEX
		+ "[params]\n\n"
		+ "compress/mode=0\n"
	))
	_write_fake_ctex(2048, 2048, 0, 5)
	var plan: Array[Dictionary] = CORE.scan()
	var found := _entry(plan, SRC)
	assert_false(found.is_empty())
	assert_true(bool(found.get("eligible", false)))
	assert_eq(str(found.get("mode", "")), "adopt")
	assert_eq((found.get("mapped_params", {}) as Dictionary).get("compression/mode"), "1")
	assert_true(found.has("_lossless_params"))
	# Large Lossless stays VRAM Uncompressed under every lossless policy.
	var lossy_plan := CORE.resolve_plan_for_policy(plan, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY)
	var lossy_found := _entry(lossy_plan, SRC)
	assert_true(bool(lossy_found.get("eligible", false)))
	assert_eq(str((lossy_found.get("mapped_params", {}) as Dictionary).get("compression/mode", "")), "1")


func test_lossless_policy_mapping_and_resolution() -> void:
	assert_eq(CORE.DEFAULT_LOSSLESS_POLICY, CORE.LOSSLESS_POLICY_ONLY_LOSSY)
	assert_eq(CORE.lossless_policy_name(CORE.LOSSLESS_POLICY_ONLY_LOSSY), "only_lossy")
	assert_eq(CORE.lossless_policy_name(CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS), "migrate_lossless")
	assert_eq(CORE.lossless_policy_name(CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY), "lossless_to_lossy")
	assert_true(CORE.is_ui_asset_path("res://UI/button.png"))
	assert_true(CORE.is_ui_asset_path("res://art/gui/icon.png"))
	assert_true(CORE.is_ui_asset_path("res://assets/textures/menu/user_interface/loading_bg.png"))
	assert_true(CORE.is_ui_asset_path("res://assets/textures/menu/drop_down_bg.png"))
	assert_true(CORE.is_ui_asset_path("res://icon_launcher.png"))
	assert_true(CORE.is_ui_asset_path("res://icon-32.png"))
	assert_false(CORE.is_ui_asset_path("res://assets/outro/outro_images.png"))
	assert_false(CORE.is_ui_asset_path("res://assets/props/iconography/hero.png"))
	assert_false(CORE.is_ui_asset_path("res://build/texture.png"))
	assert_false(CORE.is_ui_asset_path("res://art/hero.png"))

	var params := {"compress/mode": "0", "compress/normal_map": "1"}
	var medium_bytes := 6 * 1024 * 1024
	var skipped: Array = CORE.map_texture_params(
		params, medium_bytes, CORE.LOSSLESS_POLICY_ONLY_LOSSY, "res://art/hero.png"
	)
	assert_false(bool(skipped[2]))
	assert_null(skipped[0])

	var uc: Array = CORE.map_texture_params(
		params, medium_bytes, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS, "res://art/hero.png"
	)
	assert_true(bool(uc[2]))
	assert_eq(str((uc[0] as Dictionary).get("compression/mode", "")), "1")
	assert_eq(str((uc[0] as Dictionary).get("compression/high_quality", "")), "false")
	assert_eq(str((uc[0] as Dictionary).get("compress/normal_map", "")), "1")
	assert_eq(str((uc[0] as Dictionary).get("compression/color_space", "")), "0")
	assert_eq(str((uc[0] as Dictionary).get("compress/channel_pack", "")), "1")

	var lc: Array = CORE.map_texture_params(
		params, medium_bytes, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY, "res://art/hero.png"
	)
	assert_true(bool(lc[2]))
	assert_eq(str((lc[0] as Dictionary).get("compression/mode", "")), "0")
	assert_eq(str((lc[0] as Dictionary).get("compression/high_quality", "")), "false")
	assert_eq(str((lc[0] as Dictionary).get("compress/normal_map", "")), "1")

	for policy in [CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY]:
		assert_false(bool(CORE.map_texture_params(
			params, 512 * 1024 - 1, policy, "res://art/hero.png"
		)[2]))
		assert_false(bool(CORE.map_texture_params(
			params, medium_bytes, policy, "res://ui/hero.png"
		)[2]))
		assert_false(bool(CORE.map_texture_params(
			params, medium_bytes, policy, "res://assets/textures/menu/user_interface/loading_bg.png"
		)[2]))
		assert_false(bool(CORE.map_texture_params(
			params, medium_bytes, policy, "res://icon_launcher.png"
		)[2]))

	# Large Lossless remains VRAM Uncompressed under all policies.
	for policy in [
		CORE.LOSSLESS_POLICY_ONLY_LOSSY,
		CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS,
		CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY,
	]:
		var large: Array = CORE.map_texture_params(
			params, 16 * 1024 * 1024, policy, "res://art/hero.png"
		)
		assert_true(bool(large[2]))
		assert_eq(str((large[0] as Dictionary).get("compression/mode", "")), "1")
		assert_eq(str((large[0] as Dictionary).get("compression/high_quality", "")), "false")

	var candidate := _lossless_entry("res://art/hero.png", medium_bytes, true)
	var resolved_lossy := CORE.resolve_entry_for_policy(candidate, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY)
	assert_true(bool(resolved_lossy.get("eligible", false)))
	assert_eq(str(resolved_lossy.get("mode", "")), "adopt")
	assert_eq(str(resolved_lossy.get("reason_category", "")), "promoted_lossless_compressed")
	assert_eq(str((resolved_lossy.get("mapped_params", {}) as Dictionary).get("compression/mode", "")), "0")
	assert_false(bool(candidate.get("eligible", true)))

	var ui_candidate := _lossless_entry("res://ui/hero.png", medium_bytes)
	var ui_skipped := CORE.resolve_entry_for_policy(ui_candidate, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS)
	assert_false(bool(ui_skipped.get("eligible", true)))
	assert_eq(str(ui_skipped.get("reason_category", "")), "lossless_ui_excluded")

	var small_candidate := _lossless_entry("res://art/tiny.png", 512 * 1024 - 1)
	var small_skipped := CORE.resolve_entry_for_policy(small_candidate, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS)
	assert_eq(str(small_skipped.get("reason_category", "")), "lossless_too_small")

	# Explicit/headless override promotes otherwise-skipped rows without sidecar edits.
	var forced_ui := CORE.resolve_entry_for_policy(
		ui_candidate,
		CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS,
		{"explicit_sources": ["res://ui/hero.png"]}
	)
	assert_true(bool(forced_ui.get("eligible", false)))
	assert_eq(str((forced_ui.get("mapped_params", {}) as Dictionary).get("compression/mode", "")), "1")
	assert_eq(str(forced_ui.get("reason_category", "")), "promoted_lossless_uncompressed")
	var forced_small_default := CORE.resolve_entry_for_policy(
		small_candidate,
		CORE.LOSSLESS_POLICY_ONLY_LOSSY,
		{"explicit_sources": ["res://art/tiny.png"]}
	)
	assert_true(bool(forced_small_default.get("eligible", false)))
	assert_eq(str((forced_small_default.get("mapped_params", {}) as Dictionary).get("compression/mode", "")), "0")


func test_lossless_policy_dropdown_removed_and_presets_unchanged() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)
	assert_eq(dialog._preset_option.item_count, 3)
	assert_false(dialog.has_node("Layout/LosslessPolicyRow"))
	var base: Array[Dictionary] = [
		_lossless_entry("res://a/lossless.png", 6 * 1024 * 1024),
		_synthetic_entry("res://a/medium.png", true, 512 * 1024),
	]
	dialog._plan = CORE.resolve_plan_for_policy(base, CORE.DEFAULT_LOSSLESS_POLICY)
	dialog._rebuild_tree()
	dialog._on_preset_selected(CORE.PRESET_ALL_ELIGIBLE)

	var lossless_item := _file_item_for(dialog, "res://a/lossless.png")
	var medium_item := _file_item_for(dialog, "res://a/medium.png")
	assert_not_null(lossless_item)
	assert_not_null(medium_item)
	assert_false(lossless_item.is_checked(0))
	assert_false(lossless_item.is_editable(0))
	assert_eq(lossless_item.get_text(2), "Skip (Keep Texture2D)")
	assert_true(medium_item.is_checked(0))


func test_migration_defaults_match_importer_gdeflate_level() -> void:
	assert_eq(str(IMPORTER.DEFAULT_GDEFLATE_LEVEL), "3")
	assert_eq(
		str(CORE.DS_DEFAULTS.get("compression/gdeflate_level", "")),
		str(IMPORTER.DEFAULT_GDEFLATE_LEVEL)
	)
	assert_eq(str(IMPORTER.DEFAULT_ZSTD_LEVEL), "3")
	assert_eq(
		str(CORE.DS_DEFAULTS.get("compression/zstd_level", "")),
		str(IMPORTER.DEFAULT_ZSTD_LEVEL)
	)
	var mapped: Dictionary = CORE.map_texture_params({"compress/mode": "2"})[0]
	assert_eq(
		str(mapped.get("compression/gdeflate_level", "")),
		str(IMPORTER.DEFAULT_GDEFLATE_LEVEL)
	)
	var raw := "[remap]\n\nimporter=\"texture\"\nimporter_version=5\n\n[params]\n\ncompress/mode=2\n"
	var rewritten := CORE.rewrite_import(raw.to_utf8_buffer(), "adopt", mapped).get_string_from_utf8()
	assert_true(rewritten.contains("compression/gdeflate_level=3"))


func test_default_import_disk_compression_setting_applies_to_migration() -> void:
	var key: String = IMPORTER.IMPORT_DISK_COMPRESSION_SETTING
	var had := ProjectSettings.has_setting(key)
	var prev: Variant = ProjectSettings.get_setting(key) if had else null
	ProjectSettings.set_setting(key, 0)
	var mapped: Dictionary = CORE.map_texture_params({"compress/mode": "2"})[0]
	assert_eq(str(mapped.get("compression/disk_compression", "")), "0")
	var raw := "[remap]\n\nimporter=\"texture\"\nimporter_version=5\n\n[params]\n\ncompress/mode=2\n"
	var rewritten := CORE.rewrite_import(raw.to_utf8_buffer(), "adopt", mapped).get_string_from_utf8()
	assert_true(rewritten.contains("compression/disk_compression=0"))
	var upgrade_raw := (
		"[remap]\n\nimporter=\"directstorage_texture\"\nimporter_version=4\n\n"
		+ "[params]\n\ncompression/mode=0\ncompression/gdeflate_level=3\n"
	)
	var upgraded := CORE.rewrite_import(upgrade_raw.to_utf8_buffer(), "upgrade", {}).get_string_from_utf8()
	assert_true(upgraded.contains("compression/disk_compression=0"))

	ProjectSettings.set_setting(key, 1)
	mapped = CORE.map_texture_params({"compress/mode": "2"})[0]
	assert_eq(str(mapped.get("compression/disk_compression", "")), "1")

	ProjectSettings.set_setting(key, 2)
	mapped = CORE.map_texture_params({"compress/mode": "2"})[0]
	assert_eq(str(mapped.get("compression/disk_compression", "")), "2")
	assert_eq(str(mapped.get("compression/zstd_level", "")), str(IMPORTER.DEFAULT_ZSTD_LEVEL))
	rewritten = CORE.rewrite_import(raw.to_utf8_buffer(), "adopt", mapped).get_string_from_utf8()
	assert_true(rewritten.contains("compression/disk_compression=2"))
	assert_true(rewritten.contains("compression/zstd_level=3"))

	# Existing sidecars keep explicit stored codec/level values during upgrade;
	# only a missing codec key inherits the project-wide default.
	var stored := ConfigFile.new()
	stored.set_value("params", "compression/disk_compression", "1")
	stored.set_value("params", "compression/zstd_level", "7")
	var kept: Dictionary = CORE._existing_ds_params(stored)
	assert_eq(str(kept.get("compression/disk_compression", "")), "1")
	assert_eq(str(kept.get("compression/zstd_level", "")), "7")
	var missing := ConfigFile.new()
	var inherited: Dictionary = CORE._existing_ds_params(missing)
	assert_eq(str(inherited.get("compression/disk_compression", "")), "2")
	assert_eq(str(inherited.get("compression/zstd_level", "")), str(IMPORTER.DEFAULT_ZSTD_LEVEL))
	Helpers.restore_setting(key, had, prev)


func test_normal_map_action_preserves_policy_target() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)
	var candidate := _lossless_entry("res://a/normal.png", 6 * 1024 * 1024, true)
	var resolved_uc := CORE.resolve_entry_for_policy(candidate, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS)
	var plan: Array[Dictionary] = [resolved_uc]
	dialog._plan = plan
	dialog._rebuild_tree()
	var item := _file_item_for(dialog, "res://a/normal.png")
	assert_not_null(item)

	dialog._handle_action_selected(item, resolved_uc, CORE.ACTION_NORMAL_MAP)
	var mapped_uc: Dictionary = resolved_uc.get("mapped_params", {})
	assert_eq(str(mapped_uc.get("compression/mode", "")), "1")
	assert_eq(str(mapped_uc.get("compression/high_quality", "")), "false")
	assert_eq(str(mapped_uc.get("compress/normal_map", "")), "1")

	var resolved_lossy := CORE.resolve_entry_for_policy(candidate, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY)
	dialog._handle_action_selected(item, resolved_lossy, CORE.ACTION_NORMAL_MAP)
	var mapped_lossy: Dictionary = resolved_lossy.get("mapped_params", {})
	assert_eq(str(mapped_lossy.get("compression/mode", "")), "0")
	assert_eq(str(mapped_lossy.get("compression/high_quality", "")), "false")
	assert_eq(str(mapped_lossy.get("compress/normal_map", "")), "1")


func test_coverage_report_formatting_helpers() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)
	var plan: Array[Dictionary] = []
	plan.append(CORE.resolve_entry_for_policy(
		_lossless_entry("res://a/art.png", 6 * 1024 * 1024),
		CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS
	))
	var report := CORE.build_coverage_report(
		plan, plan, ["res://a/model.gltf"], CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS
	)
	var summary: String = dialog._format_coverage_summary(report)
	assert_true(summary.begins_with("Coverage: 1/1 selected"))
	assert_false(summary.contains("migrate_lossless"))
	assert_false(summary.contains("only_lossy"))
	assert_true(summary.contains("Embedded .gltf/.glb: 1"))
	assert_true(summary.contains("Lossless VRAM after migration: 6.0 MiB (768 KiB if compressed)"))
	var lines: Array = dialog._format_coverage_lines(report)
	assert_true(lines.size() > 2)
	var joined := "\n".join(PackedStringArray(lines))
	assert_true(joined.contains("Coverage: 1/1 textures migrated"))
	assert_false(joined.contains("migrate_lossless"))
	assert_false(joined.contains("only_lossy"))
	assert_true(joined.contains("res://a/model.gltf"))
	assert_true(joined.contains("Estimated VRAM for migrated lossless textures: 6.0 MiB."))
	assert_true(joined.contains("If all selected lossless textures use Migrate - VRAM Compressed: about 768 KiB."))
	assert_true(joined.contains("not a before/after change"))
	assert_false(joined.contains("Lossless to lossy"))
	assert_false(joined.contains("Migrate lossless"))

	var info_report := CORE.build_coverage_report(
		plan,
		plan,
		[{
			"source": "res://a/model.glb",
			"embedded_image_count": 3,
			"embedded_normal_texture_count": 2,
		}],
		CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS
	)
	var info_summary: String = dialog._format_coverage_summary(info_report)
	assert_true(info_summary.contains("Embedded .gltf/.glb: 1 (2 normal-map refs)"), info_summary)
	var info_lines := "\n".join(PackedStringArray(dialog._format_coverage_lines(info_report)))
	assert_true(info_lines.contains("(3 embedded image(s), 2 normal-map texture reference(s))"), info_lines)
	assert_true(info_lines.contains("res://a/model.glb"), info_lines)

	# A lossless-source row mapped to VRAM Compressed only should not show the lossless VRAM metric.
	var compressed_only: Array[Dictionary] = [
		CORE.resolve_entry_for_policy(
			_lossless_entry("res://a/art.png", 6 * 1024 * 1024),
			CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
		)
	]
	var compressed_report := CORE.build_coverage_report(
		compressed_only, compressed_only, [], CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	var compressed_summary: String = dialog._format_coverage_summary(compressed_report)
	assert_false(compressed_summary.contains("Lossless VRAM after migration"))
	var compressed_joined := "\n".join(PackedStringArray(dialog._format_coverage_lines(compressed_report)))
	assert_false(compressed_joined.contains("Estimated VRAM for migrated lossless textures"))
	assert_false(compressed_joined.contains("not a before/after change"))

	# Expanded coverage log shows readable skip reasons, not internal category keys.
	var skipped_plan: Array[Dictionary] = [_lossless_entry("res://a/skip.png", 6 * 1024 * 1024)]
	var skipped_report := CORE.build_coverage_report(
		skipped_plan, [], [], CORE.DEFAULT_LOSSLESS_POLICY
	)
	var skipped_joined := "\n".join(PackedStringArray(dialog._format_coverage_lines(skipped_report)))
	assert_true(skipped_joined.contains("Lossless kept on .ctex"))
	assert_false(skipped_joined.contains("lossless_skipped_only_lossy"))


func test_lossy_review_risk_helpers() -> void:
	var medium := 6 * 1024 * 1024
	var normal_entry := CORE.resolve_entry_for_policy(
		_lossless_entry("res://art/cliff_normal_01.png", medium),
		CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	assert_true(CORE.is_lossy_lossless_entry(normal_entry))
	assert_true(CORE.is_possible_detect_normal_map(normal_entry))
	assert_true(CORE.is_probable_normal_map_name("res://art/camping_table-normal.png"))
	assert_true(CORE.is_probable_normal_map_name("res://art/normalmap_hero.png"))
	assert_false(CORE.is_probable_normal_map_name("res://art/snow_gen_albedo-01.png"))
	assert_false(CORE.is_probable_normal_map_name("res://art/iconography.png"))

	# An explicitly enabled normal map source is not a Detect risk.
	var enabled_normal := CORE.resolve_entry_for_policy(
		_lossless_entry("res://art/cliff_normal_01.png", medium, true),
		CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	assert_true(CORE.is_lossy_lossless_entry(enabled_normal))
	assert_false(CORE.is_possible_detect_normal_map(enabled_normal))

	# Switching Action > Normal Map sets mapped normal_map=1 and clears the advisory.
	var action_fixed := normal_entry.duplicate(true)
	var fixed_mapped: Dictionary = action_fixed.get("mapped_params", {})
	fixed_mapped["compress/normal_map"] = "1"
	action_fixed["mapped_params"] = fixed_mapped
	assert_false(CORE.is_possible_detect_normal_map(action_fixed))

	var hero_entry := CORE.resolve_entry_for_policy(
		_lossless_entry("res://art/hero.png", medium),
		CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	assert_true(CORE.is_lossy_lossless_entry(hero_entry))
	assert_false(CORE.is_possible_detect_normal_map(hero_entry))
	var uc_entry := CORE.resolve_entry_for_policy(
		_lossless_entry("res://art/hero.png", medium),
		CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS
	)
	assert_false(CORE.is_lossy_lossless_entry(uc_entry))

	var selected: Array[Dictionary] = [normal_entry, hero_entry]
	var review := CORE.lossy_review_summary(selected, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY)
	assert_eq(int(review.get("lossy_lossless_count", 0)), 2)
	assert_eq(int(review.get("lossy_lossless_bytes", 0)), medium * 2)
	assert_eq(int(review.get("possible_normal_map_count", 0)), 1)
	assert_eq(int(review.get("possible_normal_map_bytes", 0)), medium)
	assert_eq(
		int(review.get("estimated_vram_savings_bytes", 0)),
		(medium - int(medium / 8)) * 2
	)
	var non_lossy_review := CORE.lossy_review_summary([uc_entry], CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS)
	assert_eq(int(non_lossy_review.get("lossy_lossless_count", -1)), 0)


func test_lossy_warning_details_confirmation_and_coverage_note() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)
	var medium := 6 * 1024 * 1024
	var resolved_normal := CORE.resolve_entry_for_policy(
		_lossless_entry("res://art/cliff_normal_01.png", medium),
		CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	var resolved_hero := CORE.resolve_entry_for_policy(
		_lossless_entry("res://art/hero.png", medium),
		CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	var resolved_plan: Array[Dictionary] = [resolved_normal, resolved_hero]
	dialog._plan = resolved_plan
	dialog._rebuild_tree()
	dialog._on_preset_selected(CORE.PRESET_ALL_ELIGIBLE)

	var normal_item := _file_item_for(dialog, "res://art/cliff_normal_01.png")
	var hero_item := _file_item_for(dialog, "res://art/hero.png")
	assert_not_null(normal_item)
	assert_not_null(hero_item)
	dialog._update_detail_panel(normal_item)
	assert_true(dialog._detail_body.bbcode_enabled)
	assert_true(dialog._detail_body.text.contains("[color=yellow]⚠ Quality risk:"))
	assert_true(dialog._detail_body.text.contains("[color=yellow]⚠ Possible normal map:"))
	assert_false(dialog._detail_body.text.contains("Migrate lossless"))
	dialog._update_detail_panel(hero_item)
	assert_true(dialog._detail_body.text.contains("[color=yellow]⚠ Quality risk:"))
	assert_false(dialog._detail_body.text.contains("Possible normal map:"))
	assert_false(dialog._detail_body.text.contains("Migrate lossless"))

	var review := CORE.lossy_review_summary(
		resolved_plan, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	var warning: String = dialog._format_lossy_migration_warning(review)
	assert_true(warning.contains("2 Lossless texture(s)"))
	assert_true(warning.contains("Estimated VRAM saving"))
	assert_true(warning.contains("vs VRAM Uncompressed"))
	assert_true(warning.contains("Possible normal maps"))
	assert_true(warning.contains("BC5"))
	assert_true(warning.contains("Continue with lossy migration?"))
	assert_false(warning.contains("Migrate lossless"))
	assert_false(warning.contains("Lossless to lossy"))
	var no_normal_review := CORE.lossy_review_summary(
		[resolved_hero], CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	var no_normal_warning: String = dialog._format_lossy_migration_warning(no_normal_review)
	assert_false(no_normal_warning.contains("Possible normal maps still"))

	var coverage := CORE.build_coverage_report(
		dialog._plan,
		resolved_plan,
		[],
		CORE.DEFAULT_LOSSLESS_POLICY
	)
	var summary: String = dialog._format_coverage_summary(coverage)
	assert_false(summary.contains("only_lossy"))
	assert_true(dialog._coverage_label.text.contains("Lossy S3TC: review normal maps/gradients/alpha sprites"))

	# Cancelling the lossy confirmation clears pending state and restores OK text.
	dialog._pending_action = dialog.CONFIRM_LOSSY_MIGRATE
	dialog._pending_migration_entries = resolved_plan
	dialog._confirm_dialog.ok_button_text = "Migrate Lossy"
	dialog._on_confirm_dialog_canceled()
	assert_eq(dialog._pending_action, "")
	assert_eq(dialog._pending_migration_entries.size(), 0)
	assert_eq(dialog._confirm_dialog.ok_button_text, "OK")


func test_explicit_normal_map_action_warning_uses_bc5_not_s3tc() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)
	var medium := 6 * 1024 * 1024
	var entry := _lossless_entry("res://art/cliff_normal_01.png", medium, false)
	var plan: Array[Dictionary] = [entry]
	dialog._plan = plan
	dialog._rebuild_tree()
	var item := _file_item_for(dialog, "res://art/cliff_normal_01.png")
	assert_not_null(item)
	dialog._handle_action_selected(item, entry, CORE.ACTION_NORMAL_MAP)
	dialog._update_detail_panel(item)
	var detail: String = dialog._detail_body.text
	assert_true(detail.contains("DirectStorage format: VRAM Compressed (BC5)"), detail)
	assert_true(detail.contains("Quality risk: Lossy VRAM Compressed (BC5 normal map)"), detail)
	assert_false(detail.contains("S3TC BC1/BC3"), detail)
	assert_false(detail.contains("use Action > Migrate - Normal Map"), detail)

	var review := CORE.lossy_review_summary([entry], CORE.DEFAULT_LOSSLESS_POLICY)
	assert_eq(int(review.get("lossy_normal_map_count", 0)), 1)
	assert_eq(int(review.get("lossy_normal_map_bytes", 0)), medium)
	dialog._update_summary_and_actions()
	assert_true(dialog._coverage_label.text.contains("Lossy normal-map compression"), dialog._coverage_label.text)
	assert_false(dialog._coverage_label.text.contains("Lossy S3TC"), dialog._coverage_label.text)
	var warning: String = dialog._format_lossy_migration_warning(review)
	assert_true(warning.contains("BC5/BC7 normal-map compression"), warning)
	assert_false(warning.contains("S3TC BC1/BC3 is lossy"), warning)
	assert_false(warning.contains("Possible normal maps"), warning)

