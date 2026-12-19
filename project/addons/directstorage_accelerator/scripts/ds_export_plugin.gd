# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends EditorExportPlugin

## Uid of the shipping-rules script (ds_export_policy.gd), shared with
## project/headless_tests/test_export_policy.gd.
##
## Resolved at instantiation instead of a `const Policy = preload(...)`: a cold first
## import compiles scripts in directory order, and this file is compiled before
## ds_export_policy.gd has registered its uid, so a compile-time uid preload fails on a
## freshly copied project (#0187). A runtime load happens after the scan, when the uid is
## known. Kept as a uid, not a res:// path, so renaming the addon directory cannot break it.
const POLICY_UID: String = "uid://bpbf4g8bgjeec"
const VERIFY_UID: String = "uid://bjyun30ppok5g"


static func _load_policy() -> GDScript:
	var script: GDScript = ResourceLoader.load(POLICY_UID, "GDScript") as GDScript
	if script == null:
		push_error("[dsgd Extension] Export policy script not found (%s)." % POLICY_UID)
	return script


static func _load_verifier() -> GDScript:
	var script: GDScript = ResourceLoader.load(VERIFY_UID, "GDScript") as GDScript
	if script == null:
		push_error("[dsgd Extension] Pack verifier script not found (%s)." % VERIFY_UID)
	return script


## Pure shipping rules, resolved once per plugin instance.
var _policy: GDScript = _load_policy()

## DirectStorage Export Plugin
##
## Author: MediumEffort
## Description: Bundles imported .dstex texture files into one .dspkg archive
## during project export. Native GDExtension binaries (dsgd_<arch>.dll /
## dsgd_<arch>.debug.dll) and the architecture-matched dstorage.dll /
## dstoragecore.dll are placed flat on the export root by Godot's built-in
## GDExtension exporter through the .gdextension [libraries] / [dependencies]
## mappings. A manifest shipped without a [dependencies] section (distribution
## channels that cannot bundle Microsoft's redistributables) leaves the two
## runtime DLLs out, so this plugin deploys them itself.

const LOG_PREFIX: String = "[dsgd Exporter] "

const OPTION_BUNDLE_DSPKG: StringName = &"dsgd_extension/bundle_textures_dspkg"
const OPTION_VERIFY_PACK: StringName = &"dsgd_extension/verify_pack_on_export"
const OPTION_ENFORCE_ARCHIVE_PAIRING: StringName = &"dsgd_extension/enforce_archive_pairing"
const OPTION_STEAMPIPE_1MB_ALIGNMENT: StringName = &"dsgd_extension/steampipe_1mb_alignment"
const OPTION_STORE_UNCOMPRESSED_TEXTURES: StringName = &"dsgd_extension/store_uncompressed_textures"
const OPTION_EXPORT_TEXTURE_COMPRESSION: StringName = &"dsgd_extension/export_texture_compression"
const OPTION_TEXTURE_RECOMPRESS_LEVEL: StringName = &"dsgd_extension/texture_recompress_level"
const OPTION_INCLUDE_DSGD_LICENSE_FILE: StringName = &"dsgd_extension/include_dsgd_license_file"
const OPTION_INCLUDE_DIRECTSTORAGE_LICENSE_FILE: StringName = &"dsgd_extension/include_directstorage_license_file"
const OPTION_MERGE_LICENSE_FILES: StringName = &"dsgd_extension/merge_license_files"
const OPTION_PREWARM_BOOT_MANIFEST: StringName = &"dsgd_extension/prewarm_boot_manifest"
const DEFAULT_PREWARM_BOOT_MANIFEST: String = "res://.godot/dsgd/prewarm_boot.json"
## Retired key. Read only as a fallback when a preset was never migrated.
const OPTION_LEGACY_INCLUDE_THIRD_PARTY_NOTICES: StringName = &"dsgd_extension/include_third_party_notices"

## Binary distributions ship these files next to the executable. The DSGD file
## is the package-level bundle (project license + third-party components); the
## DirectStorage file carries Microsoft's runtime license and notices.
const ADDON_LICENSE_SOURCE: String = "res://addons/directstorage_accelerator/LICENSE"
const ADDON_LICENSE_MIT_SOURCE: String = "res://addons/directstorage_accelerator/LICENSE-MIT"
const THIRD_PARTY_NOTICES_SOURCE: String = "res://addons/directstorage_accelerator/THIRD_PARTY_NOTICES.txt"
const DSGD_SOURCE_URL: String = "https://github.com/medium-effort/godot-directstorage-extension"
const DSGD_LICENSE_EXPORT_NAME: String = "dsgd_LICENSE.txt"
const DIRECTSTORAGE_LICENSE_EXPORT_NAME: String = "DIRECTSTORAGE_LICENSE.txt"
## Retired name from before the DSGD license file existed. Removed on the first
## export after an upgrade so the directory never carries two notice files.
const LEGACY_THIRD_PARTY_NOTICES_EXPORT_NAME: String = "dsgd_THIRD_PARTY_NOTICES.txt"

## Runtime texts live beside the installed runtime. The installer writes the
## exact package LICENSE.txt / NOTICES.txt accepted by the user.
const ADDON_RUNTIME_BIN: String = "res://addons/directstorage_accelerator/bin"
const RUNTIME_ACTIVE_PATH: String = ADDON_RUNTIME_BIN + "/.runtime.json"
const RUNTIME_VERSIONS_DIR: String = ADDON_RUNTIME_BIN + "/.versions"
const RUNTIME_LICENSE_FILE: String = "LICENSE.txt"
const RUNTIME_NOTICES_FILE: String = "NOTICES.txt"
const NOTICE_SEPARATOR: String = "=============================================================================="

## The archive key is delivered inside the encrypted PCK at this virtual path.
## The file never exists on disk: it is a 48-byte add_file() entry only.
const KEY_FILE_PATH: String = "res://.dspkg/toc.key"
const ARCHIVE_KEY_SIZE: int = 32
## The first 16 bytes of the key file are a recognition tag derived from this
## label. The scanner searches for the derived bytes, so neither the bytes nor
## their hex form may appear in this script, which itself ships inside the PCK.
const KEY_MAGIC_LABEL: String = "dspkg-toc-key-magic-v1"

## Runtime bridge to the native static bindings. It is loaded only after
## ClassDB reports the DSPkg class, so no direct native call is made at parse
## time and a missing binary cannot stop the plugin from registering.
const DSPKG_STATIC_PATH: String = "res://addons/directstorage_accelerator/scripts/ds_dspkg_static.gd"

var _dspkg: RefCounted = null
var _dspkg_static: GDScript = null
var _dspkg_static_unavailable: bool = false
## Staging/final archive paths. Both live in the target export directory so no
## temporary data is written to C: (user://). finalize() writes the staging
## file once; it is then renamed to the final name (metadata-only, no extra
## disk space needed for a copy).
var _staging_dspkg_path: String = ""
var _target_dspkg_path: String = ""
## Legacy temp location from before direct-to-export writes. Only used to
## clean up stale artifacts on C:.
const LEGACY_TEMP_DSPKG_PATH: String = "user://temp_textures.dspkg"
## Archive entry paths successfully added in this export.
var _archive_entries: Dictionary = {}
## Exported scene paths (.tscn / .scn) recorded for prebuilt scene-dependency indexing.
var _exported_scenes: Array[String] = []
## Payloads removed from the PCK. Any skip means the game can only load that
## texture from the archive, so this - not the add count - decides the contract.
var _skipped_payloads: int = 0
## Monotonic expectation flag: false at export start, true from the first
## payload that leaves the PCK, never demoted. A texture that exists only in
## the archive must keep the runtime looking for one even if a later step fails.
var _expect_archive: bool = false
## Set when this export cannot deliver a usable archive for any reason.
var _archive_failed: bool = false
## One of the four _policy.OUTCOME_* values, decided once per export from the
## active preset. Never cached across exports: "Export All" reuses one instance.
var _outcome: String = _policy.OUTCOME_DISABLED
## First failing condition when the outcome is OUTCOME_FAILED, for the error
## message only.
var _protection_failure_reason: String = ""
var _target_export_dir: String = ""
## Absolute path of the exported executable. Used only to size the pre-flight
## disk-space estimate from the previous export's artifact set.
var _target_export_path: String = ""
## platform.get_message_count() at _export_begin. _export_end considers only
## messages added after this index, so an accumulated list (CLI exports, or one
## plugin instance serving several presets) cannot inherit an earlier error.
var _platform_messages_at_begin: int = 0
var _export_features: PackedStringArray = []
var _is_debug_export: bool = false
var _is_windows_export: bool = true
var _bundle_dspkg_enabled: bool = false
var _verify_pack_enabled: bool = true
var _pack_failure_detail: String = ""
var _enforce_pairing_enabled: bool = true
var _steampipe_1mb_alignment_enabled: bool = false
var _store_uncompressed_textures: bool = false
var _export_texture_compression: int = 0
var _texture_recompress_level: int = 3
var _include_dsgd_license_file: bool = true
var _include_directstorage_license_file: bool = true
var _merge_license_files: bool = true
var _archive_key: PackedByteArray = PackedByteArray()
var _archive_id: int = 0
var _archive_name: String = "textures.dspkg"
var _prewarm_boot_manifest_path: String = ""

## Returns the stable export plugin name shown to Godot.
func _get_name() -> String:
	return "dsgd Extension"

## Returns whether the export platform targets Windows.
static func _is_windows_platform(platform: EditorExportPlatform) -> bool:
	if platform is EditorExportPlatformWindows:
		return true
	return platform != null and platform.get_os_name() == "Windows"

## Declares whether this export plugin supports the target platform.
func _supports_platform(platform: EditorExportPlatform) -> bool:
	if _is_windows_platform(platform):
		return true
	if platform != null and platform.get_os_name() in ["Linux", "macOS"]:
		return true
	return false

