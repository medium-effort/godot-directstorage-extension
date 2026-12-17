extends GutTest

const DETECTOR = preload("res://addons/directstorage_accelerator/tools/ds_normal_map_detector.gd")
const CORE = preload("res://addons/directstorage_accelerator/tools/ds_migration_core.gd")
const DIALOG_SCENE = preload("res://addons/directstorage_accelerator/tools/ds_migration_dialog.tscn")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const TMP_DIR := "res://gut_tmp_normal_detector"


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


func _write_text(path: String, text: String) -> void:
	var f := FileAccess.open(path, FileAccess.WRITE)
	assert_not_null(f)
	f.store_string(text)
	f.close()


func _write_image(path: String, img: Image) -> void:
	var err := img.save_png(ProjectSettings.globalize_path(path))
	assert_eq(err, OK)


func _make_normal_image() -> Image:
	var img := Image.create(16, 16, false, Image.FORMAT_RGBA8)
	for y in 16:
		for x in 16:
			var r := 0.5 + 0.04 * sin(float(x))
			var g := 0.5 + 0.04 * cos(float(y))
			img.set_pixel(x, y, Color(r, g, 0.98, 1.0))
	return img


func _make_albedo_image() -> Image:
	var img := Image.create(16, 16, false, Image.FORMAT_RGBA8)
	for y in 16:
		for x in 16:
			if (x + y) % 2 == 0:
				img.set_pixel(x, y, Color(0.85, 0.35, 0.20, 1.0))
			else:
				img.set_pixel(x, y, Color(0.15, 0.70, 0.55, 1.0))
	return img


func _write_sidecar(src: String, normal_map_value: int, mode: int = 2) -> void:
	_write_text(src + ".import", (
		"[remap]\n\n"
		+ "importer=\"texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"uid://gut_normal_detector_%s\"\n" % src.get_file().get_basename()
		+ "path=\"res://.godot/imported/unused.ctex\"\n\n"
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % src
		+ "dest_files=[\"res://.godot/imported/unused.ctex\"]\n\n"
		+ "[params]\n\n"
		+ "compress/mode=%d\n" % mode
		+ "compress/normal_map=%d\n" % normal_map_value
		+ "compress/channel_pack=0\n"
	))


func _find_entry(entries: Array, source: String) -> Dictionary:
	for e in entries:
		if str(e.get("source", "")) == source:
			return e
	return {}


func test_filename_token_heuristic() -> void:
	assert_true(DETECTOR.is_probable_normal_map_name("res://t/rock_normal.png"))
	assert_true(DETECTOR.is_probable_normal_map_name("res://t/wall-nrm.jpg"))
	assert_true(DETECTOR.is_probable_normal_map_name("res://t/hero.normalmap.webp"))
	assert_false(DETECTOR.is_probable_normal_map_name("res://t/hero_idle.png"))
	assert_false(DETECTOR.is_probable_normal_map_name("res://t/abnormal.png"))
	assert_false(DETECTOR.is_probable_normal_map_name("res://t/normalize.png"))


func test_pixel_analysis_accepts_normal_and_rejects_albedo() -> void:
	var normal_path := TMP_DIR + "/probe_normal.png"
	_write_image(normal_path, _make_normal_image())
	var normal := DETECTOR.inspect_pixels(normal_path)
	assert_true(bool(normal.get("ok", false)), str(normal))
	assert_true(bool(normal.get("is_normal_map", false)), str(normal.get("metrics")))

	var albedo_path := TMP_DIR + "/probe_albedo.png"
	_write_image(albedo_path, _make_albedo_image())
	var albedo := DETECTOR.inspect_pixels(albedo_path)
	assert_true(bool(albedo.get("ok", false)), str(albedo))
	assert_false(bool(albedo.get("is_normal_map", true)), str(albedo.get("metrics")))


