extends GutTest

const CORE = preload("res://addons/directstorage_accelerator/tools/ds_migration_core.gd")
const IMPORTER = preload("res://addons/directstorage_accelerator/scripts/ds_importer.gd")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const IMPORTER_SCRIPT_PATH := "res://addons/directstorage_accelerator/scripts/ds_importer.gd"
const CORE_SCRIPT_PATH := "res://addons/directstorage_accelerator/tools/ds_migration_core.gd"

const TEST_DIR := "res://gut_tmp_migration_core"
const TEST_IMG := TEST_DIR + "/hero.png"
const TEST_IMPORT := TEST_DIR + "/hero.png.import"
const TEST_CTEX := "res://.godot/imported/gut_test_hero.ctex"
const TEST_UID := "uid://ds_migration_test_uid_98765"

const V5_DIR := "res://gut_tmp_migration_v5"
const V5_PNG := V5_DIR + "/v5.png"
const V5_IMPORT := V5_DIR + "/v5.png.import"
const V5_ARTIFACT := "res://.godot/imported/gut_test_migration_v5.dstex"
const V5_UID := "uid://ds_migration_v5_uid_98765"
const V4_PNG := V5_DIR + "/v4.png"
const V4_IMPORT := V5_DIR + "/v4.png.import"
const V4_ARTIFACT := "res://.godot/imported/gut_test_migration_v4.dstex"
const V4_UID := "uid://ds_migration_v4_uid_98765"

var _zip_to_clean := ""
var _extra_artifacts: Array[String] = []


func before_each() -> void:
	_zip_to_clean = ""
	_extra_artifacts.clear()
	CORE._clear_pending_migration()
	Helpers.ensure_clean_dir(TEST_DIR)
	Helpers.ensure_clean_dir(V5_DIR)
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path("res://.godot/imported"))


func after_each() -> void:
	var fixed := [TEST_CTEX, V5_ARTIFACT, V4_ARTIFACT]
	for p in fixed + _extra_artifacts:
		var glob := ProjectSettings.globalize_path(p)
		if FileAccess.file_exists(glob):
			DirAccess.remove_absolute(glob)
	if not _zip_to_clean.is_empty():
		var zglob := ProjectSettings.globalize_path(_zip_to_clean)
		if FileAccess.file_exists(zglob):
			DirAccess.remove_absolute(zglob)
		_cleanup_empty_backup_dir(CORE.DEFAULT_BACKUP_DIR)
	CORE._clear_pending_migration()
	Helpers.rm_dir_recursive(TEST_DIR)
	Helpers.rm_dir_recursive(V5_DIR)


func _cleanup_empty_backup_dir(dir_res: String) -> void:
	var abs_dir := ProjectSettings.globalize_path(dir_res)
	var da := DirAccess.open(abs_dir)
	if da == null:
		return
	var files := da.get_files()
	var dirs := da.get_directories()
	if not dirs.is_empty():
		return
	for fn in files:
		if fn != ".gdignore":
			return
	var gdignore := abs_dir.path_join(".gdignore")
	if FileAccess.file_exists(gdignore):
		DirAccess.remove_absolute(gdignore)
	DirAccess.remove_absolute(abs_dir)


func test_parameter_mapping() -> void:
	var res2: Array = CORE.map_texture_params({"compress/mode": "2"})
	assert_not_null(res2[0])
	assert_eq(res2[0].get("compression/mode"), "0")
	assert_true(res2[2])

	var res3: Array = CORE.map_texture_params({"compress/mode": "3"})
	assert_not_null(res3[0])
	assert_eq(res3[0].get("compression/mode"), "1")
	assert_true(res3[2])

	var res5: Array = CORE.map_texture_params({"compress/mode": "5"})
	assert_not_null(res5[0])
	assert_eq(res5[0].get("compression/mode"), "0")
	assert_true(res5[2])

	for m in ["0", "1", "4"]:
		var res_m: Array = CORE.map_texture_params({"compress/mode": m})
		assert_null(res_m[0])
		assert_false(res_m[2])


func test_full_migration_lifecycle() -> void:
	_write_bytes(TEST_IMG, PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 0]))
	var import_content := (
		"[remap]\n\n"
		+ "importer=\"texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"%s\"\n" % TEST_UID
		+ "path=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % TEST_IMG
		+ "dest_files=[\"%s\"]\n\n" % TEST_CTEX
		+ "[params]\n\n"
		+ "compress/mode=2\n"
		+ "compress/high_quality=false\n"
		+ "mipmaps/generate=true\n"
	)
	_write_text(TEST_IMPORT, import_content)
	_write_text(TEST_CTEX, "CTEX_DUMMY_DATA")

	var plan: Array[Dictionary] = CORE.scan()
	var test_entry := _find_entry(plan, TEST_IMG)
	assert_false(test_entry.is_empty())
	assert_eq(str(test_entry.get("mode", "")), "adopt")
	assert_true(bool(test_entry.get("eligible", false)))
	assert_eq(str(test_entry.get("uid", "")), TEST_UID)

	var backup_res: Dictionary = CORE.create_zip_backup([test_entry])
	assert_true(bool(backup_res.get("ok", false)))
	_zip_to_clean = str(backup_res.get("zip_res_path", ""))
	assert_true(FileAccess.file_exists(_zip_to_clean))
	assert_true(FileAccess.file_exists(CORE.DEFAULT_BACKUP_DIR.path_join(".gdignore")))

	var apply_res: Dictionary = CORE.apply_migration([test_entry])
	assert_true(bool(apply_res.get("ok", false)))

	var post_cp := ConfigFile.new()
	assert_eq(post_cp.load(TEST_IMPORT), OK)
	assert_eq(str(post_cp.get_value("remap", "importer", "")), CORE.TARGET_IMPORTER)
	assert_eq(int(post_cp.get_value("remap", "importer_version", -1)), 0)
	assert_eq(str(post_cp.get_value("remap", "uid", "")), TEST_UID)
	assert_eq(str(post_cp.get_value("params", "compression/mode", "")), "0")

	CORE.cleanup_old_artifacts([test_entry])
	assert_false(FileAccess.file_exists(TEST_CTEX))

	var restore_res := CORE.restore_from_zip(_zip_to_clean)
	assert_true(bool(restore_res.get("ok", false)))
	var restored_cp := ConfigFile.new()
	assert_eq(restored_cp.load(TEST_IMPORT), OK)
	assert_eq(str(restored_cp.get_value("remap", "importer", "")), "texture")
	assert_eq(str(restored_cp.get_value("remap", "uid", "")), TEST_UID)


func test_variant_only_remap_rewrite() -> void:
	# Real Godot VRAM-compressed sidecars carry only `path.s3tc`, never a plain
	# `path`. Both the destination reader and the rewrite must handle that.
	var variant := "res://.godot/imported/gut_variant_only.s3tc.ctex"
	var src := TEST_DIR + "/variant_only.png"
	var sidecar := (
		"[remap]\n\n"
		+ "importer=\"texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"uid://gut_variant_only\"\n"
		+ "path.s3tc=\"%s\"\n\n" % variant
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % src
		+ "files=[\"%s\"]\n" % variant
		+ "dest_files=[\"%s\"]\n\n" % variant
		+ "[params]\n\n"
		+ "compress/mode=2\n"
	)
	_write_bytes(src, PackedByteArray([0, 0, 0, 0]))
	_write_text(src + ".import", sidecar)

	var cp := CORE._load_import(src + ".import")
	assert_not_null(cp)
	assert_true(CORE._dest_list(cp).has(variant))

	var rewritten := CORE.rewrite_import(sidecar.to_utf8_buffer(), "adopt", {}).get_string_from_utf8()
	assert_false(rewritten.contains("path.s3tc="))
	assert_false(rewritten.contains("dest_files="))
	assert_false(rewritten.contains("files=["))
	assert_true(rewritten.contains("importer=\"directstorage_texture\""))
	assert_true(rewritten.contains("type=\"Texture2D\""))
	assert_true(rewritten.contains("importer_version=0"))
	assert_true(rewritten.contains("uid=\"uid://gut_variant_only\""))


