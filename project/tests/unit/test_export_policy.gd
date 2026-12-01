extends GutTest

const Policy = preload("uid://bpbf4g8bgjeec")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const REMAP_DIR := "res://gut_tmp_export_remap/"
const RUNTIME_SRC_DIR := "res://gut_tmp_export_runtime_src/"
const RUNTIME_DST_DIR := "res://gut_tmp_export_runtime_dst/"


func test_resolve_dstex_path_variant_only_remap() -> void:
	Helpers.ensure_clean_dir(REMAP_DIR)
	var png := REMAP_DIR + "variant.png"
	var dstex := REMAP_DIR + "variant.dstex"
	var payload := PackedByteArray()
	payload.resize(64 * 64 * 4)
	payload.fill(128)
	var writer := DSTex.new()
	assert_eq(writer.write_to_file(dstex, payload, 64, 64, Image.FORMAT_RGBA8, 1, 1, false), OK)
	var imp := FileAccess.open(png + ".import", FileAccess.WRITE)
	assert_not_null(imp)
	imp.store_string("[remap]\n\nimporter=\"directstorage_texture\"\npath.s3tc=\"" + dstex + "\"\n")
	imp.close()

	assert_eq(Policy.resolve_dstex_path(png), dstex)


func after_each() -> void:
	Helpers.rm_dir_recursive(REMAP_DIR)
	Helpers.rm_dir_recursive(RUNTIME_SRC_DIR)
	Helpers.rm_dir_recursive(RUNTIME_DST_DIR)


func test_resolve_bundle_effective() -> void:
	assert_false(Policy.resolve_bundle_effective(false, 2), "bundle.option_off")
	assert_false(Policy.resolve_bundle_effective(true, 0), "bundle.no_skips")
	assert_true(Policy.resolve_bundle_effective(true, 1), "bundle.first_skip")
	assert_true(Policy.resolve_bundle_effective(true, 4), "bundle.many_skips")


func test_resolve_file_action() -> void:
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_DISABLED, false, true), Policy.ACTION_PACK, "file.disabled")
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_PLAINTEXT, false, true), Policy.ACTION_ADD, "file.plaintext.healthy")
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_PLAINTEXT, true, false), Policy.ACTION_PACK, "file.plaintext.archive_failed")
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_PROTECTED, false, true), Policy.ACTION_ADD, "file.protected.healthy")
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_PROTECTED, true, false), Policy.ACTION_SKIP, "file.protected.archive_failed")
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_PROTECTED, false, false), Policy.ACTION_SKIP, "file.protected.archive_missing")
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_FAILED, false, true), Policy.ACTION_SKIP, "file.failed_gate")
	assert_eq(Policy.resolve_file_action(Policy.OUTCOME_FAILED, true, false), Policy.ACTION_SKIP, "file.failed_gate_archive_gone")


func test_resolve_failure_action() -> void:
	assert_eq(Policy.resolve_failure_action(Policy.OUTCOME_PLAINTEXT, 3), Policy.ACTION_SALVAGE, "failure.plaintext_with_entries")
	assert_eq(Policy.resolve_failure_action(Policy.OUTCOME_PLAINTEXT, 0), Policy.ACTION_DELETE, "failure.plaintext_no_entries")
	assert_eq(Policy.resolve_failure_action(Policy.OUTCOME_PROTECTED, 3), Policy.ACTION_DELETE, "failure.protected_with_entries")
	assert_eq(Policy.resolve_failure_action(Policy.OUTCOME_PROTECTED, 0), Policy.ACTION_DELETE, "failure.protected_no_entries")
	assert_eq(Policy.resolve_failure_action(Policy.OUTCOME_FAILED, 0), Policy.ACTION_DELETE, "failure.failed_gate")


func _write_probe_file(path: String, text: String) -> void:
	var file := FileAccess.open(path, FileAccess.WRITE)
	assert_not_null(file, "probe file: " + path)
	file.store_string(text)
	file.close()


func test_deploy_runtime_dependencies_copies_missing_only() -> void:
	Helpers.ensure_clean_dir(RUNTIME_SRC_DIR)
	Helpers.ensure_clean_dir(RUNTIME_DST_DIR)
	_write_probe_file(RUNTIME_SRC_DIR + "dstorage.dll", "source-runtime")
	_write_probe_file(RUNTIME_SRC_DIR + "dstoragecore.dll", "source-core")
	# A file the engine deployed may be code-signed; it must survive untouched.
	_write_probe_file(RUNTIME_DST_DIR + "dstorage.dll", "engine-deployed")

	var result: Dictionary = Policy.deploy_runtime_dependencies(
		ProjectSettings.globalize_path(RUNTIME_SRC_DIR),
		ProjectSettings.globalize_path(RUNTIME_DST_DIR))

	assert_eq(result["present"], PackedStringArray(["dstorage.dll"]), "runtime.present")
	assert_eq(result["copied"], PackedStringArray(["dstoragecore.dll"]), "runtime.copied")
	assert_eq(result["missing"], PackedStringArray(), "runtime.missing")
	assert_eq((result["failed"] as Dictionary).size(), 0, "runtime.failed")
	assert_eq(FileAccess.get_file_as_string(RUNTIME_DST_DIR + "dstorage.dll"), "engine-deployed", "runtime.present_untouched")
	assert_eq(FileAccess.get_file_as_string(RUNTIME_DST_DIR + "dstoragecore.dll"), "source-core", "runtime.copied_bytes")


func test_deploy_runtime_dependencies_reports_missing_sources() -> void:
	Helpers.ensure_clean_dir(RUNTIME_SRC_DIR)
	Helpers.ensure_clean_dir(RUNTIME_DST_DIR)

	var result: Dictionary = Policy.deploy_runtime_dependencies(
		ProjectSettings.globalize_path(RUNTIME_SRC_DIR),
		ProjectSettings.globalize_path(RUNTIME_DST_DIR))

	assert_eq(result["missing"], PackedStringArray(["dstorage.dll", "dstoragecore.dll"]), "runtime.no_sources")
	assert_eq(result["copied"], PackedStringArray(), "runtime.nothing_copied")
	assert_eq(result["present"], PackedStringArray(), "runtime.nothing_present")


func test_deploy_runtime_dependencies_ignores_unresolved_paths() -> void:
	var result: Dictionary = Policy.deploy_runtime_dependencies("", "")
	assert_eq(result["copied"], PackedStringArray(), "runtime.empty_source_and_target")
	assert_eq(result["missing"], PackedStringArray(), "runtime.empty_has_no_missing")
	assert_eq(result["present"], PackedStringArray(), "runtime.empty_has_no_present")


func test_missing_runtime_dependencies_requires_both() -> void:
	Helpers.ensure_clean_dir(RUNTIME_SRC_DIR)
	var source_dir := ProjectSettings.globalize_path(RUNTIME_SRC_DIR)

	# Neither file: the whole pair is missing, not "nothing is wrong".
	assert_eq(Policy.missing_runtime_dependencies(source_dir), PackedStringArray(["dstorage.dll", "dstoragecore.dll"]), "runtime.none_installed")

	# A half pair is not a usable runtime: the second name must stay reported.
	_write_probe_file(RUNTIME_SRC_DIR + "dstorage.dll", "source-runtime")
	assert_eq(Policy.missing_runtime_dependencies(source_dir), PackedStringArray(["dstoragecore.dll"]), "runtime.half_pair")

	_write_probe_file(RUNTIME_SRC_DIR + "dstoragecore.dll", "source-core")
	assert_eq(Policy.missing_runtime_dependencies(source_dir), PackedStringArray(), "runtime.both_installed")