## Exposes custom export options for supported desktop platforms in the Export dialog.
func _get_export_options(platform: EditorExportPlatform) -> Array[Dictionary]:
	if not _supports_platform(platform):
		return []
	var options: Array[Dictionary] = [
		{
			"option": {
				"name": OPTION_BUNDLE_DSPKG,
				"type": TYPE_BOOL,
				"hint": PROPERTY_HINT_NONE,
				"hint_string": "",
				"usage": PROPERTY_USAGE_DEFAULT
			},
			"default_value": true,
		},
		{
			"option": {
				"name": OPTION_VERIFY_PACK,
				"type": TYPE_BOOL,
				"hint": PROPERTY_HINT_NONE,
				"hint_string": "",
				"usage": PROPERTY_USAGE_DEFAULT
			},
			"default_value": true,
		},
		{
			"option": {
				"name": OPTION_ENFORCE_ARCHIVE_PAIRING,
				"type": TYPE_BOOL,
				"hint": PROPERTY_HINT_NONE,
				"hint_string": "",
				"usage": PROPERTY_USAGE_DEFAULT
			},
			"default_value": true,
		},
		{
			"option": {
				"name": OPTION_STEAMPIPE_1MB_ALIGNMENT,
				"type": TYPE_BOOL,
				"hint": PROPERTY_HINT_NONE,
				"hint_string": "",
				"usage": PROPERTY_USAGE_DEFAULT
			},
			"default_value": false,
		},
		{
			"option": {
				"name": OPTION_STORE_UNCOMPRESSED_TEXTURES,
				"type": TYPE_BOOL,
				"hint": PROPERTY_HINT_NONE,
				"hint_string": "",
				"usage": PROPERTY_USAGE_NONE
			},
			"default_value": false,
		},
		{
			"option": {
				"name": OPTION_EXPORT_TEXTURE_COMPRESSION,
				"type": TYPE_INT,
				"hint": PROPERTY_HINT_ENUM,
				"hint_string": "Keep Source,Recompress to GDeflate,Recompress to Zstd,Uncompressed",
				"usage": PROPERTY_USAGE_DEFAULT
			},
			# Windows keeps the source codec by default. The shipped 1.4
			# DirectStorage runtime has a GPU Zstd path
			# (use_gpu_zstd_decompression, default on for GPU-capable tiers)
			# that can use the shader fallback; other platforms use Zstd by
			# default because the software fallback and CPU loader decode it
			# and repack is fast enough.
			"default_value": 2 if not _is_windows_platform(platform) else 0,
		},
		{
			"option": {
				"name": OPTION_TEXTURE_RECOMPRESS_LEVEL,
				"type": TYPE_INT,
				"hint": PROPERTY_HINT_RANGE,
				"hint_string": "1,19,1",
				"usage": PROPERTY_USAGE_DEFAULT
			},
			"default_value": 3,
		},
		{
			"option": {
				"name": OPTION_INCLUDE_DSGD_LICENSE_FILE,
				"type": TYPE_BOOL,
				"hint": PROPERTY_HINT_NONE,
				"hint_string": "",
				"usage": PROPERTY_USAGE_DEFAULT
			},
			"default_value": true,
		},
		{
			"option": {
				"name": OPTION_PREWARM_BOOT_MANIFEST,
				"type": TYPE_STRING,
				"hint": PROPERTY_HINT_FILE,
				"hint_string": "*.json",
				"usage": PROPERTY_USAGE_NONE
			},
			"default_value": "",
		},
	]
	if _is_windows_platform(platform):
		options.append_array([
			{
				"option": {
					"name": OPTION_INCLUDE_DIRECTSTORAGE_LICENSE_FILE,
					"type": TYPE_BOOL,
					"hint": PROPERTY_HINT_NONE,
					"hint_string": "",
					"usage": PROPERTY_USAGE_DEFAULT
				},
				"default_value": true,
			},
			{
				"option": {
					"name": OPTION_MERGE_LICENSE_FILES,
					"type": TYPE_BOOL,
					"hint": PROPERTY_HINT_NONE,
					"hint_string": "",
					"usage": PROPERTY_USAGE_DEFAULT
				},
				"default_value": true,
			}
		])
	return options

## Export options have no tooltip field, so the warning text is the only place
## the dialog can explain an interaction. Keep it to combinations that actually
## change the result.
func _get_export_option_warning(platform: EditorExportPlatform, option: String) -> String:
	if option == String(OPTION_PREWARM_BOOT_MANIFEST):
		var manifest_value: Variant = get_option(OPTION_PREWARM_BOOT_MANIFEST)
		var manifest_path: String = "" if manifest_value == null else String(manifest_value).strip_edges()
		if manifest_path.is_empty():
			return ""
		if not manifest_path.begins_with("res://"):
			return "Prewarm boot manifest must be a res:// path."
		if not FileAccess.file_exists(manifest_path):
			return "Prewarm boot manifest not found: %s" % manifest_path
		var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(manifest_path))
		if not (parsed is Dictionary) or int(parsed.get("schema", 0)) != 1 or not (parsed.get("scenes", null) is Dictionary):
			return "Prewarm boot manifest is invalid (expected schema 1 with a scenes dictionary)."
		return ""
	if not _is_windows_platform(platform):
		return ""
	var include_dsgd := _option_bool(OPTION_INCLUDE_DSGD_LICENSE_FILE, true)
	var include_runtime := _option_bool(OPTION_INCLUDE_DIRECTSTORAGE_LICENSE_FILE, true)
	if option == String(OPTION_MERGE_LICENSE_FILES):
		if _option_bool(OPTION_MERGE_LICENSE_FILES, true) and not (include_dsgd and include_runtime):
			return "Merge has no effect unless both license files are included."
	elif option == String(OPTION_INCLUDE_DIRECTSTORAGE_LICENSE_FILE):
		if include_runtime and _resolve_directstorage_texts(false).is_empty():
			if _has_runtime_dlls():
				return "No DirectStorage runtime license texts were found, even though DirectStorage DLLs are present. Reinstall the runtime through Tools > DSGD Tools... > Manage DirectStorage Runtime."
			return "No DirectStorage runtime license texts were found. Install a runtime through Tools > DSGD Tools... > Manage DirectStorage Runtime."
	return ""

## Starts the archive for the current export and decides the protection outcome.
func _export_begin(features: PackedStringArray, is_debug: bool, path: String, flags: int) -> void:
	print(LOG_PREFIX + "Export started for target: ", path)
	# Snapshot the platform message count now: the engine's own failure
	# messages (template copy, PCK write) are added to this list before
	# _export_end runs, and only those must count as this run's errors.
	var platform: EditorExportPlatform = get_export_platform()
	_platform_messages_at_begin = platform.get_message_count() if platform != null and platform.has_method("get_message_count") else 0
	var resolved_export_path := path.strip_edges().simplify_path()
	if resolved_export_path.is_empty():
		_target_export_dir = ""
		_target_export_path = ""
		push_error(LOG_PREFIX + "Export path is empty; archive bundling will be skipped.")
	else:
		if resolved_export_path.begins_with("res://") or resolved_export_path.begins_with("user://"):
			resolved_export_path = ProjectSettings.globalize_path(resolved_export_path)
		elif not resolved_export_path.is_absolute_path():
			resolved_export_path = ProjectSettings.globalize_path("res://" + resolved_export_path.trim_prefix("./"))
		_target_export_dir = resolved_export_path.get_base_dir().simplify_path()
		if not _target_export_dir.is_absolute_path():
			push_error(LOG_PREFIX + "Could not resolve an absolute export directory from: " + path)
			_target_export_dir = ""
			_target_export_path = ""
		else:
			var target_dir_err := DirAccess.make_dir_recursive_absolute(_target_export_dir)
			if target_dir_err != OK and not DirAccess.dir_exists_absolute(_target_export_dir):
				push_error(LOG_PREFIX + "Failed to prepare export directory '" + _target_export_dir + "': " + error_string(target_dir_err) + ". Verify the export path is writable.")
				_target_export_path = ""
			else:
				_target_export_path = resolved_export_path
				print(LOG_PREFIX + "Resolved export directory: ", _target_export_dir)

	_export_features = features
	_is_debug_export = is_debug
	_is_windows_export = _is_windows_platform(platform)
	_bundle_dspkg_enabled = bool(get_option(OPTION_BUNDLE_DSPKG))
	_verify_pack_enabled = _option_bool(OPTION_VERIFY_PACK, true)
	_enforce_pairing_enabled = bool(get_option(OPTION_ENFORCE_ARCHIVE_PAIRING))
	_steampipe_1mb_alignment_enabled = bool(get_option(OPTION_STEAMPIPE_1MB_ALIGNMENT))
	# Presets created before the enum option existed are migrated from the old
	# boolean: true means Uncompressed, false means Keep Source.
	var compression_value: Variant = get_option(OPTION_EXPORT_TEXTURE_COMPRESSION)
	if compression_value == null:
		_store_uncompressed_textures = _option_bool(
			OPTION_STORE_UNCOMPRESSED_TEXTURES,
			not _is_windows_export
		)
		_export_texture_compression = 3 if _store_uncompressed_textures else 0
	else:
		_export_texture_compression = clampi(int(compression_value), 0, 3)
		_store_uncompressed_textures = _export_texture_compression == 3
	_texture_recompress_level = _option_int(OPTION_TEXTURE_RECOMPRESS_LEVEL, 3)
	# A preset created before an option existed has no key and returns nil;
	# treat that as the default instead of silently disabling an output.
	_include_dsgd_license_file = _option_bool(OPTION_INCLUDE_DSGD_LICENSE_FILE, true)
	_include_directstorage_license_file = _option_bool(OPTION_INCLUDE_DIRECTSTORAGE_LICENSE_FILE, true) if _is_windows_export else false
	_merge_license_files = _option_bool(OPTION_MERGE_LICENSE_FILES, true) if _is_windows_export else false
	var manifest_value: Variant = get_option(OPTION_PREWARM_BOOT_MANIFEST)
	_prewarm_boot_manifest_path = "" if manifest_value == null else String(manifest_value).strip_edges()

	_archive_entries.clear()
	_exported_scenes.clear()
	_skipped_payloads = 0
	_expect_archive = false
	_archive_failed = false
	_dspkg = null
	_dspkg_static = null
	_dspkg_static_unavailable = false
	_protection_failure_reason = ""
	_pack_failure_detail = ""
	_staging_dspkg_path = ""
	_target_dspkg_path = ""
	_archive_key = PackedByteArray()
	_archive_id = 0

	_archive_name = String(ProjectSettings.get_setting("dsgd_extension/archive_name", "textures.dspkg"))
	if _archive_name.is_empty():
		_archive_name = "textures.dspkg"

	_outcome = _resolve_outcome()
	if _outcome == _policy.OUTCOME_PROTECTED:
		_archive_key = _new_archive_key()
		_archive_id = _new_archive_id()
	elif _outcome == _policy.OUTCOME_PLAINTEXT:
		_archive_id = _new_archive_id()

	_publish_contract()

	if _outcome == _policy.OUTCOME_DISABLED:
		print(LOG_PREFIX + "Standalone DSPkg bundling is disabled. Textures (.dstex) will be packaged directly into the PCK and loaded via CPU decompression at runtime.")
		return

	print(LOG_PREFIX + "Standalone DSPkg bundling is ENABLED. Target archive: ", _archive_name, " (archive id: ", String.num_uint64(_archive_id, 16), ", mode: ", _outcome, ")")

	if not _target_export_dir.is_empty():
		_target_dspkg_path = _target_export_dir.path_join(_archive_name)
		_staging_dspkg_path = _target_export_dir.path_join(_archive_name + ".tmp")

	if _outcome == _policy.OUTCOME_FAILED:
		# Fail closed: no key file, no archive, and every texture payload stays
		# out of the PCK so a protected build cannot ship plaintext textures.
		_archive_failed = true
		push_error(LOG_PREFIX + "Protection was requested but cannot be delivered: " + _protection_failure_reason + ". No archive will be written and texture payloads are removed from the PCK.")
		if not _target_dspkg_path.is_empty():
			_cleanup_staging()
			_remove_file_silent(_target_dspkg_path)
		return

	if _target_export_dir.is_empty():
		push_error(LOG_PREFIX + "FATAL: no export directory resolved; " + _archive_name + " cannot be written. The export is incomplete.")
		_archive_failed = true
		return

	if not ClassDB.class_exists("DSPkg"):
		push_error(LOG_PREFIX + "The DSPkg class is not available; " + _archive_name + " cannot be written.")
		_archive_failed = true
		return

	_warn_if_low_disk_space(_target_export_dir)
	_cleanup_staging()
	# Remove the previous archive now rather than just before the rename: the
	# peak footprint then excludes it, and an export that produces no archive
	# (or fails) can never leave a stale one next to a freshly written PCK.
	_remove_file_silent(_target_dspkg_path)
	_cleanup_legacy_user_temp()
	_dspkg = ClassDB.instantiate("DSPkg")
	if _dspkg == null:
		push_error(LOG_PREFIX + "Failed to instantiate DSPkg; " + _archive_name + " cannot be written.")
		_archive_failed = true
		return

	var err: Error = _dspkg.create(_staging_dspkg_path, _archive_id)
	if err != OK:
		push_error(LOG_PREFIX + "Failed to create DSPkg staging archive at: " + _staging_dspkg_path + ": " + error_string(err))
		_dspkg = null
		_archive_failed = true
		_cleanup_staging()
		return

	_apply_steampipe_alignment()
	# 0 = Keep Source, 1 = Recompress to GDeflate, 2 = Recompress to Zstd,
	# 3 = Uncompressed. The DSPkg codec codes are NONE=0, GDEFLATE=1, ZSTD=2.
	if _export_texture_compression > 0:
		var target_format: int = 0
		match _export_texture_compression:
			1:
				target_format = 1
			2:
				target_format = 2
			3:
				target_format = 0
		var target_level: int = _compression_level_for(target_format)
		var applied: bool = false
		if _dspkg.has_method("set_repack_compression_format"):
			var repack_err: int = int(_dspkg.call("set_repack_compression_format", target_format, target_level))
			applied = repack_err == OK
			if not applied:
				push_warning(LOG_PREFIX + "DSPkg rejected the requested texture codec (" + error_string(repack_err) + "); archive will keep source compression.")
		elif target_format == 0 and _dspkg.has_method("set_repack_uncompressed"):
			_dspkg.set_repack_uncompressed(true)
			applied = true
		if applied:
			print(LOG_PREFIX + "Export-time texture repack target: ", _export_texture_compression)
	if _dspkg.has_method("set_payload_dedup_enabled"):
		_dspkg.set_payload_dedup_enabled(true)

	if _outcome == _policy.OUTCOME_PROTECTED:
		if not _apply_archive_key():
			_cleanup_staging()
			return
		# The key file is a PCK entry only; res://.dspkg/ is never created on disk.
		add_file(KEY_FILE_PATH, _build_key_file(_archive_key), false)

	print(LOG_PREFIX + "Initialized DSPkg staging archive at: ", _staging_dspkg_path)