func test_importer_contract_parity() -> void:
	var importer_script := load(IMPORTER_SCRIPT_PATH) as Script
	assert_not_null(importer_script)
	var importer_consts := importer_script.get_script_constant_map()
	assert_true(importer_consts.has("FORMAT_VERSION"))
	assert_eq(int(importer_consts["FORMAT_VERSION"]), 5)

	var core_script := load(CORE_SCRIPT_PATH) as Script
	assert_not_null(core_script)
	var core_consts := core_script.get_script_constant_map()
	assert_true(core_consts.has("TARGET_VERSION"))
	assert_eq(int(core_consts["TARGET_VERSION"]), 5)


func test_v5_verification_and_scan() -> void:
	_stage_v5_fixtures()
	var plan: Array = CORE.scan()
	var v5_entry := _find_entry(plan, V5_PNG)
	var v4_entry := _find_entry(plan, V4_PNG)
	assert_false(v5_entry.is_empty())
	assert_false(v4_entry.is_empty())

	var results: Array = CORE.verify_migration([
		{"source": V5_PNG, "uid": V5_UID},
		{"source": V4_PNG, "uid": V4_UID},
	])
	var v5_res := _find_entry(results, V5_PNG)
	var v4_res := _find_entry(results, V4_PNG)
	assert_true(bool(v5_res.get("verified", false)))
	assert_false(bool(v4_res.get("verified", true)))
	assert_true(str(v4_res.get("detail", "")).contains("importer_version=4 (expected 5)"))

	assert_eq(str(v4_entry.get("mode", "")), "upgrade")
	assert_true(bool(v4_entry.get("eligible", false)))
	assert_eq(str(v5_entry.get("mode", "")), "up_to_date")
	assert_eq(int(v5_entry.get("importer_version", -1)), 5)
	var v5_mapped: Dictionary = v5_entry.get("mapped_params", {})
	assert_eq(str(v5_mapped.get("compression/mode", "")), "0")
	assert_eq(str(v5_mapped.get("compression/gdeflate_level", "")), "1")

	var mapped: Dictionary = v4_entry.get("mapped_params", {})
	assert_eq(str(mapped.get("compress/normal_map", "")), "1")
	assert_eq(str(mapped.get("compression/color_space", "")), "0")


func test_v5_option_emission() -> void:
	var normal_params: Dictionary = CORE.map_texture_params({"compress/mode": "2", "compress/normal_map": "1"})[0]
	assert_eq(str(normal_params.get("compression/color_space", "")), "0")
	assert_eq(str(normal_params.get("compress/normal_map", "")), "1")
	assert_eq(str(normal_params.get("compress/channel_pack", "")), "1")
	assert_false(normal_params.has("compression/source"))

	var disabled_params: Dictionary = CORE.map_texture_params({"compress/mode": "2", "compress/normal_map": "2", "compress/channel_pack": "1"})[0]
	assert_eq(str(disabled_params.get("compress/normal_map", "")), "0")
	assert_eq(str(disabled_params.get("compression/color_space", "")), "1")
	assert_eq(str(disabled_params.get("compress/channel_pack", "")), "1")

	var bptc_params: Dictionary = CORE.map_texture_params({"compress/mode": "5"})[0]
	assert_eq(str(bptc_params.get("compression/mode", "")), "0")
	assert_eq(str(bptc_params.get("compression/high_quality", "")), "true")

	var uncomp_params: Dictionary = CORE.map_texture_params({"compress/mode": "3", "compress/high_quality": "true"})[0]
	assert_eq(str(uncomp_params.get("compression/high_quality", "")), "false")

	var upgraded_text := CORE.rewrite_import(_v4_import_text().to_utf8_buffer(), "upgrade", {}).get_string_from_utf8()
	assert_true(upgraded_text.contains("compress/normal_map=1"))
	assert_true(upgraded_text.contains("compression/color_space=0"))
	assert_true(upgraded_text.contains("compress/channel_pack=1"))
	assert_false(upgraded_text.contains("compression/source="))
	assert_eq(upgraded_text.count("compression/mode=0"), 1)
	assert_true(upgraded_text.contains("importer_version=0"))

	var adopt_params: Dictionary = CORE.action_mapped_params(3)
	assert_eq(str(adopt_params.get("compress/normal_map", "")), "1")
	assert_eq(str(adopt_params.get("compression/color_space", "")), "0")
	var adopted_text := CORE.rewrite_import(_v5_import_text().to_utf8_buffer(), "adopt", adopt_params).get_string_from_utf8()
	for key in ["compression/color_space=0", "compress/normal_map=1", "compress/channel_pack=1"]:
		assert_true(adopted_text.contains(key))
	assert_false(adopted_text.contains("compression/source="))
	assert_true(adopted_text.contains("uid=\"%s\"" % V5_UID))
	assert_true(adopted_text.contains("importer_version=0"))

	assert_eq(CORE.action_for_params(adopt_params), 3)
	assert_eq(CORE.action_for_params({"compression/mode": "1"}), 2)
	assert_eq(CORE.action_for_params({}), 1)


func test_cleanup_scope() -> void:
	var superseded := "res://.godot/imported/gut_cleanup_old.ctex"
	var superseded_md5 := "res://.godot/imported/gut_cleanup_old.md5"
	var live := "res://.godot/imported/gut_cleanup_live.dstex"
	var live_md5 := "res://.godot/imported/gut_cleanup_live.md5"
	var keep_me := "res://.godot/imported/gut_cleanup_keep.ctex"
	var keep_me_md5 := "res://.godot/imported/gut_cleanup_keep.md5"
	var unverified := "res://.godot/imported/gut_cleanup_unverified.ctex"
	var outside := V5_DIR + "/gut_cleanup_outside.ctex"
	_extra_artifacts = [superseded, superseded_md5, live, live_md5, keep_me, keep_me_md5, unverified, outside]
	for p in _extra_artifacts:
		_write_text(p, "CLEANUP_FIXTURE")

	var del_live := CORE.cleanup_old_artifacts([{"source": "res://test_assets/test.png", "old_dests": [live]}])
	assert_true(FileAccess.file_exists(live))
	assert_true(FileAccess.file_exists(live_md5))
	assert_true((del_live[0].get("deleted", []) as Array).is_empty())

	var del_ctex := CORE.cleanup_old_artifacts([{"source": "res://test_assets/test.png", "old_dests": [superseded]}])
	assert_false(FileAccess.file_exists(superseded))
	assert_false(FileAccess.file_exists(superseded_md5))
	assert_eq((del_ctex[0].get("deleted", []) as Array).size(), 2)

	var del_keep := CORE.cleanup_old_artifacts([{"source": "res://test_assets/test.png", "old_dests": [keep_me], "new_dests": [keep_me]}])
	assert_true(FileAccess.file_exists(keep_me))
	assert_true(FileAccess.file_exists(keep_me_md5))
	assert_true((del_keep[0].get("deleted", []) as Array).is_empty())

	var del_out := CORE.cleanup_old_artifacts([{"source": "res://test_assets/test.png", "old_dests": [outside]}])
	assert_true(FileAccess.file_exists(outside))
	assert_true((del_out[0].get("deleted", []) as Array).is_empty())

	_write_text(superseded, "CLEANUP_FIXTURE")
	_write_text(superseded_md5, "CLEANUP_FIXTURE")
	var selected := [
		{"source": "res://a.png", "old_dests": [superseded]},
		{"source": "res://b.png", "old_dests": [unverified]},
		{"source": "res://c.png", "old_dests": [outside]},
	]
	var verify_results := [
		{"source": "res://a.png", "verified": true, "new_dests": [live]},
		{"source": "res://b.png", "verified": false, "new_dests": [live]},
		{"source": "res://c.png", "verified": true, "new_dests": []},
	]
	var filtered := CORE.filter_verified_entries(selected, verify_results)
	assert_eq(filtered.size(), 2)
	assert_true(filtered[0].has("old_dests"))
	assert_true((filtered[0].get("new_dests", []) as Array).has(live))
	assert_false(selected[0].has("new_dests"))

	CORE.cleanup_old_artifacts(filtered)
	assert_true(FileAccess.file_exists(unverified))
	assert_false(FileAccess.file_exists(superseded))
	assert_false(FileAccess.file_exists(superseded_md5))


