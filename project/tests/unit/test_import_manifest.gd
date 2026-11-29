extends GutTest

const Manifest = preload("uid://bpvs13oyasrxr")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const TEST_DIR := "res://gut_tmp_import_manifest"
const MANIFEST := TEST_DIR + "/manifest.json"
const SOURCE := TEST_DIR + "/hero.png"
const IMPORT := SOURCE + ".import"
const UID := "uid://gut_import_manifest_12345"


func _supported() -> PackedStringArray:
	return PackedStringArray(["png", "dds"])


func before_each() -> void:
	Helpers.ensure_clean_dir(TEST_DIR)


func after_each() -> void:
	Helpers.rm_dir_recursive(TEST_DIR)


func _write_source() -> String:
	var file := FileAccess.open(SOURCE, FileAccess.WRITE)
	file.store_string("fake png payload")
	file.close()
	return FileAccess.get_md5(SOURCE)


func _write_sidecar(p_importer: String, p_uid: String) -> void:
	var config := ConfigFile.new()
	config.set_value("remap", "importer", p_importer)
	config.set_value("remap", "importer_version", 0)
	config.set_value("remap", "type", "CompressedTexture2D")
	config.set_value("remap", "uid", p_uid)
	config.set_value("remap", "path", "res://.godot/imported/hero.ctex")
	config.set_value("params", "compress/mode", "0")
	assert_eq(config.save(IMPORT), OK)


func test_blank_manifest_validates_and_round_trips() -> void:
	var data := Manifest._blank()
	assert_true(Manifest.validate(data))
	assert_eq(Manifest.save_manifest(data, MANIFEST), OK)
	var loaded := Manifest.load_manifest(MANIFEST)
	assert_true(loaded.get("ok", false))
	assert_eq(loaded.get("data", {}).get("schema", -1), Manifest.SCHEMA)


func test_truncated_manifest_is_rejected() -> void:
	var file := FileAccess.open(MANIFEST, FileAccess.WRITE)
	file.store_string("{\"schema\": 1, \"entries\":")
	file.close()
	var loaded := Manifest.load_manifest(MANIFEST)
	assert_engine_error("Parse JSON failed")
	assert_false(loaded.get("ok", true))
	assert_eq(loaded.get("reason", ""), "invalid_json")


func test_record_untrack_and_prune() -> void:
	var md5 := _write_source()
	var data := Manifest._blank()
	Manifest.record_entry(data, SOURCE, UID, md5, 5, {"compression/mode": "0"})
	assert_true(data["entries"].has(SOURCE))
	Manifest.untrack_entry(data, SOURCE)
	assert_false(data["entries"].has(SOURCE))

	Manifest.record_entry(data, SOURCE, UID, md5, 5, {})
	assert_eq(Manifest.prune(data, _supported()).size(), 0)
	assert_eq(Manifest.prune(data, PackedStringArray(["dds"])).size(), 1)
	assert_false(data["entries"].has(SOURCE))


func test_migrate_legacy_params() -> void:
	var migrated := Manifest.migrate_params({"compression/source": "2"}, 4)
	assert_false(migrated.has("compression/source"))
	assert_eq(migrated.get("compression/color_space"), "0")
	assert_eq(migrated.get("compress/normal_map"), "1")


func test_restore_plan_finds_victim() -> void:
	var md5 := _write_source()
	_write_sidecar("texture", UID)
	var data := Manifest._blank()
	Manifest.record_entry(data, SOURCE, UID, md5, 5, {"compression/mode": "0"})
	var plan := Manifest.build_restore_plan(data, _supported())
	assert_eq((plan.get("victims", []) as Array).size(), 1)
	assert_eq((plan.get("skipped", []) as Array).size(), 0)


func test_restore_plan_skips_uid_mismatch() -> void:
	var md5 := _write_source()
	_write_sidecar("texture", "uid://different")
	var data := Manifest._blank()
	Manifest.record_entry(data, SOURCE, UID, md5, 5, {})
	var plan := Manifest.build_restore_plan(data, _supported())
	assert_eq((plan.get("victims", []) as Array).size(), 0)
	assert_eq((plan.get("skipped", []) as Array).size(), 1)


func test_rewrite_sidecar_restores_importer_and_params() -> void:
	var md5 := _write_source()
	_write_sidecar("texture", UID)
	var data := Manifest._blank()
	Manifest.record_entry(data, SOURCE, UID, md5, 5, {"compression/mode": "1"})
	var plan := Manifest.build_restore_plan(data, _supported())
	var victims: Array[Dictionary] = plan.get("victims", [])
	assert_eq(victims.size(), 1)
	assert_eq(Manifest.rewrite_sidecar(victims[0]), OK)
	var config := ConfigFile.new()
	assert_eq(config.load(IMPORT), OK)
	assert_eq(config.get_value("remap", "importer", ""), Manifest.IMPORTER_NAME)
	assert_eq(config.get_value("remap", "uid", ""), UID)
	assert_eq(config.get_value("params", "compression/mode", -1), 1)
	assert_eq(config.get_value("params", "compression/high_quality", null), false)
	assert_false(config.has_section_key("remap", "metadata"))