func test_material_reference_is_confirmed_evidence() -> void:
	var tex_path := TMP_DIR + "/mat_target.png"
	_write_image(tex_path, _make_albedo_image())
	_write_text(TMP_DIR + "/mat.material", (
		"[gd_resource type=\"StandardMaterial3D\" format=3]\n\n"
		+ "[ext_resource type=\"Texture2D\" path=\"%s\" id=\"1_tex\"]\n\n" % tex_path
		+ "[resource]\n"
		+ "normal_texture = ExtResource(\"1_tex\")\n"
	))
	var index := DETECTOR.build_project_index()
	var det: Dictionary = DETECTOR.detect(tex_path, {"compress/normal_map": "0"}, index)
	assert_true(bool(det.get("is_normal", false)), str(det))
	assert_eq(str(det.get("confidence", "")), DETECTOR.CONFIDENCE_CONFIRMED)
	var evidence: Array = det.get("evidence", [])
	assert_true(evidence.size() >= 1)
	assert_true(str(evidence[0]).begins_with("material: "))


func _make_glb_bytes(json_text: String) -> PackedByteArray:
	var json_bytes := json_text.to_utf8_buffer()
	while json_bytes.size() % 4 != 0:
		json_bytes.append(0x20)
	var header := PackedByteArray()
	header.resize(20)
	header.encode_u32(0, 0x46546C67) # "glTF"
	header.encode_u32(4, 2)
	header.encode_u32(8, 20 + json_bytes.size())
	header.encode_u32(12, json_bytes.size())
	header.encode_u32(16, 0x4E4F534A) # "JSON"
	return header + json_bytes


func test_glb_normal_texture_provenance() -> void:
	var tex_path := TMP_DIR + "/rock.png"
	_write_image(tex_path, _make_albedo_image())
	var json := JSON.stringify({
		"asset": {"version": "2.0"},
		"images": [{"uri": "rock.png"}],
		"textures": [{"source": 0}],
		"materials": [{"normalTexture": {"index": 0}}],
	})
	var glb_path := TMP_DIR + "/rock.glb"
	var f := FileAccess.open(glb_path, FileAccess.WRITE)
	assert_not_null(f)
	f.store_buffer(_make_glb_bytes(json))
	f.close()

	var index := DETECTOR.build_project_index()
	var det: Dictionary = DETECTOR.detect(tex_path, {"compress/normal_map": "0"}, index)
	assert_true(bool(det.get("is_normal", false)), str(det))
	assert_eq(str(det.get("confidence", "")), DETECTOR.CONFIDENCE_CONFIRMED)
	var evidence: Array = det.get("evidence", [])
	assert_true(evidence.size() >= 1)
	assert_true(str(evidence[0]).contains("glb"))


func test_gltf_normal_texture_provenance() -> void:
	var tex_path := TMP_DIR + "/tree.png"
	_write_image(tex_path, _make_albedo_image())
	var json := JSON.stringify({
		"asset": {"version": "2.0"},
		"images": [{"uri": "tree.png"}],
		"textures": [{"source": 0}],
		"materials": [{"normalTexture": {"index": 0}}],
	})
	_write_text(TMP_DIR + "/tree.gltf", json)

	var index := DETECTOR.build_project_index()
	var det: Dictionary = DETECTOR.detect(tex_path, {"compress/normal_map": "0"}, index)
	assert_true(bool(det.get("is_normal", false)), str(det))
	assert_eq(str(det.get("confidence", "")), DETECTOR.CONFIDENCE_CONFIRMED)
	var evidence: Array = det.get("evidence", [])
	assert_true(evidence.size() >= 1)
	assert_true(str(evidence[0]).contains("gltf"))