func test_upgrade_parameter_preservation() -> void:
	_stage_v5_fixtures()
	var v4u_png := V5_DIR + "/v4u.png"
	var v4u_import := V5_DIR + "/v4u.png.import"
	var v4u_artifact := "res://.godot/imported/gut_test_migration_v4u.dstex"
	var repair_png := V5_DIR + "/repair.png"
	var repair_import := V5_DIR + "/repair.png.import"
	_extra_artifacts = [v4u_artifact]

	var png_bytes := PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 0])
	_write_bytes(v4u_png, png_bytes)
	_write_bytes(repair_png, png_bytes)
	_write_text(v4u_artifact, "DTEX")

	var v4u_text := (
		"[remap]\n\n"
		+ "importer=\"directstorage_texture\"\n"
		+ "importer_version=4\n"
		+ "type=\"Texture2D\"\n"
		+ "uid=\"uid://ds_migration_v4u_uid\"\n"
		+ "path=\"%s\"\n\n" % v4u_artifact
		+ "[deps]\n\n"
		+ "files=[\"%s\"]\n" % v4u_artifact
		+ "source_file=\"%s\"\n" % v4u_png
		+ "dest_files=[\"%s\"]\n\n" % v4u_artifact
		+ "[params]\n\n"
		+ "compression/mode=1\n"
		+ "compression/gdeflate_level=7\n"
		+ "compatibility/as_image_texture=true\n"
		+ "mipmaps/generate=false\n"
	)
	var repair_text := (
		"[remap]\n\n"
		+ "importer=\"directstorage_texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"Texture2D\"\n"
		+ "uid=\"uid://ds_migration_repair_uid\"\n"
		+ "path=\"res://.godot/imported/gut_test_migration_repair_missing.dstex\"\n\n"
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % repair_png
		+ "dest_files=[\"res://.godot/imported/gut_test_migration_repair_missing.dstex\"]\n\n"
		+ "[params]\n\n"
		+ "compression/mode=1\n"
		+ "compression/high_quality=false\n"
	)
	_write_text(v4u_import, v4u_text)
	_write_text(repair_import, repair_text)

	var plan: Array = CORE.scan()
	var up := _find_entry(plan, v4u_png)
	var rep := _find_entry(plan, repair_png)
	assert_eq(str(up.get("mode", "")), "upgrade")
	assert_eq(str(up.get("mapped_params", {}).get("compression/mode", "")), "1")
	assert_eq(CORE.action_for_params(up.get("mapped_params", {})), 2)
	assert_eq(str(rep.get("mode", "")), "repair")
	assert_eq(CORE.action_for_params(rep.get("mapped_params", {})), 2)
	assert_eq(str(up.get("base_mode", "")), "upgrade")
	assert_eq(str(rep.get("base_mode", "")), "repair")

	var overridden := CORE.rewrite_import(v4u_text.to_utf8_buffer(), "upgrade", {"compression/mode": "1"}).get_string_from_utf8()
	assert_eq(_count_key(overridden, "compression/mode"), 1)
	assert_eq(_param_value(overridden, "compression/mode"), "1")
	assert_eq(_param_value(overridden, "compression/gdeflate_level"), "7")
	assert_eq(_param_value(overridden, "compatibility/as_image_texture"), "true")
	assert_eq(_param_value(overridden, "mipmaps/generate"), "false")
	assert_true(overridden.contains("importer_version=0"))

	assert_eq(CORE.action_mode_for_entry({"mode": "upgrade", "base_mode": "upgrade"}, 2), "upgrade")
	assert_eq(CORE.action_mode_for_entry({"mode": "skip", "base_mode": "upgrade"}, 2), "upgrade")
	assert_eq(CORE.action_mode_for_entry({"mode": "repair", "base_mode": "repair"}, 3), "upgrade")
	assert_eq(CORE.action_mode_for_entry({"mode": "up_to_date", "base_mode": "up_to_date"}, 2), "upgrade")
	assert_eq(CORE.action_mode_for_entry({"mode": "adopt", "base_mode": "adopt"}, 2), "adopt")
	assert_eq(CORE.action_mode_for_entry({"base_mode": "adopt"}, 0), "skip")


func _pending_entry(src: String, params: Dictionary) -> Array[Dictionary]:
	return [{
		"source": src,
		"mode": "adopt",
		"params": params,
		"importer": CORE.TARGET_IMPORTER,
		"version": CORE.TARGET_VERSION,
		"attempts": 0,
	}]


func test_pending_migration_marker_roundtrip() -> void:
	var src := TEST_DIR + "/marker.png"
	assert_eq(CORE._write_pending_migration(_pending_entry(src, {"compression/mode": "0"})), OK)
	var loaded := CORE._load_pending_migration()
	assert_eq(loaded.size(), 1)
	assert_eq(str(loaded[0].get("source", "")), src)
	assert_eq(str(loaded[0].get("importer", "")), CORE.TARGET_IMPORTER)
	assert_eq(int(loaded[0].get("version", -1)), CORE.TARGET_VERSION)
	CORE._clear_pending_migration()
	assert_eq(CORE._load_pending_migration().size(), 0)


func test_repair_restores_stock_sidecar() -> void:
	var src := TEST_DIR + "/repair.png"
	var imp := src + ".import"
	_write_text(
		imp,
		"[remap]\n\nimporter=\"texture\"\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"%s\"\n\n" % TEST_UID
		+ "[deps]\n\nsource_file=\"%s\"\n\n" % src
		+ "[params]\n\ncompress/mode=2\ndetect_3d/compress_to=0\n"
	)
	CORE._write_pending_migration(_pending_entry(src, {"compression/mode": "0"}))
	var result: Dictionary = CORE.repair_pending_migration()
	assert_eq((result.get("repaired", []) as Array).size(), 1)
	assert_eq(int(result.get("pending", -1)), 1)
	var cp := ConfigFile.new()
	assert_eq(cp.load(imp), OK)
	assert_eq(str(cp.get_value("remap", "importer", "")), CORE.TARGET_IMPORTER)
	assert_eq(str(cp.get_value("remap", "type", "")), "Texture2D")
	assert_false(cp.has_section_key("params", "detect_3d/compress_to"))
	# A stock sidecar has no version line; rewrite_import only rewrites an existing
	# one. Godot still reimports because the DS importer's version (5) exceeds the
	# absent value (0), which is what the repair needs.
	assert_eq(int(cp.get_value("remap", "importer_version", -1)), -1)


func test_repair_drops_verified_entry_and_clears_marker() -> void:
	var src := TEST_DIR + "/verified.png"
	var imp := src + ".import"
	_write_text(
		imp,
		"[remap]\n\nimporter=\"%s\"\n" % CORE.TARGET_IMPORTER
		+ "importer_version=%d\n" % CORE.TARGET_VERSION
		+ "type=\"Texture2D\"\nuid=\"%s\"\n" % TEST_UID
	)
	CORE._write_pending_migration(_pending_entry(src, {"compression/mode": "0"}))
	var result: Dictionary = CORE.repair_pending_migration()
	assert_eq((result.get("repaired", []) as Array).size(), 0)
	assert_eq(int(result.get("pending", -1)), 0)
	assert_false(FileAccess.file_exists(CORE.PENDING_MIGRATION_PATH))


func _write_bytes(path: String, bytes: PackedByteArray) -> void:
	var f := FileAccess.open(path, FileAccess.WRITE)
	assert_not_null(f)
	f.store_buffer(bytes)
	f.close()


func _write_text(path: String, text: String) -> void:
	var f := FileAccess.open(path, FileAccess.WRITE)
	assert_not_null(f)
	f.store_string(text)
	f.close()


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


func _write_fake_ctex_at(path: String, width: int, height: int, extra_mips: int, format: int) -> void:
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
	_write_bytes(path, data)


