extends GutTest

const CORE = preload("res://addons/directstorage_accelerator/tools/ds_migration_core.gd")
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
	assert_false(found.has("_lossless_params"))