func test_detect_likely_pixel_pass_and_reject_false_positive_name() -> void:
	var normal_path := TMP_DIR + "/hero_normal.png"
	_write_image(normal_path, _make_normal_image())
	_write_image(TMP_DIR + "/hero_albedo.png", _make_albedo_image())
	var normal_det: Dictionary = DETECTOR.detect(normal_path, {"compress/normal_map": "0"})
	assert_true(bool(normal_det.get("is_normal", false)), str(normal_det))
	assert_eq(str(normal_det.get("confidence", "")), DETECTOR.CONFIDENCE_LIKELY)
	var normal_evidence: Array = normal_det.get("evidence", [])
	var has_sibling := false
	for ev in normal_evidence:
		if str(ev).contains("hero_albedo.png"):
			has_sibling = true
	assert_true(has_sibling, str(normal_evidence))

	var button_path := TMP_DIR + "/ui_normal_button.png"
	_write_image(button_path, _make_albedo_image())
	var button_det: Dictionary = DETECTOR.detect(button_path, {"compress/normal_map": "0"})
	assert_false(bool(button_det.get("is_normal", true)), str(button_det))
	assert_true(bool(button_det.get("applies", false)))
	assert_true(bool(button_det.get("rejected", false)), str(button_det))
	var button_evidence: Array = button_det.get("evidence", [])
	assert_true(str(button_evidence).contains("reject"), str(button_evidence))


func test_detect_name_only_when_pixels_unreadable() -> void:
	var broken := TMP_DIR + "/broken_normal.png"
	_write_text(broken, "not an image")
	var det: Dictionary = DETECTOR.detect(broken, {"compress/normal_map": "0"})
	# Decoding an invalid image logs engine errors; acknowledge them for GUT.
	for tracked_error in get_errors():
		tracked_error.handled = true
	assert_true(bool(det.get("is_normal", false)), str(det))
	assert_eq(str(det.get("confidence", "")), DETECTOR.CONFIDENCE_NAME_ONLY)


func test_detect_ignores_explicit_enable_and_disabled() -> void:
	var normal_path := TMP_DIR + "/hero_normal.png"
	_write_image(normal_path, _make_normal_image())
	for value in ["1", "2"]:
		var det: Dictionary = DETECTOR.detect(normal_path, {"compress/normal_map": value})
		assert_false(bool(det.get("applies", true)), str(det))
		assert_false(bool(det.get("is_normal", true)), str(det))


func test_scan_maps_detected_normal_and_skips_false_positive() -> void:
	var likely := TMP_DIR + "/hero_normal.png"
	_write_image(likely, _make_normal_image())
	_write_sidecar(likely, 0)

	var false_positive := TMP_DIR + "/ui_normal_button.png"
	_write_image(false_positive, _make_albedo_image())
	_write_sidecar(false_positive, 0)

	var disabled := TMP_DIR + "/disabled_normal.png"
	_write_image(disabled, _make_normal_image())
	_write_sidecar(disabled, 2)

	var enabled := TMP_DIR + "/enabled_normal.png"
	_write_image(enabled, _make_normal_image())
	_write_sidecar(enabled, 1)

	var plan: Array[Dictionary] = CORE.scan()
	var likely_entry := _find_entry(plan, likely)
	assert_true(bool(likely_entry.get("normal_map_inferred", false)), str(likely_entry))
	assert_eq(str(likely_entry.get("normal_map_confidence", "")), DETECTOR.CONFIDENCE_LIKELY)
	assert_eq(str(likely_entry.get("mapped_params", {}).get("compress/normal_map", "")), "1")
	assert_eq(str(likely_entry.get("mapped_params", {}).get("compression/color_space", "")), "0")
	assert_eq(CORE.action_for_params(likely_entry.get("mapped_params", {})), CORE.ACTION_NORMAL_MAP)
	assert_true(str(likely_entry.get("reason", "")).contains("auto-detected"))
	var evidence: Array = likely_entry.get("normal_map_evidence", [])
	assert_true(evidence.size() >= 2, str(evidence))

	var fp_entry := _find_entry(plan, false_positive)
	assert_false(bool(fp_entry.get("normal_map_inferred", true)), str(fp_entry))
	assert_true(bool(fp_entry.get("normal_map_rejected", false)), str(fp_entry))
	assert_true(str(fp_entry.get("normal_map_evidence", [])).contains("reject"), str(fp_entry))
	assert_eq(str(fp_entry.get("mapped_params", {}).get("compress/normal_map", "")), "0")
	assert_eq(CORE.action_for_params(fp_entry.get("mapped_params", {})), CORE.ACTION_VRAM_COMPRESSED)

	var disabled_entry := _find_entry(plan, disabled)
	assert_false(bool(disabled_entry.get("normal_map_inferred", true)), str(disabled_entry))
	assert_eq(str(disabled_entry.get("mapped_params", {}).get("compress/normal_map", "")), "0")

	var enabled_entry := _find_entry(plan, enabled)
	assert_false(bool(enabled_entry.get("normal_map_inferred", true)), str(enabled_entry))
	assert_eq(str(enabled_entry.get("mapped_params", {}).get("compress/normal_map", "")), "1")
	assert_eq(CORE.action_for_params(enabled_entry.get("mapped_params", {})), CORE.ACTION_NORMAL_MAP)