func _write_texture_fixture(
		src_path: String,
		ctex_path: String,
		compress_mode: String,
		normal_map: String,
		width: int,
		height: int,
		extra_mips: int,
		format: int,
		uid: String
) -> void:
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(src_path.get_base_dir()))
	_write_bytes(src_path, PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10]))
	_write_text(src_path + ".import", (
		"[remap]\n\n"
		+ "importer=\"texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"%s\"\n" % uid
		+ "path=\"%s\"\n\n" % ctex_path
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % src_path
		+ "dest_files=[\"%s\"]\n\n" % ctex_path
		+ "[params]\n\n"
		+ "compress/mode=%s\n" % compress_mode
		+ "compress/high_quality=false\n"
		+ "compress/normal_map=%s\n" % normal_map
		+ "compress/channel_pack=0\n"
	))
	_write_fake_ctex_at(ctex_path, width, height, extra_mips, format)


func _find_entry(entries: Array, source: String) -> Dictionary:
	for e in entries:
		if str(e.get("source", "")) == source:
			return e
	return {}


func _param_value(text: String, key: String) -> String:
	var in_params := false
	for ln in text.split("\n"):
		var t := str(ln).strip_edges()
		if t.begins_with("[") and t.ends_with("]"):
			in_params = (t == "[params]")
			continue
		if in_params and t.begins_with(key + "="):
			return t.substr(key.length() + 1).strip_edges()
	return ""


func _count_key(text: String, key: String) -> int:
	var count := 0
	var in_params := false
	for ln in text.split("\n"):
		var t := str(ln).strip_edges()
		if t.begins_with("[") and t.ends_with("]"):
			in_params = (t == "[params]")
			continue
		if in_params and t.begins_with(key + "="):
			count += 1
	return count


func _v4_import_text() -> String:
	return (
		"[remap]\n\n"
		+ "importer=\"directstorage_texture\"\n"
		+ "importer_version=4\n"
		+ "type=\"Texture2D\"\n"
		+ "uid=\"%s\"\n" % V4_UID
		+ "path=\"%s\"\n\n" % V4_ARTIFACT
		+ "[deps]\n\n"
		+ "files=[\"%s\"]\n" % V4_ARTIFACT
		+ "source_file=\"%s\"\n" % V4_PNG
		+ "dest_files=[\"%s\"]\n\n" % V4_ARTIFACT
		+ "[params]\n\n"
		+ "compression/mode=0\n"
		+ "compression/source=2\n"
		+ "compression/gdeflate_level=1\n"
		+ "compatibility/as_image_texture=false\n"
	)


func _v5_import_text() -> String:
	return (
		"[remap]\n\n"
		+ "importer=\"directstorage_texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"Texture2D\"\n"
		+ "uid=\"%s\"\n" % V5_UID
		+ "path=\"%s\"\n\n" % V5_ARTIFACT
		+ "[deps]\n\n"
		+ "files=[\"%s\"]\n" % V5_ARTIFACT
		+ "source_file=\"%s\"\n" % V5_PNG
		+ "dest_files=[\"%s\"]\n\n" % V5_ARTIFACT
		+ "[params]\n\n"
		+ "compression/mode=0\n"
		+ "compression/high_quality=false\n"
		+ "compression/color_space=1\n"
		+ "compress/normal_map=0\n"
		+ "compress/channel_pack=0\n"
		+ "compression/gdeflate_level=1\n"
		+ "compatibility/as_image_texture=false\n"
	)


func _stage_v5_fixtures() -> void:
	var png_bytes := PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 0])
	_write_bytes(V5_PNG, png_bytes)
	_write_bytes(V4_PNG, png_bytes)
	var artifact_bytes := "DTEX".to_utf8_buffer() + PackedByteArray([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])
	_write_bytes(V5_ARTIFACT, artifact_bytes)
	_write_bytes(V4_ARTIFACT, artifact_bytes)
	_write_text(V5_IMPORT, _v5_import_text())
	_write_text(V4_IMPORT, _v4_import_text())


func _make_dds_2d_rgba8_bytes(width: int = 4, height: int = 4, caps2: int = 0) -> PackedByteArray:
	var header := PackedByteArray()
	header.resize(128)
	header.fill(0)
	header.encode_u32(0, 0x20534444) # "DDS "
	header.encode_u32(4, 124)        # dwSize
	header.encode_u32(8, 0x00001007) # CAPS | HEIGHT | WIDTH | PIXELFORMAT
	header.encode_u32(12, height)
	header.encode_u32(16, width)
	header.encode_u32(20, width * 4) # pitch
	header.encode_u32(76, 32)        # pf.dwSize
	header.encode_u32(80, 0x41)      # DDPF_RGB | DDPF_ALPHAPIXELS
	header.encode_u32(88, 32)        # bitcount
	header.encode_u32(92, 0x00FF0000)
	header.encode_u32(96, 0x0000FF00)
	header.encode_u32(100, 0x000000FF)
	header.encode_u32(104, 0xFF000000)
	header.encode_u32(108, 0x1000)   # DDSCAPS_TEXTURE
	header.encode_u32(112, caps2)
	var pixels := PackedByteArray()
	pixels.resize(width * height * 4)
	pixels.fill(255)
	return header + pixels


func test_tga_and_dds_scan_compatibility() -> void:
	# 1. TGA image with Godot's standard texture importer -> eligible (adopt)
	var tga_path := TEST_DIR + "/albedo.tga"
	var tga_imp := tga_path + ".import"
	_write_bytes(tga_path, PackedByteArray([0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 4, 0, 32, 8]))
	_write_text(tga_imp, (
		"[remap]\n\nimporter=\"texture\"\nimporter_version=5\ntype=\"CompressedTexture2D\"\n"
		+ "uid=\"uid://ds_tga_test_uid\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [tga_path, TEST_CTEX]
		+ "[params]\n\ncompress/mode=2\n"
	))

	# 2. Compatible 2D DDS with Godot's dds importer -> eligible (adopt)
	var dds_2d_path := TEST_DIR + "/valid_2d.dds"
	var dds_2d_imp := dds_2d_path + ".import"
	_write_bytes(dds_2d_path, _make_dds_2d_rgba8_bytes(4, 4, 0))
	_write_text(dds_2d_imp, (
		"[remap]\n\nimporter=\"dds\"\nimporter_version=1\ntype=\"CompressedTexture2D\"\n"
		+ "uid=\"uid://ds_dds2d_test_uid\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [dds_2d_path, TEST_CTEX]
		+ "[params]\n\nmipmaps/generate=true\n"
	))

	# 3. Incompatible DDS cubemap -> skipped, kept on Godot's importer
	var dds_cube_path := TEST_DIR + "/skybox_cube.dds"
	var dds_cube_imp := dds_cube_path + ".import"
	_write_bytes(dds_cube_path, _make_dds_2d_rgba8_bytes(4, 4, 0x200))
	_write_text(dds_cube_imp, (
		"[remap]\n\nimporter=\"dds\"\nimporter_version=1\ntype=\"CompressedCubemap\"\n"
		+ "uid=\"uid://ds_ddscube_test_uid\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [dds_cube_path, TEST_CTEX]
		+ "[params]\n\n"
	))

	var plan: Array[Dictionary] = CORE.scan()

	var tga_entry := _find_entry(plan, tga_path)
	assert_false(tga_entry.is_empty())
	assert_eq(str(tga_entry.get("mode", "")), "adopt")
	assert_true(bool(tga_entry.get("eligible", false)))

	var dds_2d_entry := _find_entry(plan, dds_2d_path)
	assert_false(dds_2d_entry.is_empty())
	assert_eq(str(dds_2d_entry.get("mode", "")), "adopt")
	assert_true(bool(dds_2d_entry.get("eligible", false)))

	var dds_cube_entry := _find_entry(plan, dds_cube_path)
	assert_false(dds_cube_entry.is_empty())
	assert_eq(str(dds_cube_entry.get("mode", "")), "skip")
	assert_false(bool(dds_cube_entry.get("eligible", true)))
	assert_true(str(dds_cube_entry.get("reason", "")).contains("kept on Godot's importer"))