## Decides the protection outcome once, from the active preset.
##
## The preset is the only authority: the export dialog's encryption toggle, its
## key and its include/exclude filters describe what the PCK will actually
## encrypt. The add-on keeps no cached copy because one plugin instance serves
## every preset of an "Export All" run.
func _resolve_outcome() -> String:
	if not _bundle_dspkg_enabled:
		return _policy.OUTCOME_DISABLED

	var preset: EditorExportPreset = get_export_preset()
	var requested: bool = preset != null and preset.get_encrypt_pck()
	if not requested:
		return _policy.OUTCOME_PLAINTEXT

	# Read only for an emptiness test; the archive key is never derived from it.
	var key_present: bool = not String(preset.get_encryption_key()).strip_edges().is_empty()
	var key_encrypted: bool = _path_is_encrypted(KEY_FILE_PATH)
	if key_present and key_encrypted:
		return _policy.OUTCOME_PROTECTED

	if not key_present:
		_protection_failure_reason = "the preset has no PCK encryption key (set one under Encryption > 'Encryption Key')"
	elif not _filter_matches(preset.get_encryption_in_filter(), KEY_FILE_PATH):
		_protection_failure_reason = KEY_FILE_PATH + " is not encrypted by the preset (add '.dspkg/*' or '*' to Encryption > 'Filters to include files/folders')"
	else:
		_protection_failure_reason = KEY_FILE_PATH + " is not encrypted by the preset because it matches an exclude filter (remove it from Encryption > 'Filters to exclude files/folders')"
	return _policy.OUTCOME_FAILED

## True when the engine would encrypt this path with the active preset.
func _path_is_encrypted(path: String) -> bool:
	var preset: EditorExportPreset = get_export_preset()
	if preset == null:
		return false
	if not _filter_matches(preset.get_encryption_in_filter(), path):
		return false
	return not _filter_matches(preset.get_encryption_ex_filter(), path)

## Replicates the engine matcher: a comma-separated glob list, each entry
## stripped, matched against the full `res://` path and the path without the
## prefix. Exclude wins over include.
func _filter_matches(filter: String, path: String) -> bool:
	for raw_entry in filter.split(",", false):
		var entry := raw_entry.strip_edges()
		if entry.is_empty():
			continue
		if path.matchn(entry) or path.trim_prefix("res://").matchn(entry):
			return true
	return false

## 16-byte recognition tag for a key file, derived rather than stored.
func _key_magic16() -> PackedByteArray:
	var hashing := HashingContext.new()
	hashing.start(HashingContext.HASH_SHA256)
	hashing.update(KEY_MAGIC_LABEL.to_utf8_buffer())
	return hashing.finish().slice(0, 16)

## Random archive key: one value per export, never derived from the PCK key.
func _new_archive_key() -> PackedByteArray:
	return Crypto.new().generate_random_bytes(ARCHIVE_KEY_SIZE)

## Random 64-bit archive id, or 0 when pairing is disabled for local tooling.
## The top bit is cleared so the value stays positive in GDScript and survives
## a ProjectSettings round-trip.
func _new_archive_id() -> int:
	if not _enforce_pairing_enabled:
		return 0
	var bytes := Crypto.new().generate_random_bytes(8)
	var id := bytes.decode_u64(0) & 0x7FFFFFFFFFFFFFFF
	if id == 0:
		id = 1
	return id

## The injected key file: 16-byte magic followed by the 32-byte key.
func _build_key_file(key: PackedByteArray) -> PackedByteArray:
	var key_file := _key_magic16()
	key_file.append_array(key)
	return key_file

## Installs the generated key on the writer so the archive is built encrypted.
func _apply_archive_key() -> bool:
	if not _dspkg.has_method("set_encryption_key_bytes"):
		push_error(LOG_PREFIX + "The loaded DSPkg binary does not support byte-based TOC encryption keys. Rebuild the extension.")
		_dspkg = null
		_archive_failed = true
		return false
	var err: Error = _dspkg.set_encryption_key_bytes(_archive_key)
	if err != OK:
		push_error(LOG_PREFIX + "Failed to configure the archive encryption key: " + error_string(err))
		_dspkg = null
		_archive_failed = true
		return false
	return true

## Applies the optional SteamPipe payload layout before any entry is added.
func _apply_steampipe_alignment() -> void:
	if not _steampipe_1mb_alignment_enabled:
		return
	if not _dspkg.has_method("set_payload_alignment"):
		push_warning(LOG_PREFIX + "Active DSPkg binary does not support 'set_payload_alignment'; archive will use default 512-byte alignment.")
		return
	_dspkg.set_payload_alignment(1048576)
	if _dspkg.has_method("set_bin_packing_enabled"):
		_dspkg.set_bin_packing_enabled(true)
		print(LOG_PREFIX + "SteamPipe 1MB payload bin-packing is ENABLED.")
	else:
		push_warning(LOG_PREFIX + "Active DSPkg binary does not support 'set_bin_packing_enabled'; archive will fall back to strict 1MB alignment.")

## Reads v2/v3 per-mip footprint data so DSPkg can preserve GPU upload layouts.
## v3 GDeflate-inline files share the v2 footprint layout. Chunked v3 files are
## staged with their chunk table into a v5 archive; only Zstd/GACL still has no
## archive representation, so those fall back to the header-only path.
func _read_v2_footprint_metadata(dstex_path: String, source_path: String = "") -> Dictionary:
	if not ClassDB.class_exists("DSTex"):
		return {}
	var dstex: RefCounted = ClassDB.instantiate("DSTex")
	if dstex == null:
		return {}
	var metadata: Dictionary = dstex.read_header(dstex_path)
	var version := int(metadata.get("version", 0))
	if version != 2 and version != 3:
		return {}
	if version == 3:
		# NONE (0) is a payload the v5 archive can stage, so only Zstd/GACL
		# (and any future codec) lacks an archive representation here.
		if int(metadata.get("compression_format", 1)) not in [0, 1, 2] or int(metadata.get("gacl_transform", 0)) != 0:
			push_warning(LOG_PREFIX + "v3 payload in '" + dstex_path + "' uses an unsupported codec or transform; bundling without GPU mip metadata.")
			return {}
	var mip_count := int(metadata.get("mip_count", 0))
	var mip_sizes: PackedInt32Array = metadata.get("mip_sizes", PackedInt32Array())
	var mip_uncompressed_sizes: PackedInt32Array = metadata.get("mip_uncompressed_sizes", PackedInt32Array())
	var mip_row_pitches: PackedInt32Array = metadata.get("mip_row_pitches", PackedInt32Array())
	if mip_count <= 0 or mip_sizes.size() != mip_count or mip_uncompressed_sizes.size() != mip_count or mip_row_pitches.size() != mip_count:
		push_warning(LOG_PREFIX + "Invalid v2 footprint metadata in: " + dstex_path)
		return {}
	# The importer records its codec level in the source .import sidecar, not
	# in the .dstex container. Carry it through staging so repack can skip
	# entries that already use the requested codec and level.
	var source_codec := int(metadata.get("compression_format", 1))
	if source_path != "" and (source_codec == 1 or source_codec == 2):
		var import_path := source_path + ".import"
		if FileAccess.file_exists(import_path):
			var cfg := ConfigFile.new()
			if cfg.load(import_path) == OK:
				var level_key := "compression/gdeflate_level" if source_codec == 1 else "compression/zstd_level"
				metadata["source_codec_level"] = int(cfg.get_value("params", level_key, -1))
	return metadata

## Single writer for the four values the shipped game reads from
## `project.binary` and the runtime sentinel reports.
func _publish_contract() -> void:
	ProjectSettings.set_setting("dsgd_extension/bundle_dspkg", _expect_archive)
	ProjectSettings.set_as_internal("dsgd_extension/bundle_dspkg", true)
	ProjectSettings.set_setting("dsgd_extension/archive_id", _archive_id)
	ProjectSettings.set_as_internal("dsgd_extension/archive_id", true)
	ProjectSettings.set_setting("dsgd_extension/protected", _outcome == _policy.OUTCOME_PROTECTED or _outcome == _policy.OUTCOME_FAILED)
	ProjectSettings.set_as_internal("dsgd_extension/protected", true)
	ProjectSettings.set_setting("dsgd_extension/archive_name", _archive_name)
	ProjectSettings.set_as_internal("dsgd_extension/archive_name", true)