func test_lossless_policy_propagation_and_auto_normal_review() -> void:
	var normal_path := TMP_DIR + "/lossless_normal.png"
	_write_image(normal_path, _make_normal_image())
	var detection := DETECTOR.detect(normal_path, {
		"compress/mode": "0",
		"compress/normal_map": "0",
		"compress/channel_pack": "0",
		"compress/high_quality": "false",
	})
	assert_true(bool(detection.get("is_normal", false)), str(detection))
	var base_entry := {
		"source": normal_path,
		"mode": "skip",
		"base_mode": "skip",
		"eligible": false,
		"reason": "Small/medium Lossless (< 16 MiB) - better kept on .ctex (override via Action)",
		"estimated_bytes": 6 * 1024 * 1024,
		"_lossless_params": {
			"compress/mode": "0",
			"compress/normal_map": "0",
			"compress/channel_pack": "0",
			"compress/high_quality": "false",
		},
		"_normal_detection": detection,
		"mapped_params": {},
	}
	CORE._apply_normal_detection(base_entry, detection)

	var uc_entry := CORE.resolve_entry_for_policy(base_entry, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS)
	assert_true(bool(uc_entry.get("eligible", false)), str(uc_entry))
	assert_eq(str(uc_entry.get("reason_category", "")), "promoted_lossless_uncompressed")
	assert_true(bool(uc_entry.get("normal_map_inferred", false)), str(uc_entry))
	assert_eq(str(uc_entry.get("normal_map_confidence", "")), DETECTOR.CONFIDENCE_LIKELY)
	assert_eq(str(uc_entry.get("mapped_params", {}).get("compression/mode", "")), "1")
	assert_eq(str(uc_entry.get("mapped_params", {}).get("compress/normal_map", "")), "1")
	assert_eq(str(uc_entry.get("mapped_params", {}).get("compression/color_space", "")), "0")
	assert_true(str(uc_entry.get("reason", "")).contains("auto-detected Normal Map"))

	var lc_entry := CORE.resolve_entry_for_policy(base_entry, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY)
	assert_true(bool(lc_entry.get("eligible", false)), str(lc_entry))
	assert_eq(str(lc_entry.get("reason_category", "")), "promoted_lossless_compressed")
	assert_true(bool(lc_entry.get("normal_map_inferred", false)), str(lc_entry))
	assert_eq(str(lc_entry.get("mapped_params", {}).get("compression/mode", "")), "0")
	assert_eq(str(lc_entry.get("mapped_params", {}).get("compress/normal_map", "")), "1")
	assert_eq(str(lc_entry.get("mapped_params", {}).get("compression/color_space", "")), "0")

	var review := CORE.lossy_review_summary([lc_entry], CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY)
	assert_eq(int(review.get("lossy_lossless_count", 0)), 1)
	assert_eq(int(review.get("possible_normal_map_count", -1)), 0)
	assert_eq(int(review.get("auto_normal_map_count", 0)), 1)
	assert_eq(int(review.get("auto_normal_map_bytes", 0)), 6 * 1024 * 1024)

	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)
	var warning: String = dialog._format_lossy_migration_warning(review)
	assert_true(warning.contains("Auto-detected normal maps in this selection: 1"), warning)
	assert_true(warning.contains("BC5"), warning)
	assert_false(warning.contains("No unconfirmed filename-identified normal-map risks were found"), warning)