func _make_dds_dxt1_bytes(width: int = 4, height: int = 4) -> PackedByteArray:
	var header := PackedByteArray()
	header.resize(128)
	header.fill(0)
	header.encode_u32(0, 0x20534444)   # "DDS "
	header.encode_u32(4, 124)          # dwSize
	header.encode_u32(8, 0x00081007)   # CAPS | HEIGHT | WIDTH | PIXELFORMAT | LINEARSIZE
	header.encode_u32(12, height)
	header.encode_u32(16, width)
	header.encode_u32(20, 8)           # 4x4 BC1 block = 8 bytes
	header.encode_u32(76, 32)          # pf.dwSize
	header.encode_u32(80, 0x4)         # DDPF_FOURCC
	header.encode_u32(84, 0x31545844)  # "DXT1"
	header.encode_u32(108, 0x1000)     # DDSCAPS_TEXTURE
	var pixels := PackedByteArray()
	pixels.resize(8)
	pixels.fill(0)
	return header + pixels


func _make_dds_dx10_bc7_bytes(resource_dimension: int = 3, array_size: int = 1) -> PackedByteArray:
	var header := PackedByteArray()
	header.resize(148)
	header.fill(0)
	header.encode_u32(0, 0x20534444)   # "DDS "
	header.encode_u32(4, 124)          # dwSize
	header.encode_u32(8, 0x00081007)   # CAPS | HEIGHT | WIDTH | PIXELFORMAT | LINEARSIZE
	header.encode_u32(12, 4)
	header.encode_u32(16, 4)
	header.encode_u32(20, 16)          # 4x4 BC7 block = 16 bytes
	header.encode_u32(76, 32)          # pf.dwSize
	header.encode_u32(80, 0x4)         # DDPF_FOURCC
	header.encode_u32(84, 0x30315844)  # "DX10"
	header.encode_u32(108, 0x1000)     # DDSCAPS_TEXTURE
	header.encode_u32(128, 98)         # DXGI_FORMAT_BC7_UNORM
	header.encode_u32(132, resource_dimension)
	header.encode_u32(140, array_size)
	var pixels := PackedByteArray()
	pixels.resize(16)
	pixels.fill(0)
	return header + pixels


func test_dds_edge_cases_and_lifecycle() -> void:
	# 1. Compressed S3TC (DXT1) 2D DDS -> adopt with high_quality=false and passthrough reason
	var dxt1_path := TEST_DIR + "/diffuse_dxt1.dds"
	var dxt1_imp := dxt1_path + ".import"
	_write_bytes(dxt1_path, _make_dds_dxt1_bytes())
	_write_text(dxt1_imp, (
		"[remap]\n\nimporter=\"dds\"\nimporter_version=1\ntype=\"CompressedTexture2D\"\n"
		+ "uid=\"uid://ds_dxt1_test_uid\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [dxt1_path, TEST_CTEX]
		+ "[params]\n\n"
	))

	# 2. Compressed BPTC (DX10 BC7) 2D DDS -> adopt with high_quality=true
	var bc7_path := TEST_DIR + "/detail_bc7.dds"
	var bc7_imp := bc7_path + ".import"
	_write_bytes(bc7_path, _make_dds_dx10_bc7_bytes(3, 1))
	_write_text(bc7_imp, (
		"[remap]\n\nimporter=\"dds\"\nimporter_version=1\ntype=\"CompressedTexture2D\"\n"
		+ "uid=\"uid://ds_bc7_test_uid\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [bc7_path, TEST_CTEX]
		+ "[params]\n\n"
	))

	# 3. Volume/3D DDS -> skip
	var vol_path := TEST_DIR + "/lut_volume.dds"
	_write_bytes(vol_path, _make_dds_2d_rgba8_bytes(4, 4, 0x200000))
	_write_text(vol_path + ".import", "[remap]\n\nimporter=\"dds\"\nimporter_version=1\ntype=\"CompressedTexture3D\"\nuid=\"uid://ds_vol_uid\"\n\n[params]\n\n")

	# 4. DX10 Texture2DArray (array_size=2) -> skip
	var arr_path := TEST_DIR + "/layers_array.dds"
	_write_bytes(arr_path, _make_dds_dx10_bc7_bytes(3, 2))
	_write_text(arr_path + ".import", "[remap]\n\nimporter=\"dds\"\nimporter_version=1\ntype=\"CompressedTexture2DArray\"\nuid=\"uid://ds_arr_uid\"\n\n[params]\n\n")

	# 5. Truncated/corrupt DDS -> skip
	var bad_path := TEST_DIR + "/corrupt.dds"
	_write_bytes(bad_path, PackedByteArray([1, 2, 3, 4]))
	_write_text(bad_path + ".import", "[remap]\n\nimporter=\"dds\"\nimporter_version=1\ntype=\"CompressedTexture2D\"\nuid=\"uid://ds_bad_uid\"\n\n[params]\n\n")

	# 6. Incompatible DDS already assigned to directstorage_texture -> skip with Import dock hint
	var misassigned_path := TEST_DIR + "/misassigned_cube.dds"
	_write_bytes(misassigned_path, _make_dds_2d_rgba8_bytes(4, 4, 0x200))
	_write_text(misassigned_path + ".import", "[remap]\n\nimporter=\"directstorage_texture\"\nimporter_version=5\ntype=\"Texture2D\"\nuid=\"uid://ds_mis_uid\"\n\n[params]\n\n")

	var plan: Array[Dictionary] = CORE.scan()

	var dxt1_entry := _find_entry(plan, dxt1_path)
	assert_eq(str(dxt1_entry.get("mode", "")), "adopt")
	assert_true(bool(dxt1_entry.get("eligible", false)))
	assert_eq(str(dxt1_entry.get("mapped_params", {}).get("compression/high_quality", "")), "false")
	assert_true(str(dxt1_entry.get("reason", "")).contains("passthrough"))

	var bc7_entry := _find_entry(plan, bc7_path)
	assert_eq(str(bc7_entry.get("mode", "")), "adopt")
	assert_true(bool(bc7_entry.get("eligible", false)))
	assert_eq(str(bc7_entry.get("mapped_params", {}).get("compression/high_quality", "")), "true")

	for skip_path in [vol_path, arr_path, bad_path]:
		var e := _find_entry(plan, skip_path)
		assert_eq(str(e.get("mode", "")), "skip")
		assert_false(bool(e.get("eligible", true)))

	var mis_entry := _find_entry(plan, misassigned_path)
	assert_eq(str(mis_entry.get("mode", "")), "skip")
	assert_false(bool(mis_entry.get("eligible", true)))
	assert_true(str(mis_entry.get("reason", "")).contains("Import dock"))

	# 7. Backup -> Apply -> Restore lifecycle on compatible DDS entries
	var backup_res := CORE.create_zip_backup([dxt1_entry, bc7_entry])
	assert_true(bool(backup_res.get("ok", false)))
	_zip_to_clean = str(backup_res.get("zip_res_path", ""))

	var apply_res := CORE.apply_migration([dxt1_entry, bc7_entry])
	assert_true(bool(apply_res.get("ok", false)))

	var post_cp := ConfigFile.new()
	assert_eq(post_cp.load(dxt1_imp), OK)
	assert_eq(str(post_cp.get_value("remap", "importer", "")), CORE.TARGET_IMPORTER)
	assert_eq(str(post_cp.get_value("remap", "uid", "")), "uid://ds_dxt1_test_uid")

	var restore_res := CORE.restore_from_zip(_zip_to_clean)
	assert_true(bool(restore_res.get("ok", false)))

	var restored_cp := ConfigFile.new()
	assert_eq(restored_cp.load(dxt1_imp), OK)
	assert_eq(str(restored_cp.get_value("remap", "importer", "")), "dds")
	assert_eq(str(restored_cp.get_value("remap", "type", "")), "CompressedTexture2D")
	assert_eq(str(restored_cp.get_value("remap", "uid", "")), "uid://ds_dxt1_test_uid")