## Marks the archive as failed and keeps the published contract honest.
##
## The partial archive is kept only when at least one texture was already
## skipped from the PCK: those bytes then exist nowhere else, so deleting it
## would lose them. With no entries yet, the staging file is removed and the
## deployed path is cleaned up in `_export_end`.
func _abort_archive(reason: String) -> void:
	_archive_failed = true
	push_error(LOG_PREFIX + reason)
	if _archive_entries.is_empty():
		_dspkg = null
		_cleanup_staging()

## Removes one texture payload from the PCK and promotes the contract on the
## first skip. Republishing here is still in time, because `project.binary` is
## written after the file walk.
func _skip_payload(path: String) -> void:
	_skipped_payloads += 1
	if not _expect_archive and _policy.resolve_bundle_effective(_bundle_dspkg_enabled, _skipped_payloads):
		_expect_archive = true
		_publish_contract()
	skip()

## Adds an imported .dstex resource to the archive when bundling is enabled.
func _export_file(path: String, type: String, features: PackedStringArray) -> void:
	# Standalone archives must never be embedded in the PCK (breaks Win32
	# DirectStorage DMA). Exclude any .dspkg in the project tree regardless
	# of the bundling option.
	if path.ends_with(".dspkg"):
		skip()
		print(LOG_PREFIX + "Excluded standalone archive from PCK: ", path)
		return

	# Never skip .import files: the remap table must reach the PCK so
	# load("res://texture.png") can resolve to the archive entry.
	if path.ends_with(".import"):
		print(LOG_PREFIX + "Preserving remap metadata in PCK: ", path)
		return

	var ext := path.get_extension().to_lower()
	if ext == "tscn" or ext == "scn":
		_exported_scenes.append(path)
		return

	var dstex_path := _resolve_dstex_path(path)
	if dstex_path.is_empty():
		return

	var action: String = _policy.resolve_file_action(_outcome, _archive_failed, _dspkg != null)
	if action == _policy.ACTION_PACK:
		if _export_texture_compression > 0 and ClassDB.class_exists("DSTex"):
			var target_format: int = 0
			match _export_texture_compression:
				1:
					target_format = 1
				2:
					target_format = 2
				3:
					target_format = 0
			var target_level: int = _compression_level_for(target_format)
			var tex_repacker := ClassDB.instantiate("DSTex")
			if tex_repacker != null:
				var source_meta: Dictionary = _read_v2_footprint_metadata(dstex_path, path)
				if source_meta.is_empty():
					source_meta = tex_repacker.read_header(dstex_path)
				var source_format: int = int(source_meta.get("compression_format", 1))
				var source_level: int = int(source_meta.get("source_codec_level", -1))
				# An explicitly uncompressed import stays uncompressed, matching
				# the archive path's behavior.
				if target_format != 0 and source_format == 0:
					return
				var repacked: PackedByteArray = PackedByteArray()
				if tex_repacker.has_method("repack_with_compression_to_buffer"):
					repacked = tex_repacker.call("repack_with_compression_to_buffer", dstex_path, target_format, target_level, source_level)
				elif target_format == 0 and tex_repacker.has_method("repack_uncompressed_to_buffer"):
					repacked = tex_repacker.call("repack_uncompressed_to_buffer", dstex_path)
				if not repacked.is_empty():
					# The engine writes `<path>.import` after the plugin
					# callbacks, so skip() drops it, and remap=false drops the
					# `<path>.remap` alternative: the PCK would then hold the
					# payload with nothing pointing at it. Keep the mapping.
					add_file(dstex_path, repacked, dstex_path != path)
					skip()
					print(LOG_PREFIX + "Repacked .dstex into PCK (format ", target_format, "): ", dstex_path)
					return
				push_warning(LOG_PREFIX + "Failed to repack '" + dstex_path + "' into the PCK; keeping original .dstex.")
		# Intended CPU fallback: let Godot export .dstex directly into the PCK.
		return
	if action == _policy.ACTION_SKIP:
		# The archive is unavailable, so a protected build must not leave a
		# plaintext copy of the payload in the PCK.
		_skip_payload(path)
		return

	var mip_metadata := _read_v2_footprint_metadata(dstex_path, path)
	var add_err: Error = _dspkg.add_texture(path, dstex_path, mip_metadata)
	if add_err != OK:
		_abort_archive("Failed to add texture to archive ('" + path + "' and remap target '" + dstex_path + "'): " + error_string(add_err) + ". DSPkg bundling was aborted.")
		if _outcome != _policy.OUTCOME_PLAINTEXT:
			_skip_payload(path)
		return

	_archive_entries[path] = true

	if dstex_path != path:
		var remapped_add_err: Error = _dspkg.add_texture(dstex_path, dstex_path, mip_metadata)
		if remapped_add_err == OK:
			_archive_entries[dstex_path] = true
		else:
			# The primary entry is already in the archive, so the texture is
			# complete for the loader; only the remapped alias is missing.
			_abort_archive("Failed to add remapped texture entry '" + dstex_path + "': " + error_string(remapped_add_err) + ". DSPkg bundling was aborted.")

	print(LOG_PREFIX + "Added texture to archive: ", path, " (from ", dstex_path, ")")
	# Skip the payload as soon as the primary entry exists, so a later alias
	# failure can never leave the same payload in both containers.
	_skip_payload(path)
	print(LOG_PREFIX + "Skipped texture payload from PCK: ", path)

## Resolves the .dstex file a resource path stands for, or an empty string when
## the path is not a DirectStorage texture payload.
func _resolve_dstex_path(path: String) -> String:
	# Pure resolution lives in the policy script so it is headless-testable
	# without instantiating EditorExportPlugin.
	return _policy.resolve_dstex_path(path)

## Finalizes the archive, renames textures.dspkg.tmp to textures.dspkg, and
## proves a protected archive opens with the key this export generated.
## A failure never leaves a stale archive from an earlier build behind: the
## archive is either removed, so the game fails loudly, or deployed as a
## partial archive when textures were already skipped and exist nowhere else.
## NOTE: Godot does not let an EditorExportPlugin abort the core PCK/exe steps
## from _export_end(), so push_error() here marks the export as failed in the
## log but the remaining core steps still run outside this plugin's control.
## Native DLLs (dsgd_<arch>) are exported flat by Godot itself; the two runtime
## DLLs are repaired by _deploy_runtime_dependencies() when the manifest does not
## declare them.
func _export_end() -> void:
	_sync_notice_files()
	_deploy_runtime_dependencies()
	var dspkg_ok := true
	if _archive_failed:
		dspkg_ok = false
		if _policy.resolve_failure_action(_outcome, _archive_entries.size()) == _policy.ACTION_DELETE:
			# Nothing can be salvaged: a protected build must fail loudly, and
			# an unprotected build with no entries still has every texture in
			# the PCK. Never leave a loadable archive behind either way.
			push_error(LOG_PREFIX + "FATAL: export finished without a usable " + _archive_name + " archive because bundling was aborted. No archive is deployed. See earlier errors for the cause (a likely candidate is out of disk space).")
			_dspkg = null
			_cleanup_staging()
			_remove_file_silent(_target_dspkg_path)
		else:
			# Textures were already skipped from the PCK, so those bytes exist
			# only in the partial archive. Deploy it rather than deleting data.
			push_warning(LOG_PREFIX + "WARNING: bundling was aborted after " + str(_archive_entries.size()) + " texture(s) were added. Deploying a PARTIAL archive; the remaining textures stay in the PCK. Re-export to produce a complete archive.")

	if _core_export_reports_error() and _dspkg != null and not _archive_entries.is_empty():
		# The engine already recorded an export error, almost certainly in the
		# template copy or the PCK write. Deploying now would pair a fresh
		# archive (new archive id) with whatever exe/PCK survived, so fail
		# closed instead. The plugin cannot abort the engine's own steps; the
		# error added at the end is what marks the export failed.
		dspkg_ok = false
		push_error(LOG_PREFIX + "FATAL: the export failed before " + _archive_name + " could be deployed (see the engine export errors above); the archive was not written.")
		_dspkg = null
		_cleanup_staging()
		_remove_file_silent(_target_dspkg_path)
	elif _dspkg != null and _outcome != _policy.OUTCOME_DISABLED and _outcome != _policy.OUTCOME_FAILED and not _archive_entries.is_empty():
		_populate_scene_dependencies()
		var err: Error = _dspkg.finalize()
		if err != OK:
			dspkg_ok = false
			_report_storage_failure("finalize DSPkg staging archive", err, _staging_dspkg_path)
			_cleanup_staging()
			_remove_file_silent(_target_dspkg_path)
		elif _staging_dspkg_path.is_empty() or _target_dspkg_path.is_empty():
			dspkg_ok = false
			push_error(LOG_PREFIX + "FATAL: export directory was lost before finalize; " + _archive_name + " was not deployed.")
		elif not FileAccess.file_exists(_staging_dspkg_path):
			dspkg_ok = false
			push_error(LOG_PREFIX + "FATAL: finalized staging archive is missing at '" + _staging_dspkg_path + "'; " + _archive_name + " was not deployed.")
		else:
			_remove_file_silent(_target_dspkg_path)
			var rename_err := DirAccess.rename_absolute(_staging_dspkg_path, _target_dspkg_path)
			if rename_err == OK:
				print(LOG_PREFIX + "Successfully deployed standalone textures archive to: ", _target_dspkg_path)
				if _outcome == _policy.OUTCOME_PROTECTED:
					dspkg_ok = _verify_written_archive()
			else:
				dspkg_ok = false
				_report_storage_failure("rename staging archive to " + _target_dspkg_path.get_file(), rename_err, _target_dspkg_path)
				_cleanup_staging()
				_remove_file_silent(_target_dspkg_path)
	elif not _archive_failed and _dspkg != null and _outcome != _policy.OUTCOME_DISABLED and _outcome != _policy.OUTCOME_FAILED:
		print(LOG_PREFIX + "Export finished. No DirectStorage (.dstex) textures were found to bundle.")

	var pack_ok := true
	if _outcome == _policy.OUTCOME_PROTECTED:
		pack_ok = _verify_pack_protection()
	_dspkg = null
	_cleanup_staging()
	_cleanup_legacy_user_temp()
	_clear_archive_key()
	if not dspkg_ok:
		var detail := ""
		if _outcome == _policy.OUTCOME_FAILED and not _protection_failure_reason.is_empty():
			detail = "Protection was requested but cannot be delivered: %s; %s was not deployed." % [_protection_failure_reason, _archive_name]
		_mark_export_failed(detail)
		return
	if not pack_ok:
		_mark_export_failed(_pack_failure_detail)
		return


func _has_runtime_dlls() -> bool:
	# Both DLLs are required: they load as a pair, so a half install is not a
	# usable runtime for licensing, validation, or deployment either.
	return _policy.missing_runtime_dependencies(ProjectSettings.globalize_path(_runtime_bin_dir())).is_empty()