func _rejected_normal_entry(source: String) -> Dictionary:
	return {
		"source": source,
		"mode": "adopt",
		"eligible": true,
		"reason": "VRAM Compressed (S3TC) -> DirectStorage VRAM Compressed",
		"estimated_bytes": 1024 * 1024,
		"mapped_params": {
			"compression/mode": "0",
			"compression/high_quality": "false",
			"compress/normal_map": "0",
			"compression/color_space": "1",
			"compress/channel_pack": "0",
		},
		"normal_map_inferred": false,
		"normal_map_rejected": true,
		"normal_map_evidence": [
			"filename matches a normal-map name token",
			"pixel statistics reject normal-map content",
		],
	}


func _auto_normal_entry(source: String) -> Dictionary:
	return {
		"source": source,
		"mode": "adopt",
		"eligible": true,
		"reason": "VRAM Compressed (S3TC) -> DirectStorage VRAM Compressed (auto-detected Normal Map: likely - verify)",
		"estimated_bytes": 1024 * 1024,
		"mapped_params": {
			"compression/mode": "0",
			"compression/high_quality": "false",
			"compress/normal_map": "1",
			"compression/color_space": "0",
			"compress/channel_pack": "1",
		},
		"normal_map_inferred": true,
		"normal_map_confidence": "likely",
		"normal_map_evidence": ["filename matches a normal-map name token", "pixel statistics match a tangent-space normal map"],
	}


func _plain_normal_entry(source: String) -> Dictionary:
	return {
		"source": source,
		"mode": "adopt",
		"eligible": true,
		"reason": "VRAM Compressed (S3TC) -> DirectStorage VRAM Compressed",
		"estimated_bytes": 1024 * 1024,
		"mapped_params": {
			"compression/mode": "0",
			"compression/high_quality": "false",
			"compress/normal_map": "1",
			"compression/color_space": "0",
			"compress/channel_pack": "1",
		},
	}


func _file_item_for(dialog: Window, source: String) -> TreeItem:
	for item in dialog._file_items:
		var meta: Dictionary = item.get_metadata(0)
		var entry: Dictionary = meta.get("entry", {})
		if str(entry.get("source", "")) == source:
			return item
	return null