func test_lossless_policy_coverage_report_and_apply_attachment() -> void:
	var normal_src := TEST_DIR + "/lossless_normal.png"
	var normal_ctex := TEST_DIR + "/lossless_normal.ctex"
	_write_texture_fixture(
		normal_src, normal_ctex, "0", "1", 2048, 1024, 0, 5, "uid://ds_lossless_normal"
	)
	var s3tc_src := TEST_DIR + "/albedo.png"
	var s3tc_ctex := TEST_DIR + "/albedo.ctex"
	_write_texture_fixture(
		s3tc_src, s3tc_ctex, "2", "0", 64, 64, 6, 17, "uid://ds_cover_s3tc"
	)
	var ui_src := TEST_DIR + "/ui/button.png"
	var ui_ctex := TEST_DIR + "/ui/button.ctex"
	_write_texture_fixture(
		ui_src, ui_ctex, "0", "0", 512, 512, 0, 5, "uid://ds_cover_ui"
	)
	var tiny_src := TEST_DIR + "/tiny.png"
	var tiny_ctex := TEST_DIR + "/tiny.ctex"
	_write_texture_fixture(
		tiny_src, tiny_ctex, "0", "0", 64, 64, 0, 5, "uid://ds_cover_tiny"
	)
	var model_path := TEST_DIR + "/model.gltf"
	_write_text(model_path, JSON.stringify({
		"asset": {"version": "2.0"},
		"images": [{"uri": "data:image/png;base64,AAAA"}],
		"textures": [{"source": 0}],
		"materials": [{"normalTexture": {"index": 0}}],
	}))

	var base_plan: Array[Dictionary] = CORE.scan()
	var base_normal := _find_entry(base_plan, normal_src)
	assert_eq(str(base_normal.get("mode", "")), "skip")
	assert_false(bool(base_normal.get("eligible", true)))
	assert_eq(str(base_normal.get("reason_category", "")), "lossless_skipped_only_lossy")
	assert_true(base_normal.has("_lossless_params"))
	var base_s3tc := _find_entry(base_plan, s3tc_src)
	assert_eq(str(base_s3tc.get("mode", "")), "adopt")
	assert_true(bool(base_s3tc.get("eligible", false)))
	assert_eq(str(base_s3tc.get("reason_category", "")), "eligible")

	var uc_plan := CORE.resolve_plan_for_policy(base_plan, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS)
	var uc_normal := _find_entry(uc_plan, normal_src)
	var normal_bytes := int(uc_normal.get("estimated_bytes", 0))
	assert_eq(normal_bytes, 8 * 1024 * 1024)
	assert_true(bool(uc_normal.get("eligible", false)))
	assert_eq(str(uc_normal.get("mode", "")), "adopt")
	assert_eq(str(uc_normal.get("reason_category", "")), "promoted_lossless_uncompressed")
	var uc_mapped: Dictionary = uc_normal.get("mapped_params", {})
	assert_eq(str(uc_mapped.get("compression/mode", "")), "1")
	assert_eq(str(uc_mapped.get("compression/high_quality", "")), "false")
	assert_eq(str(uc_mapped.get("compress/normal_map", "")), "1")
	assert_eq(str(uc_mapped.get("compression/color_space", "")), "0")
	assert_eq(str(uc_mapped.get("compress/channel_pack", "")), "1")
	var uc_ui := _find_entry(uc_plan, ui_src)
	assert_false(bool(uc_ui.get("eligible", true)))
	assert_eq(str(uc_ui.get("reason_category", "")), "lossless_ui_excluded")
	var uc_tiny := _find_entry(uc_plan, tiny_src)
	assert_false(bool(uc_tiny.get("eligible", true)))
	assert_eq(str(uc_tiny.get("reason_category", "")), "lossless_too_small")

	var lc_plan := CORE.resolve_plan_for_policy(base_plan, CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY)
	var lc_normal := _find_entry(lc_plan, normal_src)
	assert_true(bool(lc_normal.get("eligible", false)))
	assert_eq(str(lc_normal.get("reason_category", "")), "promoted_lossless_compressed")
	var lc_mapped: Dictionary = lc_normal.get("mapped_params", {})
	assert_eq(str(lc_mapped.get("compression/mode", "")), "0")
	assert_eq(str(lc_mapped.get("compression/high_quality", "")), "false")
	assert_eq(str(lc_mapped.get("compress/normal_map", "")), "1")

	var containers := CORE.discover_embedded_texture_containers()
	assert_true(containers.has(model_path))
	var container_info := CORE.inspect_embedded_texture_containers()
	var model_info := {}
	for container_entry in container_info:
		if str(container_entry.get("source", "")) == model_path:
			model_info = container_entry
	assert_false(model_info.is_empty(), str(container_info))
	assert_eq(int(model_info.get("embedded_image_count", 0)), 1)
	assert_eq(int(model_info.get("embedded_normal_texture_count", 0)), 1)
	var selected_uc: Array[Dictionary] = [uc_normal]
	var report_uc := CORE.build_coverage_report(
		uc_plan, selected_uc, container_info, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS
	)
	assert_eq(int(report_uc.get("schema", 0)), CORE.COVERAGE_SCHEMA)
	assert_eq(str(report_uc.get("lossless_policy", "")), "migrate_lossless")
	assert_eq(int(report_uc.get("total_discovered", -1)), uc_plan.size())
	var expected_total := 0
	for e in uc_plan:
		expected_total += int(e.get("estimated_bytes", 0))
	assert_eq(int(report_uc.get("total_bytes", -1)), expected_total)
	assert_eq(int(report_uc.get("migrated_count", -1)), 1)
	assert_eq(int(report_uc.get("migrated_bytes", -1)), normal_bytes)
	assert_eq(
		int(report_uc.get("migrated_count", 0))
		+ int(report_uc.get("already_directstorage_count", 0))
		+ int(report_uc.get("skipped_count", 0)),
		uc_plan.size()
	)
	var ratio := float(report_uc.get("migrated_ratio", 0.0))
	assert_true(absf(ratio - float(normal_bytes) / float(expected_total)) < 0.000001)

	var by_reason: Dictionary = report_uc.get("skipped_by_reason", {})
	assert_true(by_reason.has("lossless_ui_excluded"))
	assert_true(int((by_reason["lossless_ui_excluded"] as Dictionary).get("count", 0)) >= 1)
	assert_true(by_reason.has("lossless_too_small"))
	assert_true(
		int((by_reason["lossless_too_small"] as Dictionary).get("bytes", 0))
		>= int(uc_tiny.get("estimated_bytes", 0))
	)
	assert_true(by_reason.has("eligible_unselected"))
	var largest: Array = report_uc.get("largest_skipped", [])
	assert_true(largest.size() <= CORE.COVERAGE_MAX_LARGEST_SKIPPED)
	for i in range(1, largest.size()):
		assert_true(
			int((largest[i - 1] as Dictionary).get("estimated_bytes", 0))
			>= int((largest[i] as Dictionary).get("estimated_bytes", 0))
		)

	var embedded: Dictionary = report_uc.get("embedded_containers", {})
	assert_true(int(embedded.get("count", 0)) >= 1)
	assert_true((embedded.get("files", []) as Array).has(model_path))
	assert_eq(int(embedded.get("embedded_image_count", -1)), 1)
	assert_eq(int(embedded.get("embedded_normal_texture_count", -1)), 1)
	var vram_uc := int(report_uc.get("projected_vram_delta_bytes", 0))
	assert_eq(vram_uc, normal_bytes)
	assert_eq(
		int(report_uc.get("projected_vram_compressed_bytes", 0)),
		int(normal_bytes / 8)
	)

	var selected_lc: Array[Dictionary] = [lc_normal]
	var report_lc := CORE.build_coverage_report(
		lc_plan, selected_lc, [], CORE.LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	)
	assert_eq(str(report_lc.get("lossless_policy", "")), "lossless_to_lossy")
	var vram_lc := int(report_lc.get("projected_vram_delta_bytes", 0))
	assert_eq(vram_lc, int(normal_bytes / 8))
	assert_eq(int(report_lc.get("projected_vram_compressed_bytes", 0)), vram_lc)
	assert_true(vram_lc < vram_uc)

	var apply_res: Dictionary = CORE.apply_migration(
		selected_uc, uc_plan, CORE.LOSSLESS_POLICY_MIGRATE_LOSSLESS
	)
	assert_true(bool(apply_res.get("ok", false)))
	assert_true(apply_res.has("coverage"))
	var apply_cov: Dictionary = apply_res.get("coverage", {})
	assert_eq(str(apply_cov.get("lossless_policy", "")), "migrate_lossless")
	assert_eq(int(apply_cov.get("migrated_count", -1)), 1)
	assert_eq(int(apply_cov.get("migrated_bytes", -1)), normal_bytes)