## The per-architecture source directory of the installed DirectStorage runtime.
## Presets without an explicit architecture feature keep the historical x64
## default.
func _runtime_bin_dir() -> String:
	var arch := "arm64" if _export_features.has("arm64") else "x64"
	return ADDON_RUNTIME_BIN.path_join(arch)


## Deploys the DirectStorage runtime DLLs into the export root when the shipped
## .gdextension manifest does not declare them.
##
## Godot copies the [dependencies] entries of the manifest as shared objects
## during the file walk, before _export_end() runs, and the platform places them
## flat in the export root (an empty target). A file still absent here was
## therefore never declared for this target: a distribution build that may not
## bundle Microsoft's redistributables ships the manifest without that section.
## Testing the export directory is what makes this work without parsing the
## manifest (which variant is installed is not observable at export time) and
## without a build flag that can drift from it. A file the engine already
## deployed is never rewritten, so a code-signed copy keeps its signature.
##
## Best effort on purpose: the extension loads without the runtime and falls back
## to software decompression, so a failed copy is reported without failing the
## export.
func _deploy_runtime_dependencies() -> void:
	if not _is_windows_export or _target_export_dir.is_empty():
		return
	if _target_export_path.get_extension().to_lower() == "zip":
		# A ZIP export places shared objects inside the archive; a DLL written
		# beside the archive would never sit next to an executable.
		return
	var source_dir := ProjectSettings.globalize_path(_runtime_bin_dir())
	var result: Dictionary = _policy.deploy_runtime_dependencies(source_dir, _target_export_dir)
	var copied: PackedStringArray = result.get("copied", PackedStringArray())
	if not copied.is_empty():
		print(LOG_PREFIX + "Deployed DirectStorage runtime DLL(s) beside the executable: ", ", ".join(copied), " (from ", source_dir, ")")
	var failed: Dictionary = result.get("failed", {})
	for file_name in failed:
		push_error(LOG_PREFIX + "Failed to copy DirectStorage runtime DLL '" + String(file_name) + "' into the export directory: " + error_string(int(failed[file_name])) + ". The exported build will not find the runtime beside the executable.")
	var missing: PackedStringArray = result.get("missing", PackedStringArray())
	if not missing.is_empty():
		push_warning(LOG_PREFIX + "DirectStorage runtime DLL(s) could not be deployed: " + ", ".join(missing) + " missing from '" + source_dir + "'. Install the runtime through Tools > DSGD Tools... > Manage DirectStorage Runtime; without it the exported build falls back to software decompression.")


## The runtime is redistributed under Microsoft's license. Whenever runtime DLLs
## are present without a DirectStorage license file written to the export
## (whether the option is disabled or the runtime texts could not be resolved),
## print a reminder: this is an informational obligation on the game developer.
func _notice_runtime_license(runtime_license_written: bool = false) -> void:
	if not _is_windows_export or runtime_license_written or not _has_runtime_dlls():
		return
	print(LOG_PREFIX + "NOTICE: dstorage.dll and dstoragecore.dll are Microsoft DirectStorage redistributables governed by Microsoft's license. Microsoft's own NuGet build targets copy only the DLLs; the license texts travel in the runtime package. You remain responsible for your distribution terms.")


## Reconciles the notice files in the export directory with this preset.
##
## Managed files are removed first, then the enabled set is written, so an
## option turned off (or a merge-mode switch) cannot leave a stale file behind.
## Missing sources and failed writes are warnings, not export failures: the
## binaries remain usable and a text file is not worth failing a build over.
func _sync_notice_files() -> void:
	if _target_export_dir.is_empty():
		if _include_dsgd_license_file or _include_directstorage_license_file:
			push_warning(LOG_PREFIX + "License files are enabled but the export directory is unknown; no license file was deployed.")
		_notice_runtime_license(false)
		return

	_remove_managed_notice_files()

	var written: PackedStringArray = []
	var merged_runtime := false
	var runtime_license_written := false

	var dsgd_sections: Array[Dictionary] = []
	if _include_dsgd_license_file:
		dsgd_sections = _collect_dsgd_license_sections()

	var runtime_texts: Dictionary = {}
	if _include_directstorage_license_file:
		runtime_texts = _resolve_directstorage_texts()

	if _include_dsgd_license_file and not dsgd_sections.is_empty():
		var merge_runtime := _merge_license_files and not runtime_texts.is_empty()
		if merge_runtime:
			dsgd_sections.append_array(_collect_directstorage_sections(runtime_texts))
		var header := _notice_header("DSGD - license and notices", dsgd_sections, true)
		if _write_notice_file(_target_export_dir.path_join(DSGD_LICENSE_EXPORT_NAME), _compose_notice_file(header, dsgd_sections)):
			written.append(DSGD_LICENSE_EXPORT_NAME)
			merged_runtime = merge_runtime
			runtime_license_written = merged_runtime
	elif _include_dsgd_license_file:
		push_warning(LOG_PREFIX + "The DSGD license file is enabled but neither '" + ADDON_LICENSE_SOURCE + "' nor '" + THIRD_PARTY_NOTICES_SOURCE + "' could be read. No file was written.")

	if _include_directstorage_license_file and not merged_runtime:
		if runtime_texts.is_empty():
			var action := "Reinstall the runtime" if _has_runtime_dlls() else "Install a runtime"
			push_warning(LOG_PREFIX + "The DirectStorage license file is enabled but the runtime texts could not be resolved. " + action + " through Tools > DSGD Tools... > Manage DirectStorage Runtime, or disable dsgd_extension/include_directstorage_license_file.")
		else:
			var runtime_sections := _collect_directstorage_sections(runtime_texts)
			var header := _notice_header("DirectStorage - license and notices", runtime_sections)
			if _write_notice_file(_target_export_dir.path_join(DIRECTSTORAGE_LICENSE_EXPORT_NAME), _compose_notice_file(header, runtime_sections)):
				written.append(DIRECTSTORAGE_LICENSE_EXPORT_NAME)
				runtime_license_written = true

	if written.is_empty():
		print(LOG_PREFIX + "Notices: none (managed license files removed).")
	elif merged_runtime:
		print(LOG_PREFIX + "Notices: ", DSGD_LICENSE_EXPORT_NAME, " (DirectStorage runtime texts merged).")
	else:
		print(LOG_PREFIX + "Notices: ", ", ".join(written), ".")

	_notice_runtime_license(runtime_license_written)


## Project license and the components inside the native DSGD extension DLL. Both describe the same
## artifact, so they are one file; a reader never needs one without the other.
static func _collect_dsgd_license_sections() -> Array[Dictionary]:
	var sections: Array[Dictionary] = []
	var license_data := _read_notice_source(ADDON_LICENSE_SOURCE)
	if license_data.is_empty():
		push_warning(LOG_PREFIX + "DSGD license text is missing at '" + ADDON_LICENSE_SOURCE + "'. Run a build to copy LICENSE from the repository root.")
	else:
		sections.append({"title": "DSGD license (MPL-2.0)", "data": license_data})
	var mit_data := _read_notice_source(ADDON_LICENSE_MIT_SOURCE)
	if mit_data.is_empty():
		push_warning(LOG_PREFIX + "DSGD MIT license text is missing at '" + ADDON_LICENSE_MIT_SOURCE + "'. Run a build to copy LICENSE-MIT from the repository root.")
	else:
		sections.append({"title": "DSGD runtime GDScript license (MIT)", "data": mit_data})
	var notices_data := _read_notice_source(THIRD_PARTY_NOTICES_SOURCE)
	if notices_data.is_empty():
		push_warning(LOG_PREFIX + "Third-party notices are missing at '" + THIRD_PARTY_NOTICES_SOURCE + "'. Run a build to copy it from the repository root.")
	else:
		sections.append({"title": "Third-party components of the DSGD native library", "data": notices_data})
	return sections


## Microsoft's LICENSE.txt and NOTICES.txt, in the package's own document order.
func _collect_directstorage_sections(runtime: Dictionary) -> Array[Dictionary]:
	var sections: Array[Dictionary] = []
	var version := String(runtime.get("version", "unknown"))
	var license_data := _read_notice_source(String(runtime.get("license_path", "")))
	if license_data.is_empty():
		push_warning(LOG_PREFIX + "Could not read the DirectStorage runtime license text for version " + version + ".")
	else:
		sections.append({"title": "Microsoft DirectStorage runtime license (version %s)" % version, "data": license_data})
	var notices_data := _read_notice_source(String(runtime.get("notices_path", "")))
	if notices_data.is_empty():
		push_warning(LOG_PREFIX + "Could not read the DirectStorage runtime notices for version " + version + ".")
	else:
		sections.append({"title": "Microsoft DirectStorage runtime third-party notices (version %s)" % version, "data": notices_data})
	return sections


## Resolves the texts for the runtime that is actually installed. The active
## version marker is authoritative; with no marker, a single version directory
## is unambiguous enough to use. Ambiguous installs are skipped rather than
## guessed, because shipping the wrong version's terms is worse than none.
func _resolve_directstorage_texts(warn_on_failure: bool = true) -> Dictionary:
	var active_version := _read_active_runtime_version()
	var candidates: PackedStringArray = []
	if not active_version.is_empty():
		candidates.append(RUNTIME_VERSIONS_DIR.path_join(active_version))

	var versions_dir := DirAccess.open(ProjectSettings.globalize_path(RUNTIME_VERSIONS_DIR))
	if versions_dir != null:
		for sub_dir in versions_dir.get_directories():
			var candidate := RUNTIME_VERSIONS_DIR.path_join(sub_dir)
			if not candidates.has(candidate):
				candidates.append(candidate)

	var found: Array[Dictionary] = []
	for candidate in candidates:
		var license_path := ProjectSettings.globalize_path(candidate.path_join(RUNTIME_LICENSE_FILE))
		var notices_path := ProjectSettings.globalize_path(candidate.path_join(RUNTIME_NOTICES_FILE))
		if FileAccess.file_exists(license_path) and FileAccess.file_exists(notices_path):
			found.append({
				"version": candidate.get_file(),
				"license_path": license_path,
				"notices_path": notices_path,
			})

	if found.is_empty():
		return {}
	if not active_version.is_empty():
		for entry in found:
			if String(entry["version"]) == active_version:
				return entry
		if warn_on_failure:
			push_warning(LOG_PREFIX + "The active DirectStorage runtime '" + active_version + "' has no license texts at '" + RUNTIME_VERSIONS_DIR + "'. No runtime license file was written.")
		return {}
	if found.size() == 1:
		return found[0]
	if warn_on_failure:
		var names := PackedStringArray()
		for entry in found:
			names.append(String(entry["version"]))
		push_warning(LOG_PREFIX + "Multiple DirectStorage runtime versions carry license texts (" + ", ".join(names) + ") and none is marked active. Set an active runtime through Manage DirectStorage Runtime; no runtime license file was written.")
	return {}