func test_ui_marks_warns_filters_and_confirms_auto_normal_rows() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var auto_entry := _auto_normal_entry("res://a/hero_normal.png")
	var plain_entry := _plain_normal_entry("res://a/other_normal.png")
	var rejected_entry := _rejected_normal_entry("res://a/ui_normal_button.png")
	var override_entry := _auto_normal_entry("res://a/override_normal.png")
	var plan: Array[Dictionary] = [auto_entry, plain_entry, rejected_entry, override_entry]
	dialog._plan = plan
	dialog._rebuild_tree()

	var auto_item := _file_item_for(dialog, "res://a/hero_normal.png")
	var plain_item := _file_item_for(dialog, "res://a/other_normal.png")
	var rejected_item := _file_item_for(dialog, "res://a/ui_normal_button.png")
	var override_item := _file_item_for(dialog, "res://a/override_normal.png")
	assert_not_null(auto_item)
	assert_not_null(plain_item)
	assert_not_null(rejected_item)
	assert_not_null(override_item)
	assert_true(auto_item.get_text(2).contains("(auto - verify)"), auto_item.get_text(2))
	assert_false(plain_item.get_text(2).contains("(auto - verify)"), plain_item.get_text(2))
	assert_true(auto_item.get_tooltip_text(2).contains("Auto-detected normal map"))
	assert_true(rejected_item.get_text(2).contains("(check normal)"), rejected_item.get_text(2))
	assert_true(rejected_item.get_tooltip_text(2).contains("pixel analysis rejected normal-map content"))
	assert_true(dialog._summary_label.text.contains("Normal-name review: 1"), dialog._summary_label.text)

	dialog._update_detail_panel(auto_item)
	assert_true(dialog._detail_body.text.contains("Verify this is really a normal map"), dialog._detail_body.text)
	assert_true(dialog._detail_body.text.contains("Evidence:"), dialog._detail_body.text)
	dialog._update_detail_panel(plain_item)
	assert_false(dialog._detail_body.text.contains("Verify this is really a normal map"), dialog._detail_body.text)
	dialog._update_detail_panel(rejected_item)
	assert_true(dialog._detail_body.text.contains("pixel analysis rejected normal-map content"), dialog._detail_body.text)
	assert_false(dialog._detail_body.text.contains("Normal map auto-detected"))

	dialog._status_filter_option.select(dialog._status_filter_option.get_item_index(6))
	dialog._apply_filters()
	assert_true(auto_item.visible)
	assert_true(override_item.visible)
	assert_false(plain_item.visible)
	assert_false(rejected_item.visible)

	dialog._status_filter_option.select(dialog._status_filter_option.get_item_index(7))
	dialog._apply_filters()
	assert_true(rejected_item.visible)
	assert_false(auto_item.visible)
	assert_false(override_item.visible)
	assert_false(plain_item.visible)

	var auto_entries: Array[Dictionary] = dialog._get_auto_detected_normal_entries(plan)
	assert_eq(auto_entries.size(), 2)
	var confirm_text: String = dialog._build_auto_normal_confirmation_text(auto_entries)
	assert_true(confirm_text.contains("hero_normal.png"), confirm_text)
	assert_true(confirm_text.contains("verify they are really normal maps"), confirm_text)
	assert_true(confirm_text.contains("BC5"), confirm_text)

	# A plain selection needs no auto-normal confirmation prompt.
	plain_item.set_checked(0, true)
	auto_item.set_checked(0, false)
	assert_false(dialog._prepare_auto_normal_confirmation(dialog._get_checked_entries()))
	assert_eq(dialog._pending_action, dialog.CONFIRM_RESTORE)

	# A selection with an auto-detected normal prepares the review confirmation.
	auto_item.set_checked(0, true)
	plain_item.set_checked(0, false)
	assert_true(dialog._prepare_auto_normal_confirmation(dialog._get_checked_entries()))
	assert_eq(dialog._pending_action, dialog.CONFIRM_AUTO_NORMAL)
	assert_eq(dialog._confirm_dialog.ok_button_text, "Migrate Anyway")
	assert_true(dialog._confirm_dialog.dialog_text.contains("hero_normal.png"))
	assert_false(dialog._is_busy)
	# Confirming the auto-normal prompt clears its pending state (no selected rows to start).
	auto_item.set_checked(0, false)
	dialog._on_confirm_dialog_confirmed()
	assert_eq(dialog._pending_action, "")
	assert_eq(dialog._confirm_dialog.ok_button_text, "OK")
	auto_item.set_checked(0, true)
	assert_true(dialog._prepare_auto_normal_confirmation(dialog._get_checked_entries()))
	dialog._on_confirm_dialog_canceled()
	assert_eq(dialog._pending_action, "")
	assert_eq(dialog._confirm_dialog.ok_button_text, "OK")

	var many: Array[Dictionary] = []
	for i in 16:
		many.append(_auto_normal_entry("res://a/n%d_normal.png" % i))
	var many_text: String = dialog._build_auto_normal_confirmation_text(many)
	assert_true(many_text.contains("and 1 more (use the Auto-Detected Normal Maps Only filter to review all)"), many_text)

	# Overriding an inferred row to VRAM Compressed clears the normal-map mapping.
	dialog._handle_action_selected(override_item, override_entry, CORE.ACTION_VRAM_COMPRESSED)
	assert_false(bool(override_entry.get("normal_map_inferred", true)))
	assert_eq(
		str(override_entry.get("mapped_params", {}).get("compress/normal_map", CORE.DS_DEFAULTS.get("compress/normal_map", ""))),
		"0"
	)
	assert_eq(CORE.action_for_params(override_entry.get("mapped_params", {})), CORE.ACTION_VRAM_COMPRESSED)
	assert_eq(override_item.get_text(2), "Migrate - VRAM Compressed")

	# An explicit action choice confirms the row and removes the warning marker.
	dialog._handle_action_selected(auto_item, auto_entry, CORE.ACTION_NORMAL_MAP)
	assert_false(bool(auto_entry.get("normal_map_inferred", true)))
	assert_eq(auto_item.get_text(2), "Migrate - Normal Map")
	dialog._update_detail_panel(auto_item)
	assert_false(dialog._detail_body.text.contains("Verify this is really a normal map"))

	# Choosing an explicit action for a rejected row also clears its review warning.
	dialog._handle_action_selected(rejected_item, rejected_entry, CORE.ACTION_NORMAL_MAP)
	assert_false(bool(rejected_entry.get("normal_map_rejected", true)))
	assert_eq(rejected_item.get_text(2), "Migrate - Normal Map")
	dialog._update_detail_panel(rejected_item)
	assert_false(dialog._detail_body.text.contains("pixel analysis rejected normal-map content"))