func test_up_to_date_revert_from_backup_sidecar() -> void:
	var dstex := "res://.godot/imported/gut_test_revert.dstex"
	var md5 := "res://.godot/imported/gut_test_revert.md5"
	_extra_artifacts.append(dstex)
	_extra_artifacts.append(md5)
	var src_bytes := PackedByteArray([137, 80, 78, 71, 13, 10, 26, 10, 1, 2, 3, 4])
	_write_bytes(TEST_IMG, src_bytes)
	_write_text(TEST_IMPORT, (
		"[remap]\n\n"
		+ "importer=\"texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"CompressedTexture2D\"\n"
		+ "uid=\"%s\"\n" % TEST_UID
		+ "path=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % TEST_IMG
		+ "dest_files=[\"%s\"]\n\n" % TEST_CTEX
		+ "[params]\n\n"
		+ "compress/mode=2\n"
		+ "compress/high_quality=false\n"
	))
	var backup_res := CORE.create_zip_backup([{
		"source": TEST_IMG,
		"uid": TEST_UID,
		"importer": "texture",
		"importer_version": 5,
		"old_dests": [TEST_CTEX],
		"mode": "adopt",
	}])
	assert_true(bool(backup_res.get("ok", false)))
	_zip_to_clean = str(backup_res.get("zip_res_path", ""))

	var index: Dictionary = CORE.build_backup_sidecar_index()
	assert_true(index.has(TEST_IMG))
	var info: Dictionary = index.get(TEST_IMG, {})
	assert_eq(str(info.get("importer", "")), "texture")
	assert_eq(str(info.get("uid", "")), TEST_UID)

	# Simulate the current up-to-date DirectStorage sidecar + artifact.
	_write_text(TEST_IMPORT, (
		"[remap]\n\n"
		+ "importer=\"directstorage_texture\"\n"
		+ "importer_version=5\n"
		+ "type=\"Texture2D\"\n"
		+ "uid=\"%s\"\n" % TEST_UID
		+ "path=\"%s\"\n\n" % dstex
		+ "[deps]\n\n"
		+ "source_file=\"%s\"\n" % TEST_IMG
		+ "dest_files=[\"%s\"]\n\n" % dstex
		+ "[params]\n\n"
		+ "compression/mode=0\n"
		+ "compression/high_quality=false\n"
	))
	_write_bytes(dstex, "DTEX".to_utf8_buffer())
	var revert_entry := {
		"source": TEST_IMG,
		"mode": "revert",
		"base_mode": "up_to_date",
		"eligible": true,
		"uid": TEST_UID,
		"old_dests": [dstex],
		"target_importer": "texture",
		"expected_version": 5,
		"revert_zip_path": str(info.get("zip_res_path", "")),
		"revert_zip_entry": str(info.get("zip_entry", "")),
		"revert_source_sha256": str(info.get("source_sha256", "")),
	}

	# Modified source fails safely and leaves the current sidecar untouched.
	_write_bytes(TEST_IMG, PackedByteArray([9, 8, 7, 6]))
	var bad_res: Dictionary = CORE.apply_migration([revert_entry])
	assert_false(bool(bad_res.get("ok", true)))
	var still_ds := CORE._load_import(TEST_IMPORT)
	assert_eq(str(still_ds.get_value("remap", "importer", "")), "directstorage_texture")

	# Restoring the original source bytes lets apply write the backup sidecar back.
	_write_bytes(TEST_IMG, src_bytes)
	var apply_res: Dictionary = CORE.apply_migration([revert_entry])
	assert_true(bool(apply_res.get("ok", false)))
	var restored := CORE._load_import(TEST_IMPORT)
	assert_eq(str(restored.get_value("remap", "importer", "")), "texture")
	assert_eq(str(restored.get_value("remap", "uid", "")), TEST_UID)
	assert_eq(str(restored.get_value("params", "compress/mode", "")), "2")
	assert_eq(CORE._load_pending_migration().size(), 0)

	# Verification expects a readable Texture2D .ctex, not a .dstex.
	_write_text(TEST_CTEX, "BAD")
	var bad_verify: Array[Dictionary] = CORE.verify_migration([revert_entry])
	assert_false(bool(bad_verify[0].get("verified", true)))
	_write_bytes(TEST_CTEX, PackedByteArray([0x47, 0x53, 0x54, 0x32, 0, 0, 0, 0]))
	var verify_res: Array[Dictionary] = CORE.verify_migration([revert_entry])
	assert_true(bool(verify_res[0].get("verified", false)))
	assert_true(str(verify_res[0].get("detail", "")).contains("Texture2D"))

	# Reverted cleanup removes the old .dstex + .md5 and keeps the new .ctex.
	_write_text(md5, "md5")
	var kept := CORE.filter_verified_entries([revert_entry], verify_res)
	var cleaned := CORE.cleanup_reverted_artifacts(kept)
	assert_true(FileAccess.file_exists(TEST_CTEX))
	assert_false(FileAccess.file_exists(dstex))
	assert_false(FileAccess.file_exists(md5))
	assert_true(cleaned.size() >= 1)


func test_layered_import_rewrite_preserves_slices_and_uid() -> void:
	var raw := (
		"[remap]\n\n"
		+ "importer=\"2d_array_texture\"\n"
		+ "importer_version=7\n"
		+ "type=\"CompressedTexture2DArray\"\n"
		+ "uid=\"uid://layered_lightmap_test\"\n"
		+ "path=\"res://.godot/imported/lightmap.ctexarray\"\n\n"
		+ "[params]\n\n"
		+ "slices/horizontal=4\n"
		+ "slices/vertical=2\n"
		+ "compress/mode=2\n"
	)
	var params := {
		"slices/horizontal": "4",
		"slices/vertical": "2",
		"compress/mode": "2",
		"__layered_target": "true",
	}
	var rewritten := CORE.rewrite_import(raw.to_utf8_buffer(), "adopt", params)
	assert_ne(rewritten.size(), 0)
	var cp := ConfigFile.new()
	var tmp_path := "user://gut_layered_rewrite.import"
	var f := FileAccess.open(tmp_path, FileAccess.WRITE)
	f.store_buffer(rewritten)
	f.close()
	assert_eq(cp.load(tmp_path), OK)
	assert_eq(str(cp.get_value("remap", "importer", "")), CORE.LAYERED_IMPORTER)
	assert_eq(str(cp.get_value("remap", "type", "")), CORE.LAYERED_TYPE)
	assert_eq(str(cp.get_value("remap", "uid", "")), "uid://layered_lightmap_test")
	assert_eq(int(cp.get_value("params", "slices/horizontal", 0)), 4)
	assert_eq(int(cp.get_value("params", "slices/vertical", 0)), 2)
	assert_eq(str(cp.get_value("params", "__layered_target", "")), "")


func test_layered_scan_states_and_2d_exr_exclusion() -> void:
	var atlas := TEST_DIR + "/baked.exr"
	_write_bytes(atlas, PackedByteArray([0, 0, 0, 0]))
	_write_text(atlas + ".import", (
		"[remap]\n\nimporter=\"2d_array_texture\"\nimporter_version=7\n"
		+ "type=\"CompressedTexture2DArray\"\nuid=\"uid://gut_baked_layered\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [atlas, TEST_CTEX]
		+ "[params]\n\nslices/horizontal=1\nslices/vertical=2\ncompress/mode=2\n"
	))
	var already := TEST_DIR + "/already.exr"
	_write_bytes(already, PackedByteArray([0, 0, 0, 0]))
	_write_text(already + ".import", (
		"[remap]\n\nimporter=\"directstorage_texture_2d_array\"\nimporter_version=1\n"
		+ "type=\"Texture2DArray\"\nuid=\"uid://gut_already_layered\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [already, TEST_CTEX]
		+ "[params]\n\nslices/vertical=2\n"
	))
	var hdr := TEST_DIR + "/sky.exr"
	_write_bytes(hdr, PackedByteArray([0, 0, 0, 0]))
	_write_text(hdr + ".import", (
		"[remap]\n\nimporter=\"texture\"\nimporter_version=5\n"
		+ "type=\"CompressedTexture2D\"\nuid=\"uid://gut_2d_exr\"\npath=\"%s\"\n\n" % TEST_CTEX
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [hdr, TEST_CTEX]
		+ "[params]\n\ncompress/mode=2\n"
	))

	var plan: Array = CORE.scan()
	var baked := _find_entry(plan, atlas)
	assert_eq(str(baked.get("mode", "")), "adopt")
	assert_eq(int(baked.get("expected_version", 0)), CORE.LAYERED_IMPORTER_VERSION)
	assert_eq(str(baked.get("mapped_params", {}).get("compress/mode", "")), "0")
	var migrated := _find_entry(plan, already)
	assert_eq(str(migrated.get("mode", "")), "up_to_date")
	var plain_2d := _find_entry(plan, hdr)
	assert_eq(str(plain_2d.get("mode", "")), "skip")
	assert_false(bool(plain_2d.get("eligible", true)))