func _read_active_runtime_version() -> String:
	var path := ProjectSettings.globalize_path(RUNTIME_ACTIVE_PATH)
	if not FileAccess.file_exists(path):
		return ""
	var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(path))
	if typeof(parsed) != TYPE_DICTIONARY:
		return ""
	var data: Dictionary = parsed
	return String(data.get("active", ""))


static func _notice_header(title: String, sections: Array[Dictionary], include_source_notice: bool = false) -> PackedStringArray:
	var lines := PackedStringArray()
	lines.append(title)
	lines.append(NOTICE_SEPARATOR)
	lines.append("Generated by the DSGD exporter. Do not edit.")
	if include_source_notice:
		lines.append("Source code (MPL-2.0): " + DSGD_SOURCE_URL)
		lines.append("If this build ships a modified copy of DSGD, contact the distributor for the modified MPL-2.0 source files.")
	lines.append("")
	for index in sections.size():
		lines.append("  %d. %s" % [index + 1, String(sections[index]["title"])])
	lines.append(NOTICE_SEPARATOR)
	return lines


## Concatenates the documents byte-for-byte. No timestamp: two exports of the
## same inputs must produce identical files.
static func _compose_notice_file(header: PackedStringArray, sections: Array[Dictionary]) -> PackedByteArray:
	var output := PackedByteArray()
	output.append_array(("\n".join(header) + "\n").to_utf8_buffer())
	for section in sections:
		output.append_array(("\n" + NOTICE_SEPARATOR + "\n").to_utf8_buffer())
		output.append_array((String(section["title"]) + "\n").to_utf8_buffer())
		output.append_array((NOTICE_SEPARATOR + "\n\n").to_utf8_buffer())
		var data: PackedByteArray = section["data"]
		output.append_array(data)
		output.append_array("\n".to_utf8_buffer())
	return output


## Reads a notice source as bytes so its text stays verbatim. A UTF-8 BOM is
## stripped: it would otherwise land in the middle of a concatenated file.
static func _read_notice_source(path: String) -> PackedByteArray:
	if path.is_empty():
		return PackedByteArray()
	var global_path := ProjectSettings.globalize_path(path) if path.begins_with("res://") else path
	if not FileAccess.file_exists(global_path):
		return PackedByteArray()
	var data := FileAccess.get_file_as_bytes(global_path)
	if data.size() >= 3 and data[0] == 0xEF and data[1] == 0xBB and data[2] == 0xBF:
		data = data.slice(3)
	return data


func _write_notice_file(target: String, data: PackedByteArray) -> bool:
	var file := FileAccess.open(target, FileAccess.WRITE)
	if file == null:
		push_warning(LOG_PREFIX + "Could not open '" + target + "' for writing: " + error_string(FileAccess.get_open_error()) + ".")
		return false
	file.store_buffer(data)
	var write_error := file.get_error()
	file.close()
	if write_error != OK:
		push_warning(LOG_PREFIX + "Failed to write '" + target + "': " + error_string(write_error) + ".")
		return false
	return true


## Removes every exporter-owned notice name, including the retired one, before
## the current settings write their set. Exact names only: a game's own
## LICENSE.txt / NOTICES.txt must never be touched.
func _remove_managed_notice_files() -> void:
	var managed: PackedStringArray = [
		DSGD_LICENSE_EXPORT_NAME,
		DIRECTSTORAGE_LICENSE_EXPORT_NAME,
		LEGACY_THIRD_PARTY_NOTICES_EXPORT_NAME,
	]
	for file_name in managed:
		var target := _target_export_dir.path_join(file_name)
		if not FileAccess.file_exists(target):
			continue
		var remove_error := DirAccess.remove_absolute(target)
		if remove_error != OK and FileAccess.file_exists(target):
			push_warning(LOG_PREFIX + "Could not remove stale license file '" + target + "': " + error_string(remove_error) + ".")


func _option_bool(option: StringName, default_value: bool) -> bool:
	var value: Variant = get_option(option)
	if value == null and option == OPTION_INCLUDE_DSGD_LICENSE_FILE:
		value = get_option(OPTION_LEGACY_INCLUDE_THIRD_PARTY_NOTICES)
	if value == null:
		return default_value
	return bool(value)


func _option_int(option: StringName, default_value: int) -> int:
	var value: Variant = get_option(option)
	if value == null:
		return default_value
	return int(value)


## One shared level setting serves both recompress targets. GDeflate tops out
## at 12, so clamp and warn instead of silently changing the preset value.
func _compression_level_for(p_format: int) -> int:
	var level: int = clampi(_texture_recompress_level, 1, 19)
	if p_format == 1 and level > 12:
		push_warning(LOG_PREFIX + "Texture compression level ", level, " exceeds GDeflate's maximum of 12; using 12.")
		return 12
	return level


## Wipes the per-export key buffer. Safe to call more than once: the native key
## scope has already copied the bytes by the time verification ends.
func _clear_archive_key() -> void:
	_archive_key.fill(0)


## Writer round-trip: install the key this export generated as a scoped global
## override, then open the archive that was just deployed with it and the
## published archive id.
##
## `open()` compares the header key id and authenticates the TOC, so an OK here
## proves the archive and the key belong to the same export. A failure marks the
## export failed but keeps the structurally valid archive. The scope restores
## the previous key state on every exit, so a developer's preview key survives;
## clearing with an empty string would have discarded it.
func _verify_written_archive() -> bool:
	var bridge: GDScript = _get_dspkg_static()
	if bridge == null:
		return false
	if not ClassDB.class_has_method("DSPkg", "begin_global_key_scope", true) or not ClassDB.class_has_method("DSPkg", "end_global_key_scope", true):
		push_error(LOG_PREFIX + "The loaded DSPkg binary does not support scoped archive keys. Rebuild the extension.")
		return false

	var token: int = int(bridge.call("begin_key_scope", _archive_key))
	if token == 0:
		push_error(LOG_PREFIX + "Failed to scope the generated archive key; the written archive cannot be verified.")
		return false

	var result: bool = _verify_written_archive_inner(bridge)
	if not bool(bridge.call("end_key_scope", token)):
		push_error(LOG_PREFIX + "Failed to restore the previous archive key state.")
		return false
	_clear_archive_key()
	return result


## The body of the round trip, with no key lifetime responsibilities: the caller
## owns the scope token and restores it on both success and failure.
func _verify_written_archive_inner(bridge: GDScript) -> bool:
	var key_id: String = String(bridge.call("get_global_key_id"))
	if key_id.is_empty():
		push_error(LOG_PREFIX + "The generated archive key is not active; the written archive cannot be verified.")
		return false

	var reader: RefCounted = ClassDB.instantiate("DSPkg")
	if reader == null:
		push_error(LOG_PREFIX + "Failed to create a DSPkg reader for the writer round-trip.")
		return false
	var err: Error = reader.open(_target_dspkg_path, _archive_id)
	if err != OK:
		push_error(LOG_PREFIX + "The written archive does not open with the generated key and archive id: " + error_string(err))
		return false

	print(LOG_PREFIX + "Writer round-trip verified (key id: ", key_id, ", entries: ", reader.get_entry_count(), ").")
	return true

## Loads the static key bridge once per export, only when the native class is
## registered.
func _get_dspkg_static() -> GDScript:
	if _dspkg_static != null:
		return _dspkg_static
	if _dspkg_static_unavailable:
		return null
	if not ClassDB.class_exists("DSPkg"):
		_dspkg_static_unavailable = true
		push_warning(LOG_PREFIX + "The DSPkg class is not available; the generated key cannot be installed.")
		return null
	var script := load(DSPKG_STATIC_PATH) as GDScript
	if script == null:
		_dspkg_static_unavailable = true
		push_error(LOG_PREFIX + "Failed to load the static DSPkg bridge at: " + DSPKG_STATIC_PATH)
		return null
	_dspkg_static = script
	return script

## Removes the per-export staging file (textures.dspkg.tmp) in the target
## export directory. A rename needs no extra disk space, so normally nothing
## is left behind; this covers finalize/rename failures and interruptions.
func _cleanup_staging() -> void:
	_remove_file_silent(_staging_dspkg_path)

## Removes the pre-direct-write temp artifact on C:, if a previous version
## left one behind. Best-effort migration cleanup only.
func _cleanup_legacy_user_temp() -> void:
	if not FileAccess.file_exists(LEGACY_TEMP_DSPKG_PATH):
		return
	var global_path := ProjectSettings.globalize_path(LEGACY_TEMP_DSPKG_PATH)
	var remove_err := DirAccess.remove_absolute(global_path)
	if remove_err != OK and FileAccess.file_exists(LEGACY_TEMP_DSPKG_PATH):
		push_warning(LOG_PREFIX + "Could not remove legacy temporary archive '" + LEGACY_TEMP_DSPKG_PATH + "': " + error_string(remove_err) + ". Remove it before the next export.")

func _remove_file_silent(abs_path: String) -> void:
	if abs_path.is_empty() or not FileAccess.file_exists(abs_path):
		return
	DirAccess.remove_absolute(abs_path)

## Best-effort free-space query for an absolute directory. Returns bytes free,
## or -1 when the engine build does not expose DirAccess.get_space_left().
func _get_free_space_bytes(abs_dir: String) -> int:
	if abs_dir.is_empty():
		return -1
	if not DirAccess.dir_exists_absolute(abs_dir):
		return -1
	var probe: DirAccess = DirAccess.open(abs_dir)
	if probe == null:
		return -1
	if not probe.has_method("get_space_left"):
		return -1
	var free_value: Variant = probe.call("get_space_left")
	if typeof(free_value) == TYPE_INT:
		return int(free_value)
	return -1

func _format_bytes(bytes_value: int) -> String:
	if bytes_value < 0:
		return "unknown"
	var value := float(bytes_value)
	if value < 1024.0:
		return str(bytes_value) + " B"
	value /= 1024.0
	if value < 1024.0:
		return "%.1f KiB" % value
	value /= 1024.0
	if value < 1024.0:
		return "%.1f MiB" % value
	value /= 1024.0
	return "%.2f GiB" % value

## Early warning when the target drive is nearly full. The final archive size is
## only known at finalize() time, so this cannot abort the export; it estimates
## the artifact set this export rewrites (the previous files are the best
## predictor available at begin time) and names the drive and the free bytes
## before the engine's template/PCK writes consume them.
func _warn_if_low_disk_space(abs_dir: String) -> void:
	const WARN_THRESHOLD_BYTES: int = 1024 * 1024 * 1024
	const HEADROOM_BYTES: int = 256 * 1024 * 1024
	var free_bytes := _get_free_space_bytes(abs_dir)
	if free_bytes < 0:
		return
	var rewrite_bytes := _estimate_rewrite_bytes()
	print(LOG_PREFIX + "Free space on export drive: ", _format_bytes(free_bytes), " (", abs_dir, ")")
	if rewrite_bytes > 0:
		print(LOG_PREFIX + "Previous exe/PCK/archive in the target directory total ", _format_bytes(rewrite_bytes), "; this export rewrites them.")
	if free_bytes < WARN_THRESHOLD_BYTES or free_bytes < rewrite_bytes + HEADROOM_BYTES:
		push_warning(LOG_PREFIX + "Low disk space: only " + _format_bytes(free_bytes) + " free at '" + abs_dir + "'. This export rewrites about " + _format_bytes(rewrite_bytes) + " of exe/PCK/archive plus " + _format_bytes(HEADROOM_BYTES) + " of headroom. Free up space before the export fails with file-write errors.")