func _ineligible_auto_normal_entry(source: String) -> Dictionary:
	return {
		"source": source,
		"mode": "skip",
		"base_mode": "skip",
		"eligible": false,
		"reason": "Lossless (< 16 MiB) - better kept on .ctex (override via Action)",
		"reason_category": "lossless_skipped_only_lossy",
		"estimated_bytes": 4 * 1024 * 1024,
		"mapped_params": {},
		"normal_map_inferred": true,
		"normal_map_confidence": "likely",
		"normal_map_evidence": [
			"filename matches a normal-map name token",
			"pixel statistics match a tangent-space normal map",
		],
	}


func test_ui_marks_ineligible_auto_normal_rows() -> void:
	var dialog = DIALOG_SCENE.instantiate()
	add_child_autofree(dialog)

	var skipped_entry := _ineligible_auto_normal_entry("res://a/tree_stumps_normal_01.png")
	var plan: Array[Dictionary] = [skipped_entry]
	dialog._plan = plan
	dialog._rebuild_tree()

	var skipped_item := _file_item_for(dialog, "res://a/tree_stumps_normal_01.png")
	assert_not_null(skipped_item)
	assert_eq(skipped_item.get_text(2), "Skip (Keep Texture2D) (auto - verify)")
	assert_true(skipped_item.get_tooltip_text(2).contains("Auto-detected normal map (likely)"))
	assert_true(skipped_item.get_tooltip_text(2).contains("pixel statistics match a tangent-space normal map"))
	assert_true(dialog._summary_label.text.contains("Auto-detected normals: 1"), dialog._summary_label.text)

	dialog._update_detail_panel(skipped_item)
	assert_true(dialog._detail_body.text.contains("Normal map auto-detected (likely)"), dialog._detail_body.text)
	assert_true(dialog._detail_body.text.contains("Evidence:"), dialog._detail_body.text)
	assert_true(dialog._detail_body.text.contains("Action > Migrate - Normal Map"), dialog._detail_body.text)

	dialog._status_filter_option.select(dialog._status_filter_option.get_item_index(6))
	dialog._apply_filters()
	assert_true(skipped_item.visible)

	dialog._handle_action_selected(skipped_item, skipped_entry, CORE.ACTION_NORMAL_MAP)
	assert_true(bool(skipped_entry.get("eligible", false)))
	assert_false(bool(skipped_entry.get("normal_map_inferred", true)))
	assert_eq(skipped_item.get_text(2), "Migrate - Normal Map")
	assert_eq(str(skipped_entry.get("mapped_params", {}).get("compress/normal_map", "")), "1")
	assert_eq(str(skipped_entry.get("mapped_params", {}).get("compression/color_space", "")), "0")
	assert_eq(str(skipped_entry.get("mapped_params", {}).get("compress/channel_pack", "")), "1")