func test_layered_verify_uses_expected_version() -> void:
	var source := TEST_DIR + "/verify_layered.exr"
	var artifact := "res://.godot/imported/gut_verify_layered.dstex"
	_extra_artifacts.append(artifact)
	_write_bytes(artifact, "DTEX".to_utf8_buffer() + PackedByteArray([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]))
	_write_bytes(source, PackedByteArray([0, 0, 0, 0]))
	_write_text(source + ".import", (
		"[remap]\n\nimporter=\"directstorage_texture_2d_array\"\nimporter_version=1\n"
		+ "type=\"Texture2DArray\"\nuid=\"uid://gut_verify_layered\"\npath=\"%s\"\n\n" % artifact
		+ "[deps]\n\nsource_file=\"%s\"\ndest_files=[\"%s\"]\n\n" % [source, artifact]
		+ "[params]\n\nslices/vertical=2\n"
	))
	var results: Array = CORE.verify_migration([{
		"source": source,
		"uid": "uid://gut_verify_layered",
		"target_importer": CORE.LAYERED_IMPORTER,
		"expected_version": CORE.LAYERED_IMPORTER_VERSION,
	}])
	var result := _find_entry(results, source)
	assert_true(bool(result.get("verified", false)), str(result.get("detail", "")))


func test_layered_importer_accepts_godot_vram_modes() -> void:
	var LayeredImporter = preload("res://addons/directstorage_accelerator/scripts/ds_layered_importer.gd")
	assert_true(LayeredImporter._is_vram_compressed(0))
	assert_true(LayeredImporter._is_vram_compressed(2))
	assert_false(LayeredImporter._is_vram_compressed(1))
	assert_false(LayeredImporter._is_vram_compressed(3))

	var key: String = IMPORTER.IMPORT_DISK_COMPRESSION_SETTING
	var had := ProjectSettings.has_setting(key)
	var prev: Variant = ProjectSettings.get_setting(key) if had else null
	ProjectSettings.set_setting(key, 0)
	assert_eq(LayeredImporter._default_gdeflate_level(), 0)
	ProjectSettings.set_setting(key, 1)
	assert_eq(LayeredImporter._default_gdeflate_level(), 3)
	ProjectSettings.set_setting(key, 2)
	assert_eq(LayeredImporter._default_gdeflate_level(), 3)
	assert_eq(IMPORTER.default_disk_compression(), 2)

	var legacy_src := TEST_DIR.path_join("layered_legacy.png")
	_write_text(legacy_src + ".import", "[params]\ncompression/gdeflate_level=7\n")
	assert_eq(LayeredImporter._resolve_disk_compression(legacy_src, {"compression/gdeflate_level": 7}, 7), 1)
	var legacy_raw := TEST_DIR.path_join("layered_legacy_raw.png")
	_write_text(legacy_raw + ".import", "[params]\ncompression/gdeflate_level=0\n")
	assert_eq(LayeredImporter._resolve_disk_compression(legacy_raw, {"compression/gdeflate_level": 0}, 0), 0)
	var new_src := TEST_DIR.path_join("layered_new.png")
	assert_eq(LayeredImporter._resolve_disk_compression(new_src, {}, 3), 2)
	assert_eq(LayeredImporter._resolve_disk_compression(new_src, {"compression/disk_compression": 0}, 0), 0)
	if had:
		ProjectSettings.set_setting(key, prev)
	else:
		ProjectSettings.clear(key)


func test_preloader_exr_eligibility_and_dependency_resolution() -> void:
	var Preloader = preload("res://addons/directstorage_accelerator/scripts/ds_preloader.gd")
	assert_true("exr" in Preloader.PREWARMABLE_EXTENSIONS)
	assert_eq(
		Preloader._resolve_dependency_path("uid://abc123::CompressedTexture2DArray::res://baked.exr"),
		"res://baked.exr"
	)


func test_embedded_texture_container_discovery_requires_embedded_images() -> void:
	var data_uri_path := TEST_DIR + "/data_uri.gltf"
	_write_text(data_uri_path, JSON.stringify({
		"asset": {"version": "2.0"},
		"images": [{"uri": "data:image/png;base64,AAAA"}],
		"textures": [{"source": 0}],
		"materials": [{"normalTexture": {"index": 0}}],
	}))
	var external_only_path := TEST_DIR + "/external_only.gltf"
	_write_text(external_only_path, JSON.stringify({
		"asset": {"version": "2.0"},
		"images": [{"uri": "albedo.png"}],
	}))
	var empty_gltf_path := TEST_DIR + "/empty.gltf"
	_write_text(empty_gltf_path, JSON.stringify({"asset": {"version": "2.0"}, "images": []}))
	var broken_gltf_path := TEST_DIR + "/broken.gltf"
	_write_text(broken_gltf_path, "{not json")
	var glb_path := TEST_DIR + "/embedded.glb"
	_write_bytes(glb_path, _make_glb_bytes(JSON.stringify({
		"asset": {"version": "2.0"},
		"images": [{"bufferView": 0, "mimeType": "image/png"}],
		"textures": [{"source": 0}],
		"materials": [{"normalTexture": {"index": 0}}],
	})))
	var empty_glb_path := TEST_DIR + "/empty.glb"
	_write_bytes(empty_glb_path, _make_glb_bytes(JSON.stringify({"asset": {"version": "2.0"}})))
	var broken_glb_path := TEST_DIR + "/broken.glb"
	_write_bytes(broken_glb_path, PackedByteArray([1, 2, 3]))
	var mixed_path := TEST_DIR + "/mixed.gltf"
	_write_text(mixed_path, JSON.stringify({
		"asset": {"version": "2.0"},
		"images": [
			{"uri": "data:image/png;base64,AAAA"},
			{"uri": "external_normal.png"},
		],
		"textures": [{"source": 0}, {"source": 1}],
		"materials": [{"normalTexture": {"index": 1}}],
	}))

	var containers := CORE.discover_embedded_texture_containers()
	# Malformed fixture JSON/GLB logs engine parse errors; acknowledge them for GUT.
	for tracked_error in get_errors():
		tracked_error.handled = true
	assert_true(containers.has(data_uri_path))
	assert_true(containers.has(glb_path))
	assert_true(containers.has(mixed_path))
	assert_false(containers.has(external_only_path))
	assert_false(containers.has(empty_gltf_path))
	assert_false(containers.has(broken_gltf_path))
	assert_false(containers.has(empty_glb_path))
	assert_false(containers.has(broken_glb_path))

	var by_source := {}
	for container_entry in CORE.inspect_embedded_texture_containers():
		by_source[str(container_entry.get("source", ""))] = container_entry
	for tracked_error in get_errors():
		tracked_error.handled = true
	assert_eq(int(by_source.get(data_uri_path, {}).get("embedded_image_count", 0)), 1)
	assert_eq(int(by_source.get(data_uri_path, {}).get("embedded_normal_texture_count", 0)), 1)
	assert_eq(int(by_source.get(glb_path, {}).get("embedded_image_count", 0)), 1)
	assert_eq(int(by_source.get(glb_path, {}).get("embedded_normal_texture_count", 0)), 1)
	assert_eq(int(by_source.get(mixed_path, {}).get("embedded_image_count", 0)), 1)
	assert_eq(int(by_source.get(mixed_path, {}).get("embedded_normal_texture_count", 0)), 0)