## Best-effort size of the artifact set this export overwrites in the target
## directory. Zero means "first export" (nothing to measure), in which case only
## the flat threshold applies. The previous files predict the next export well,
## because an export rewrites the same template, PCK and archive names.
func _estimate_rewrite_bytes() -> int:
	if _target_export_path.is_empty():
		return 0
	var total := _file_size_or_zero(_target_export_path)
	total += _file_size_or_zero(_target_export_path.get_basename() + ".console.exe")
	total += _file_size_or_zero(_target_dspkg_path)
	if not _preset_embeds_pck():
		total += _file_size_or_zero(_target_export_path.get_basename() + ".pck")
	return total

## The embedded-PCK preset writes the pack inside the executable, so the
## estimate must not count a sibling .pck that will never be written.
func _preset_embeds_pck() -> bool:
	var preset: EditorExportPreset = get_export_preset()
	if preset == null:
		return false
	return bool(preset.get("binary_format/embed_pck"))

func _file_size_or_zero(path: String) -> int:
	if path.is_empty() or not FileAccess.file_exists(path):
		return 0
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		return 0
	var size := int(file.get_length())
	file.close()
	return size

## True when the engine recorded an export error for THIS run. The platform's
## message list is the same signal EditorExportPlatform::fill_log_messages uses
## to mark the result dialog "Failed.". Only messages added after _export_begin
## count, so an accumulated list (CLI exports, "Export All" reuse) cannot leak
## an earlier run's error into this one.
func _core_export_reports_error() -> bool:
	var platform: EditorExportPlatform = get_export_platform()
	if platform == null:
		return false
	if not platform.has_method("get_message_count") or not platform.has_method("get_message_type"):
		return false
	var count: int = platform.get_message_count()
	for index in range(_platform_messages_at_begin, count):
		if int(platform.get_message_type(index)) >= int(EditorExportPlatform.EXPORT_MESSAGE_ERROR):
			return true
	return false

## An EditorExportPlugin cannot abort the engine's PCK/exe steps, so without
## this the result dialog would report success for an export that deployed no
## archive. An EXPORT_MESSAGE_ERROR makes fill_log_messages report "Failed.";
## the artifact set is already fail-closed (no archive was deployed).
func _mark_export_failed(detail: String = "") -> void:
	var platform: EditorExportPlatform = get_export_platform()
	if platform == null or not platform.has_method("add_message"):
		return
	var text := detail if not detail.is_empty() else (
			"The DirectStorage archive step failed; " + _archive_name + " was not deployed (see the errors above).")
	platform.add_message(EditorExportPlatform.EXPORT_MESSAGE_ERROR, "DirectStorage", text)


func _resolve_pack_path() -> String:
	if _target_export_path.is_empty():
		return ""
	var extension := _target_export_path.get_extension().to_lower()
	if extension == "zip":
		return ""
	# The embedded pack is inside the executable. At _export_end the engine may
	# still be using a temporary executable name (for example game.tmp); that is
	# the file the scan core must read at this point, not a sibling .pck.
	if _preset_embeds_pck():
		return _target_export_path
	if extension == "pck":
		return _target_export_path
	return _target_export_path.get_basename() + ".pck"


func _report_pack_unverified(text: String) -> void:
	push_warning(LOG_PREFIX + text)
	var platform: EditorExportPlatform = get_export_platform()
	if platform != null and platform.has_method("add_message"):
		platform.add_message(EditorExportPlatform.EXPORT_MESSAGE_WARNING, "DirectStorage", text)


func _verify_pack_protection() -> bool:
	_pack_failure_detail = ""
	var verify: GDScript = _load_verifier()
	if verify == null:
		# A preset that disabled the scan did not promise anything, so a missing
		# helper is a warning there and a failure only where verification was on.
		if not _verify_pack_enabled:
			_report_pack_unverified("Pack verification is disabled and the verifier script is missing; nothing was checked.")
			return true
		_pack_failure_detail = "The exported PCK could not be verified: the pack verifier script is missing. Treat this build as unprotected."
		push_error(LOG_PREFIX + _pack_failure_detail)
		return false
	if not _verify_pack_enabled:
		var off: Dictionary = verify.call("skipped", "disabled_by_setting")
		print(LOG_PREFIX + String(verify.call("format_line", off, _target_export_path)))
		_report_pack_unverified("Pack verification is disabled in this preset; the exported PCK was not scanned, so this build is not verified.")
		return true
	var pack_path: String = _resolve_pack_path()
	var result: Dictionary
	if _preset_embeds_pck():
		# A .tmp executable is the live artifact while _export_end runs. If the
		# engine already renamed it, fall back to the final .exe. Only platforms
		# where neither can be resolved stay unverified.
		if not pack_path.is_empty() and not FileAccess.file_exists(pack_path):
			var final_path := pack_path.get_basename() + ".exe"
			if FileAccess.file_exists(final_path):
				pack_path = final_path
		if pack_path.is_empty() or not FileAccess.file_exists(pack_path):
			result = verify.call("unverified", "embedded_pck")
		else:
			result = verify.call("verify_pack", pack_path)
	elif pack_path.is_empty():
		pack_path = _target_export_path
		result = verify.call("skipped", "zip_export")
	else:
		result = verify.call("verify_pack", pack_path)
	print(LOG_PREFIX + String(verify.call("format_line", result, pack_path)))
	# ok means "nothing to fail on", not "verified": unverified/skipped are named
	# in the status word and never counted as verified.
	if bool(result.get("ok", false)):
		if String(result.get("status", "")) == "unverified":
			_report_pack_unverified("The PCK is embedded in the executable; the pack scan cannot read it, so PCK protection is not verified for this build.")
		return true
	_pack_failure_detail = "The exported PCK failed verification (reason: %s). Do not distribute this build as a protected build; see the PACK_VERIFY line above." % String(result.get("reason", "unknown"))
	push_error(LOG_PREFIX + _pack_failure_detail)
	return false

func _is_disk_space_error(err: Error) -> bool:
	return err == ERR_FILE_CANT_WRITE or err == ERR_FILE_CANT_OPEN or err == ERR_CANT_CREATE or err == FAILED

## Explicit failure report that names disk space as the likely cause (with
## free bytes and staging size when known) instead of a generic write error.
func _report_storage_failure(stage: String, err: Error, abs_path: String) -> void:
	var free_bytes := _get_free_space_bytes(_target_export_dir)
	var staging_bytes := -1
	if not _staging_dspkg_path.is_empty() and FileAccess.file_exists(_staging_dspkg_path):
		var probe := FileAccess.open(_staging_dspkg_path, FileAccess.READ)
		if probe != null and probe.is_open():
			staging_bytes = int(probe.get_length())
			probe.close()
	var detail := LOG_PREFIX + "FATAL: failed to " + stage + " ('" + abs_path + "'): " + error_string(err)
	if _is_disk_space_error(err):
		detail += ". This is most likely OUT OF DISK SPACE on the export drive"
		if not _target_export_dir.is_empty():
			detail += " ('" + _target_export_dir + "'"
			if free_bytes >= 0:
				detail += ", free: " + _format_bytes(free_bytes)
			detail += ")"
		if staging_bytes >= 0:
			detail += "; staging archive size: " + _format_bytes(staging_bytes)
		detail += ". Free up space (the PCK + exe + textures.dspkg together need several hundred MiB), delete any partial textures.dspkg / textures.dspkg.tmp, and re-export."
	else:
		detail += ". Verify the export directory is writable and not locked by another process"
		if free_bytes >= 0:
			detail += " (free space: " + _format_bytes(free_bytes) + " at '" + _target_export_dir + "')"
		detail += "."
	detail += " Partial archives were removed."
	push_error(detail)


static func _resolve_scene_dep_path(raw_dep: String) -> String:
	var path: String = raw_dep.strip_edges()
	if path.is_empty():
		return ""
	# ResourceLoader.get_dependencies() can return "uid://<id>::::<res://path>"
	# (Godot 4.7, add_types false) or "res://res.tscn::<type>" (add_types true).
	# Split on every "::" and keep the last segment that is a real path, so a
	# sub-resource index or type suffix never replaces the owning file. Before
	# this, the four-colon form produced "::res://..." and every scene indexed
	# zero dependencies.
	var parts: PackedStringArray = path.split("::")
	if parts.size() > 1:
		path = String()
		for i in range(parts.size() - 1, -1, -1):
			var candidate: String = parts[i].strip_edges()
			if candidate.begins_with("res://") or candidate.begins_with("uid://"):
				path = candidate
				break
		if path.is_empty():
			path = parts[0].strip_edges()
	if path.begins_with("uid://"):
		var uid: int = ResourceUID.text_to_id(path)
		if uid != ResourceUID.INVALID_ID and ResourceUID.has_id(uid):
			return ResourceUID.get_id_path(uid)
		return ""
	return path


const SCRIPT_PRELOAD_PATTERN: String = "preload\\s*\\(\\s*(['\"])((?:res|uid)://[^'\"\\n]+)\\1\\s*\\)"


## Godot 4.x GDScriptParser::get_dependencies() is a stub, so
## ResourceLoader.get_dependencies() reports nothing for .gd scripts. Scan literal
## preload() paths directly so resources behind a script (SpriteFrames .tres and
## their textures) remain reachable from a scene's dependency walk.
static func _script_preload_paths(script_path: String) -> PackedStringArray:
	var file: FileAccess = FileAccess.open(script_path, FileAccess.READ)
	if file == null:
		return PackedStringArray()
	var source: String = file.get_as_text()
	file.close()
	if source.is_empty():
		return PackedStringArray()
	var regex: RegEx = RegEx.new()
	var compile_error: Error = regex.compile(SCRIPT_PRELOAD_PATTERN)
	if compile_error != OK:
		push_warning("[dsgd Extension] Preload scan pattern failed to compile for '" + script_path + "': " + error_string(compile_error) + ".")
		return PackedStringArray()
	var out := PackedStringArray()
	for entry in regex.search_all(source):
		var match_start: int = entry.get_start()
		var line_start: int = source.rfind("\n", maxi(0, match_start - 1)) + 1
		if source.substr(line_start, match_start - line_start).strip_edges().begins_with("#"):
			continue
		var dep := _resolve_scene_dep_path(entry.get_string(2))
		if not dep.is_empty():
			out.append(dep)
	return out


func _collect_scene_archive_deps(scene_path: String) -> PackedStringArray:
	return _collect_archive_deps(scene_path, _archive_entries)


