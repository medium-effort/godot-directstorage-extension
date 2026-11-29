extends GutTest

const Policy = preload("uid://bpbf4g8bgjeec")
const Helpers = preload("res://tests/unit/_gut_helpers.gd")

const REMAP_DIR := "res://gut_tmp_export_remap/"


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