static func _collect_archive_deps(scene_path: String, archive_entries: Dictionary) -> PackedStringArray:
	const TRAVERSABLE_EXTS: PackedStringArray = ["tscn", "scn", "tres", "res", "material", "godot", "glb", "gltf", "lmbake", "gd"]
	var found: Dictionary = {}
	var visited: Dictionary = {}
	var stack: Array[String] = [_resolve_scene_dep_path(scene_path)]
	while not stack.is_empty():
		var current: String = stack.pop_back()
		if current.is_empty() or visited.has(current):
			continue
		visited[current] = true
		if not ResourceLoader.exists(current):
			continue
		var dep_paths := PackedStringArray()
		for dep in ResourceLoader.get_dependencies(current):
			dep_paths.append(_resolve_scene_dep_path(String(dep)))
		var engine_dep_count: int = dep_paths.size()
		if current.get_extension().to_lower() == "gd":
			dep_paths.append_array(_script_preload_paths(current))
		for i in range(dep_paths.size()):
			var dep_path: String = dep_paths[i]
			if dep_path.is_empty() or visited.has(dep_path):
				continue
			if i >= engine_dep_count and not ResourceLoader.exists(dep_path):
				push_warning("[dsgd Extension] Preload target '" + dep_path + "' from '" + current + "' does not exist; skipping.")
				continue
			if archive_entries.has(dep_path):
				found[dep_path] = true
			elif TRAVERSABLE_EXTS.has(dep_path.get_extension().to_lower()):
				stack.push_back(dep_path)
	var out := PackedStringArray(found.keys())
	out.sort()
	return out


func _populate_scene_dependencies() -> void:
	if _dspkg == null or _exported_scenes.is_empty() or not _dspkg.has_method("set_scene_dependencies"):
		return
	var boot_set_value: Variant = ProjectSettings.get_setting("dsgd_extension/prewarm_boot_set", {})
	var boot_set: Dictionary = boot_set_value if boot_set_value is Dictionary else {}
	var boot_source: String = String(ProjectSettings.get_setting("dsgd_extension/prewarm_boot_source", "off")).strip_edges().to_lower()
	var manifest_scenes: Dictionary = _load_prewarm_boot_manifest(boot_source)
	var can_sequence: bool = _dspkg.has_method("set_prewarm_sequence")
	var indexed_count: int = 0
	var sequence_count: int = 0
	var sequence_sources: Dictionary = {}
	for scene_path in _exported_scenes:
		var deps := _collect_scene_archive_deps(scene_path)
		if deps.is_empty():
			continue
		if _dspkg.call("set_scene_dependencies", scene_path, deps) == OK:
			indexed_count += 1
		if can_sequence:
			var boot := _resolve_prewarm_boot(scene_path, deps, boot_set, manifest_scenes, boot_source, sequence_sources)
			var sequence := _build_prewarm_sequence(scene_path, deps, boot)
			if int(sequence["boot_count"]) > 0 and _dspkg.call("set_prewarm_sequence", scene_path, sequence["paths"], int(sequence["boot_count"])) == OK:
				sequence_count += 1
	if indexed_count > 0:
		print(LOG_PREFIX + "Indexed texture dependencies for ", indexed_count, " exported scene(s).")
	if sequence_count > 0:
		print(LOG_PREFIX + "Wrote prewarm sequences for ", sequence_count, " exported scene(s): ",
				Dictionary(sequence_sources))


## Loads the configured prewarm boot manifest once per export. The export option
## points at a tracked/custom JSON; otherwise the local capture cache is used.
func _load_prewarm_boot_manifest(boot_source: String) -> Dictionary:
	if boot_source == "off" or boot_source == "manual" or boot_source == "heuristic":
		return {}
	var explicit_path: String = _prewarm_boot_manifest_path
	var manifest_path: String = explicit_path if not explicit_path.is_empty() else DEFAULT_PREWARM_BOOT_MANIFEST
	if manifest_path.is_empty() or not FileAccess.file_exists(manifest_path):
		if not explicit_path.is_empty():
			push_warning(LOG_PREFIX + "Prewarm boot manifest not found: " + explicit_path + "; falling back to the heuristic or no split.")
		return {}
	var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(manifest_path))
	if not (parsed is Dictionary) or int(parsed.get("schema", 0)) != 1:
		push_warning(LOG_PREFIX + "Prewarm boot manifest is invalid (expected schema 1): " + manifest_path)
		return {}
	var scenes_value: Variant = parsed.get("scenes", {})
	if not (scenes_value is Dictionary):
		push_warning(LOG_PREFIX + "Prewarm boot manifest has no scenes dictionary: " + manifest_path)
		return {}
	return scenes_value


static func _coerce_boot_paths(raw: Variant) -> PackedStringArray:
	if raw is PackedStringArray:
		return raw
	if raw is Array:
		return PackedStringArray(raw)
	return PackedStringArray()


static func _resolve_prewarm_boot(scene_path: String, deps: PackedStringArray, boot_set: Dictionary, manifest_scenes: Dictionary, boot_source: String, r_sources: Dictionary) -> PackedStringArray:
	var manual: PackedStringArray = _coerce_boot_paths(boot_set.get(scene_path, PackedStringArray()))
	if not manual.is_empty():
		r_sources["manual"] = int(r_sources.get("manual", 0)) + 1
		return manual
	if boot_source == "off" or boot_source == "manual":
		return PackedStringArray()
	if manifest_scenes.has(scene_path):
		var entry: Variant = manifest_scenes.get(scene_path)
		if entry is Dictionary:
			var entry_dict: Dictionary = entry
			var stored_hash: String = String(entry_dict.get("scene_hash", ""))
			var expected_hash: String = FileAccess.get_sha256(scene_path) if FileAccess.file_exists(scene_path) else ""
			var capture_current: bool = not stored_hash.is_empty() and not expected_hash.is_empty() and stored_hash == expected_hash
			if not capture_current:
				if not stored_hash.is_empty() and not expected_hash.is_empty():
					push_warning(LOG_PREFIX + "Prewarm boot capture for '" + scene_path + "' is stale (scene changed since capture); ignoring it.")
				elif stored_hash.is_empty():
					push_warning(LOG_PREFIX + "Prewarm boot capture for '" + scene_path + "' has no scene_hash; ignoring it and falling back.")
				else:
					push_warning(LOG_PREFIX + "Prewarm boot capture for '" + scene_path + "' cannot be verified because its scene hash is unavailable; ignoring it and falling back.")
			else:
				var boot := PackedStringArray()
				if entry_dict.get("entries", null) is Array:
					for item in entry_dict.get("entries", []):
						if item is Dictionary and item.has("path"):
							boot.append(String(item["path"]))
				elif entry_dict.get("paths", null) is Array or entry_dict.get("paths", null) is PackedStringArray:
					boot = _coerce_boot_paths(entry_dict.get("paths"))
				if not boot.is_empty():
					r_sources["manifest"] = int(r_sources.get("manifest", 0)) + 1
					return boot
	if boot_source == "capture":
		return PackedStringArray()
	var heuristic := _heuristic_boot_paths(scene_path, deps)
	if not heuristic.is_empty():
		r_sources["heuristic"] = int(r_sources.get("heuristic", 0)) + 1
	return heuristic


## Export-time fallback for the first-frame boot set: walks the scene state
## without executing scripts, skips hidden nodes, and prioritizes visible nodes
## by depth and direct property references. Approximate by design; override with
## a captured manifest or dsgd_extension/prewarm_boot_set.
static func _heuristic_boot_paths(scene_path: String, deps: PackedStringArray) -> PackedStringArray:
	if deps.is_empty():
		return PackedStringArray()
	var dep_set: Dictionary = {}
	for p in deps:
		dep_set[p] = true
	var packed: PackedScene = ResourceLoader.load(scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE) as PackedScene
	if packed == null:
		return PackedStringArray()
	var state: Variant = packed.get_state()
	if state == null:
		return PackedStringArray()
	var found: Dictionary = {}
	var hidden_paths: Array[String] = []
	for node_index in state.get_node_count():
		var node_path: String = String(state.get_node_path(node_index))
		var hidden := false
		for hidden_path in hidden_paths:
			if node_path == hidden_path or node_path.begins_with(hidden_path + "/"):
				hidden = true
				break
		if hidden:
			continue
		var node_hidden := false
		var depth: int = node_path.count("/")
		var visited: Dictionary = {}
		for property_index in state.get_node_property_count(node_index):
			var property_name: String = String(state.get_node_property_name(node_index, property_index))
			var value: Variant = state.get_node_property_value(node_index, property_index)
			if property_name == "visible" and value is bool and not bool(value):
				node_hidden = true
				break
			_collect_texture_paths(value, dep_set, found, depth * 16, visited, 0)
		if node_hidden:
			hidden_paths.append(node_path)
	if found.is_empty():
		return PackedStringArray()
	var max_textures: int = int(ProjectSettings.get_setting("dsgd_extension/prewarm_boot_max_textures", 0))
	var ranked: Array = []
	for path in found.keys():
		ranked.append({"path": String(path), "score": int(found[path])})
	ranked.sort_custom(func(a, b):
		if int(a["score"]) != int(b["score"]):
			return int(a["score"]) < int(b["score"])
		return String(a["path"]) < String(b["path"])
	)
	if max_textures > 0 and ranked.size() > max_textures:
		ranked.resize(max_textures)
	var out := PackedStringArray()
	for item in ranked:
		out.append(String(item["path"]))
	return out


static func _collect_texture_paths(value: Variant, dep_set: Dictionary, found: Dictionary, score: int, visited: Dictionary, depth: int) -> void:
	if value == null or depth > 4:
		return
	if value is Texture:
		var texture_path: String = String((value as Texture).resource_path)
		if dep_set.has(texture_path) and (not found.has(texture_path) or score < int(found[texture_path])):
			found[texture_path] = score
		return
	if value is Resource:
		var res: Resource = value as Resource
		if res is Script or res is PackedScene:
			return
		var instance_id: int = res.get_instance_id()
		if visited.has(instance_id):
			return
		visited[instance_id] = true
		for property in res.get_property_list():
			var property_name: StringName = property.get("name", &"")
			if property_name == &"script":
				continue
			_collect_texture_paths(res.get(property_name), dep_set, found, score, visited, depth + 1)


## Builds one scene's ordered prewarm list from a validated boot prefix.
## Missing entries are skipped, then the remaining dependencies follow in their
## sorted archive order. An empty boot prefix leaves boot_count at 0.
static func _build_prewarm_sequence(scene_path: String, deps: PackedStringArray, boot: PackedStringArray) -> Dictionary:
	if boot.is_empty():
		return {"paths": deps, "boot_count": 0}
	var dep_set: Dictionary = {}
	for p in deps:
		dep_set[p] = true
	var ordered := PackedStringArray()
	var seen: Dictionary = {}
	for p in boot:
		var path := _resolve_scene_dep_path(String(p))
		if dep_set.has(path) and not seen.has(path):
			ordered.append(path)
			seen[path] = true
	var boot_count := ordered.size()
	for p in deps:
		if not seen.has(p):
			ordered.append(p)
			seen[p] = true
	return {"paths": ordered, "boot_count": boot_count}
