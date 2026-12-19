# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
class_name DSMigrationCore
extends RefCounted

## Core logic for migrating Godot projects to the DirectStorage texture importer.
##
## Scans source images (png, jpg, jpeg, webp, tga, dds), inspects their .import sidecars,
## maps parameters for maximum parity, backs up original .import files into a ZIP
## archive inside the dsgd addon folder, rewrites .import files with UID preservation,
## and provides verified rollback from the ZIP backup.
##
## All methods are static or pure data helpers. Reimport triggers and UI are
## handled by callers (ds_migration_dialog.gd).

const IMPORTER = preload("res://addons/directstorage_accelerator/scripts/ds_importer.gd")
const LAYERED_IMPORTER_SCRIPT = preload("res://addons/directstorage_accelerator/scripts/ds_layered_importer.gd")
const NORMAL_DETECTOR = preload("res://addons/directstorage_accelerator/tools/ds_normal_map_detector.gd")
const TARGET_IMPORTER := "directstorage_texture"
const LAYERED_IMPORTER := "directstorage_texture_2d_array"
const LAYERED_TYPE := "Texture2DArray"
const TARGET_VERSION := IMPORTER.FORMAT_VERSION
const LAYERED_IMPORTER_VERSION := LAYERED_IMPORTER_SCRIPT.FORMAT_VERSION
const SCHEMA := 1
const SUPPORTED_EXTS := ["png", "jpg", "jpeg", "webp", "tga", "dds", "exr"]
const SKIP_DIRS := [".godot", ".git", ".migration_backup", ".dsgd_migration_backup"]
const ADDON_TREE := "addons/directstorage_accelerator"
const DEFAULT_BACKUP_DIR := "res://.dsgd_migration_backup"
const LEGACY_BACKUP_DIR := "res://addons/directstorage_accelerator/.migration_backup"
## Derived cache for estimated_bytes, mirroring the import manifest's
## disk-backed pattern: rebuild on miss/stale, prune entries no longer present.
const FOOTPRINT_CACHE_PATH := "res://.godot/dsgd/footprint_cache.json"
const FOOTPRINT_CACHE_SCHEMA := 1
## Written by apply_migration and consumed by EditorPlugin after our importer is
## registered. A headless migration writes sidecars before the editor starts; the
## editor's early import pass can run before add_import_plugin() and rewrite them
## with the stock importer. The marker lets that specific regression be repaired.
const PENDING_MIGRATION_PATH := "res://.godot/dsgd_pending_migration.json"
const PENDING_MIGRATION_SCHEMA := 1
const PENDING_MIGRATION_MAX_ATTEMPTS := 2

## ZIPPacker.ZipAppend.APPEND_CREATE, duplicated as an int because naming the
## class here would make this whole file a parse error on an engine built
## without the zip module (module_zip_enabled=no).
const ZIP_APPEND_CREATE := 0

## Option keys the v5 importer owns. Their presence in a sidecar means the asset already
## speaks v5, so the legacy compression/source key must not override them.
const COLOR_OPTION_KEYS := ["compression/color_space", "compress/normal_map", "compress/channel_pack"]

## Migration actions, in ds_migration_dialog.ACTION_LABELS order.
const ACTION_SKIP := 0
const ACTION_VRAM_COMPRESSED := 1
const ACTION_VRAM_UNCOMPRESSED := 2
const ACTION_NORMAL_MAP := 3
const ACTION_REVERT_TEXTURE2D := 4
const ACTION_KEEP_DIRECTSTORAGE := 5

## Selection presets are checkbox defaults only. They never change importer
## parameters, and small textures stay eligible and manually checkable.
const PRESET_DROP_IN := 0
const PRESET_SCENE_PREWARM := 1
const PRESET_ALL_ELIGIBLE := 2

## Lossless policy controls eligibility and target mapping for medium Lossless
## (compress/mode=0) textures in [TIER_MEDIUM_BYTES, TIER_LARGE_BYTES).
const LOSSLESS_POLICY_ONLY_LOSSY := 0
const LOSSLESS_POLICY_MIGRATE_LOSSLESS := 1
const LOSSLESS_POLICY_LOSSLESS_TO_LOSSY := 2
const DEFAULT_LOSSLESS_POLICY := LOSSLESS_POLICY_ONLY_LOSSY
const UI_PATH_SEGMENTS := ["ui", "gui", "icons", "menu", "menus", "hud", "user_interface"]
const NORMAL_MAP_NAME_TOKENS := ["normal", "normals", "normalmap", "nrm"]
const TIER_LARGE_BYTES := 16 * 1024 * 1024
const TIER_MEDIUM_BYTES := 512 * 1024

## Coverage report contract.
const COVERAGE_SCHEMA := 1
const COVERAGE_MAX_LARGEST_SKIPPED := 10
const EMBEDDED_TEXTURE_CONTAINER_EXTS := ["gltf", "glb"]

## First 4 bytes of a readable .dstex file ("DTEX").
const DSTEX_MAGIC := [0x44, 0x54, 0x45, 0x58]

## Artifact suffixes cleanup is allowed to delete: a superseded .ctex and the checksum Godot
## writes beside it. Anything else - notably the live .dstex family - is a current destination,
## so an unknown suffix is left on disk (fails closed).
const CLEANUP_SUFFIXES := [".ctex", ".md5"]

static var DS_DEFAULTS: Dictionary = _build_ds_defaults()


static func _build_ds_defaults() -> Dictionary:
	return {
		"compression/mode": "0",
		"compression/high_quality": "false",
		"compression/color_space": "1",
		"compress/normal_map": "0",
		"compress/channel_pack": "0",
		"compression/disk_compression": str(IMPORTER.default_disk_compression()),
		"compression/gdeflate_level": str(IMPORTER.DEFAULT_GDEFLATE_LEVEL),
		"compression/zstd_level": str(IMPORTER.DEFAULT_ZSTD_LEVEL),
		"compression/bler_reduction": "0",
		"compatibility/as_image_texture": "false",
	}


## Default parameters for a new migration sidecar, with the project-wide disk
## compression setting read at call time so changing it in Project Settings
## applies without reloading the migration script.
static func _fresh_ds_defaults() -> Dictionary:
	var out := DS_DEFAULTS.duplicate()
	out["compression/disk_compression"] = str(IMPORTER.default_disk_compression())
	return out


# ==============================================================================
# Hashing & File I/O Helpers
# ==============================================================================

static func _sha256_bytes(data: PackedByteArray) -> String:
	var ctx := HashingContext.new()
	ctx.start(HashingContext.HASH_SHA256)
	ctx.update(data)
	return ctx.finish().hex_encode()


static func _read_bytes(res_path: String) -> PackedByteArray:
	var f := FileAccess.open(res_path, FileAccess.READ)
	if f == null:
		return PackedByteArray()
	return f.get_buffer(int(f.get_length()))


# --- Failure-injection seam for the headless write-integrity suite -----------------
# Inert unless a debug build (the editor counts) opts in. Never called by the tool.
static var _test_write_truncate := 0
static var _test_commit_error := OK


## Drops p_truncate bytes from the temporary write while still reporting success, and/or
## makes the commit step fail with p_commit_error. Used only by
## project/headless_tests/test_migration_write_integrity.gd.
static func _set_io_faults_for_testing(p_truncate: int = 0, p_commit_error: int = OK) -> void:
	if not OS.is_debug_build():
		return
	_test_write_truncate = maxi(0, p_truncate)
	_test_commit_error = p_commit_error


static func _atomic_write_bytes(res_path: String, data: PackedByteArray) -> int:
	var abs_dir := ProjectSettings.globalize_path(res_path.get_base_dir())
	if not DirAccess.dir_exists_absolute(abs_dir):
		var mk := DirAccess.make_dir_recursive_absolute(abs_dir)
		if mk != OK:
			return mk
	var da := DirAccess.open(res_path.get_base_dir())
	if da == null:
		return ERR_CANT_OPEN
	var tmp_res := res_path + ".tmp.%d" % randi()
	var f := FileAccess.open(tmp_res, FileAccess.WRITE)
	if f == null:
		return FileAccess.get_open_error()
	var payload := data
	if _test_write_truncate > 0:
		payload = data.slice(0, maxi(0, data.size() - _test_write_truncate))
	var wrote := f.store_buffer(payload)
	f.flush()
	var write_err := f.get_error()
	var written_len := f.get_length()
	f.close()
	# A short write can still report success: the length is the backstop.
	if not wrote or write_err != OK or written_len != data.size():
		da.remove(tmp_res.get_file())
		return write_err if write_err != OK else ERR_FILE_CANT_WRITE

	var dest_file := res_path.get_file()
	var had_dest := FileAccess.file_exists(res_path)
	var bak_file := dest_file + ".bak.%d" % randi()
	while had_dest and FileAccess.file_exists(res_path.get_base_dir().path_join(bak_file)):
		bak_file = dest_file + ".bak.%d" % randi()  # never clobber a previous run's backup

	# DirAccess.rename() is not an atomic replace on Windows: it removes the destination
	# first (dir_access_windows.cpp:340-346). Park the original, move the verified temporary
	# into place, and put the original back if that fails, so no failure path loses it.
	if had_dest:
		var parked := da.rename(dest_file, bak_file)
		if parked != OK:
			da.remove(tmp_res.get_file())
			return parked
	var put := _test_commit_error
	if put == OK:
		put = da.rename(tmp_res.get_file(), dest_file)
	if put != OK:
		da.remove(tmp_res.get_file())
		if had_dest:
			da.rename(bak_file, dest_file)  # best-effort: if this fails the bytes stay in the .bak
		return put
	if had_dest and da.remove(bak_file) != OK:
		push_warning("Migration: could not remove backup %s" % bak_file)
	return OK


## True when p is a canonical res:// path with no traversal segment.
static func _is_canonical_res_path(p: String) -> bool:
	if p.is_empty() or not p.begins_with("res://"):
		return false
	if p.contains("\\"):
		return false
	for seg in p.trim_prefix("res://").split("/", true):
		if seg.is_empty() or seg == "." or seg == "..":
			return false
	return p.simplify_path() == p


## Returns the validated .import destination for a backup manifest entry, or "" when the
## entry does not describe "<res:// project image>.import".
static func _validate_restore_target(src_res: String, imp_res: String) -> String:
	if not _is_canonical_res_path(src_res):
		return ""
	if not src_res.get_extension().to_lower() in SUPPORTED_EXTS:
		return ""
	if imp_res != src_res + ".import":
		return ""
	if not _is_canonical_res_path(imp_res):
		return ""
	return imp_res


static func _load_import(imp_res: String) -> ConfigFile:
	var cp := ConfigFile.new()
	if cp.load(imp_res) != OK:
		return null
	return cp


static func _dest_list(cp: ConfigFile) -> Array[String]:
	var out: Array[String] = []
	if cp == null:
		return out
	# Godot stores the resolved artifact in `path` OR in the first matching
	# `path.<feature>` key (ResourceFormatImporter::_get_path_and_type). A
	# VRAM-compressed sidecar is commonly variant-only, with no plain `path`, so
	# enumerate every remap destination key instead of assuming one key exists.
	if cp.has_section("remap"):
		for k in cp.get_section_keys("remap"):
			var key := str(k)
			if key != "path" and not key.begins_with("path."):
				continue
			var p := str(cp.get_value("remap", k, "")).strip_edges()
			if not p.is_empty() and not out.has(p):
				out.append(p)
	if cp.has_section("deps"):
		var v = cp.get_value("deps", "dest_files", [])
		if v is Array:
			for d in v:
				var ds := str(d).strip_edges()
				if not ds.is_empty() and not out.has(ds):
					out.append(ds)
		var files_v = cp.get_value("deps", "files", [])
		if files_v is Array:
			for d in files_v:
				var ds := str(d).strip_edges()
				if not ds.is_empty() and not out.has(ds):
					out.append(ds)
	return out


static func _dstex_readable(res_path: String) -> bool:
	if not res_path.to_lower().ends_with(".dstex"):
		return false
	var data := _read_bytes(res_path)
	if data.size() < 4:
		return false
	for i in 4:
		if data[i] != DSTEX_MAGIC[i]:
			return false
	return true


static func _should_skip_dir(rel: String, excludes: Array = []) -> bool:
	var flat := rel.replace("\\", "/").trim_prefix("/")
	for p in flat.split("/"):
		if p in SKIP_DIRS or (p.length() > 0 and p.begins_with(".")):
			return true
	if flat.begins_with(ADDON_TREE):
		return true
	for ex in excludes:
		var ex_s := str(ex).replace("\\", "/").trim_prefix("/").trim_prefix("res://")
		if not ex_s.is_empty() and flat.begins_with(ex_s):
			return true
	return false


# ==============================================================================
# Parameter Mapping Parity
# ==============================================================================

## v5 colour triple for a normal-map / channel-packing decision. Normal maps are always stored
## linear (Godot's legacy COMPRESS_SOURCE_NORMAL did the same), so the sRGB flag and the channel
## layout follow the normal flag instead of being chosen independently.
static func _color_options(is_normal: bool, optimized_channels: bool) -> Dictionary:
	return {
		"compression/color_space": "0" if is_normal else "1",
		"compress/normal_map": "1" if is_normal else "0",
		"compress/channel_pack": "1" if (is_normal or optimized_channels) else "0",
	}


## v5 colour triple equivalent to a legacy compression/source value:
## 0 = Generic -> linear / not-normal / optimized, 1 = sRGB -> sRGB / not-normal / friendly,
## 2 = Normal Map -> linear / normal / optimized.
static func _legacy_source_options(source: int) -> Dictionary:
	match source:
		0:
			return _color_options(false, true)
		2:
			return _color_options(true, true)
		_:
			return _color_options(false, false)


## True when a sidecar already carries the split v5 colour options.
static func _has_color_options(cp: ConfigFile) -> bool:
	for k in COLOR_OPTION_KEYS:
		if cp.has_section_key("params", k):
			return true
	return false


## DirectStorage parameters a sidecar already carries, over the defaults. Only keys
## DS_DEFAULTS knows are read, so an unknown key keeps its line untouched on rewrite.
static func _existing_ds_params(cp: ConfigFile) -> Dictionary:
	var out := _fresh_ds_defaults()
	if cp == null or not cp.has_section("params"):
		return out
	for k in DS_DEFAULTS.keys():
		if cp.has_section_key("params", k):
			out[k] = str(cp.get_value("params", k))
	return out


## Maps Godot default texture parameters to DirectStorage parameters.
## Returns [mapped_dict_or_null, reason_string, is_eligible_bool].
## Large Lossless textures (>= TIER_LARGE_BYTES) are promoted to DirectStorage
## Uncompressed so 2D/mobile projects can stream heavy assets without BC7 padding.
## Medium Lossless textures become eligible only under an opt-in lossless policy.
## `detection` is an optional DSNormalMapDetector.detect() result for a sidecar
## with compress/normal_map == "0" ("Detect"); when it reports a normal map the
## mapped parameters select the normal-map colour triple and the action becomes
## ACTION_NORMAL_MAP so the UI can surface the manual-review warning.
static func map_texture_params(
		params: Dictionary,
		estimated_bytes: int = 0,
		lossless_policy: int = DEFAULT_LOSSLESS_POLICY,
		src_res: String = "",
		detection: Dictionary = {}
) -> Array:
	var mode := str(params.get("compress/mode", "2")).strip_edges()
	var mapped := _fresh_ds_defaults()

	# Godot's ResourceImporterTexture reuses these key names with different enum values for
	# compress/normal_map (Detect/Enable/Disabled = 0/1/2 there, Disabled/Enabled = 0/1 here).
	# Enable translates directly; Detect is resolved by the detector heuristics and the UI
	# flags those entries for manual review.
	var src_normal := str(params.get("compress/normal_map", "0")).strip_edges()
	var auto_normal := src_normal == "0" and bool(detection.get("is_normal", false))
	var is_normal := src_normal == "1" or auto_normal
	var src_channel := str(params.get("compress/channel_pack", "0")).strip_edges()
	var src_hq := str(params.get("compress/high_quality", "false")).strip_edges()
	mapped.merge(_color_options(is_normal, src_channel == "1" or auto_normal), true)

	var auto_note := ""
	if auto_normal:
		var confidence := str(detection.get("confidence", "name_only"))
		auto_note = " (auto-detected Normal Map: %s - verify)" % confidence

	# compress/mode: 0=Lossless, 1=Lossy, 2=VRAM Compressed, 3=VRAM Uncompressed, 4=BasisUniversal, 5=BPTC
	if mode == "2":
		mapped["compression/mode"] = "0"
		mapped["compression/high_quality"] = "true" if src_hq == "true" else "false"
		return [mapped, "VRAM Compressed (S3TC) -> DirectStorage VRAM Compressed%s" % auto_note, true]
	elif mode == "3":
		mapped["compression/mode"] = "1"
		mapped["compression/high_quality"] = "false"
		return [mapped, "VRAM Uncompressed -> DirectStorage Uncompressed%s" % auto_note, true]
	elif mode == "5":
		mapped["compression/mode"] = "0"
		mapped["compression/high_quality"] = "true"
		return [mapped, "VRAM Compressed (BPTC) -> DirectStorage VRAM Compressed (BC7 via compression/high_quality)%s" % auto_note, true]
	elif mode == "0":
		if estimated_bytes >= TIER_LARGE_BYTES:
			mapped["compression/mode"] = "1"
			mapped["compression/high_quality"] = "false"
			return [mapped, "Large Lossless (>= 16 MiB) -> DirectStorage Uncompressed%s" % auto_note, true]
		if lossless_policy in [LOSSLESS_POLICY_MIGRATE_LOSSLESS, LOSSLESS_POLICY_LOSSLESS_TO_LOSSY]:
			if estimated_bytes < TIER_MEDIUM_BYTES:
				return [null, "Lossless below 512 KiB - kept on .ctex (override via Action)%s" % auto_note, false]
			if is_ui_asset_path(src_res):
				return [null, "Lossless in UI/icon path - kept on .ctex (override via Action)%s" % auto_note, false]
			mapped["compression/high_quality"] = "false"
			if lossless_policy == LOSSLESS_POLICY_MIGRATE_LOSSLESS:
				mapped["compression/mode"] = "1"
				return [mapped, "Medium Lossless (>= 512 KiB) -> DirectStorage Uncompressed%s" % auto_note, true]
			mapped["compression/mode"] = "0"
			return [mapped, "Medium Lossless (>= 512 KiB) -> DirectStorage VRAM Compressed (lossy)%s" % auto_note, true]
		return [null, "Small/medium Lossless (< 16 MiB) - better kept on .ctex (override via Action)%s" % auto_note, false]
	elif mode in ["1", "4"]:
		var mode_name := "Lossy" if mode == "1" else "Basis Universal"
		return [null, "Incompatible compress/mode=%s (%s) - requires default importer%s" % [mode, mode_name, auto_note], false]

	return [mapped, "Default DirectStorage parameters applied%s" % auto_note, true]


## Checks whether a .dds file is a 2D texture in a pixel format supported by DirectStorage Texture.
## Rejects cubemaps, volume textures, DX10 texture arrays, and unsupported formats without spamming
## push_error() during project scans so incompatible assets stay on Godot's built-in DDS importer.
static func check_dds_compatibility(src_res: String) -> Dictionary:
	var bytes := _read_bytes(src_res)
	if bytes.size() < 128 or bytes.decode_u32(0) != IMPORTER.DDS_MAGIC:
		return {"compatible": false, "compressed": false, "high_quality": false, "reason": "Invalid or unreadable DDS header — kept on Godot's importer"}

	var caps2: int = bytes.decode_u32(112)
	if (caps2 & (IMPORTER.DDS_CAPS2_CUBEMAP | IMPORTER.DDS_CAPS2_VOLUME)) != 0:
		return {"compatible": false, "compressed": false, "high_quality": false, "reason": "DDS cubemap or volume texture — kept on Godot's importer"}

	var fourcc: int = bytes.decode_u32(84)
	if fourcc == IMPORTER.DDS_FOURCC_DX10:
		if bytes.size() < 148:
			return {"compatible": false, "compressed": false, "high_quality": false, "reason": "Truncated DX10 DDS header — kept on Godot's importer"}
		var resource_dimension: int = bytes.decode_u32(132)
		var array_size: int = bytes.decode_u32(140)
		if resource_dimension != IMPORTER.DDS_DIMENSION_TEXTURE2D or array_size > 1:
			return {"compatible": false, "compressed": false, "high_quality": false, "reason": "DDS DX10 non-2D or texture array — kept on Godot's importer"}

	var img := Image.new()
	var err := img.load_dds_from_buffer(bytes)
	if err != OK or img.is_empty():
		return {"compatible": false, "compressed": false, "high_quality": false, "reason": "Unsupported or unreadable DDS payload — kept on Godot's importer"}

	var fmt := img.get_format()
	if img.is_compressed():
		if not IMPORTER.DDS_SUPPORTED_COMPRESSED_FORMATS.has(fmt):
			return {"compatible": false, "compressed": true, "high_quality": false, "reason": "Unsupported compressed DDS format — kept on Godot's importer"}
		var is_bptc := fmt in [Image.FORMAT_BPTC_RGBA, Image.FORMAT_BPTC_RGBF, Image.FORMAT_BPTC_RGBFU]
		return {"compatible": true, "compressed": true, "high_quality": is_bptc, "reason": ""}

	if fmt in [Image.FORMAT_R16I, Image.FORMAT_RG16I, Image.FORMAT_RGBA16I, Image.FORMAT_RGBE9995]:
		return {"compatible": false, "compressed": false, "high_quality": false, "reason": "Unsupported uncompressed DDS pixel format — kept on Godot's importer"}

	return {"compatible": true, "compressed": false, "high_quality": false, "reason": ""}


## Maps a compatible 2D DDS sidecar's parameters to DirectStorage parameters.
static func map_dds_params(params: Dictionary, compat: Dictionary) -> Array:
	var mapped := _fresh_ds_defaults()
	var src_normal := str(params.get("compress/normal_map", "0")).strip_edges()
	var src_channel := str(params.get("compress/channel_pack", "0")).strip_edges()
	mapped.merge(_color_options(src_normal == "1", src_channel == "1"), true)

	if bool(compat.get("compressed", false)):
		mapped["compression/mode"] = "0"
		mapped["compression/high_quality"] = "true" if bool(compat.get("high_quality", false)) else "false"
		var codec := "BPTC" if bool(compat.get("high_quality", false)) else "S3TC"
		return [mapped, "Compatible 2D DDS (%s) -> DirectStorage VRAM Compressed (passthrough)" % codec, true]

	# Uncompressed DDS: keep VRAM Uncompressed if the Godot DDS sidecar requested it, else VRAM Compressed.
	var dds_mode := str(params.get("compress/mode", "0")).strip_edges()
	if dds_mode == "2":
		mapped["compression/mode"] = "1"
		mapped["compression/high_quality"] = "false"
		return [mapped, "Compatible 2D DDS (Uncompressed) -> DirectStorage Uncompressed", true]

	mapped["compression/mode"] = "0"
	mapped["compression/high_quality"] = "false"
	return [mapped, "Compatible 2D DDS -> DirectStorage VRAM Compressed", true]


## Import parameters one migration action actually decides. A delta, not a full preset: the adopt
## path merges it over DS_DEFAULTS itself, while the upgrade path rewrites only these keys and keeps
## every other [params] line (gdeflate_level, as_image_texture, mipmaps/*, process/*) intact.
## For ACTION_NORMAL_MAP, base_mapped carries the row's current compression target so switching to
## Normal Map does not silently drop a lossless policy's VRAM Uncompressed/Compressed choice.
static func action_mapped_params(action: int, base_mapped: Dictionary = {}) -> Dictionary:
	match action:
		ACTION_VRAM_UNCOMPRESSED:
			return {"compression/mode": "1", "compression/high_quality": "false"}
		ACTION_NORMAL_MAP:
			var opts := _color_options(true, true)
			if not base_mapped.is_empty():
				opts["compression/mode"] = str(base_mapped.get("compression/mode", DS_DEFAULTS["compression/mode"]))
				opts["compression/high_quality"] = str(base_mapped.get("compression/high_quality", DS_DEFAULTS["compression/high_quality"]))
			return opts
		ACTION_VRAM_COMPRESSED:
			return {"compression/mode": "0", "compression/high_quality": "false"}
		_:
			return {}


## Default action for a scanned entry, from the parameters the mapper produced.
static func action_for_params(mapped: Dictionary) -> int:
	if str(mapped.get("compress/normal_map", "0")) == "1":
		return ACTION_NORMAL_MAP
	if str(mapped.get("compression/mode", "0")) == "1":
		return ACTION_VRAM_UNCOMPRESSED
	return ACTION_VRAM_COMPRESSED


## Mode an explicit dialog action writes. Rows that are already DirectStorage keep their
## in-place upgrade path, so the action's parameters override the sidecar's instead of
## replacing the whole [params] section.
static func action_mode_for_entry(entry: Dictionary, action: int) -> String:
	if action == ACTION_SKIP:
		return "skip"
	var base := str(entry.get("base_mode", entry.get("mode", "adopt")))
	if base == "upgrade" or base == "repair" or base == "up_to_date":
		return "upgrade"
	return "adopt"


static func lossless_policy_name(lossless_policy: int) -> String:
	match lossless_policy:
		LOSSLESS_POLICY_MIGRATE_LOSSLESS:
			return "migrate_lossless"
		LOSSLESS_POLICY_LOSSLESS_TO_LOSSY:
			return "lossless_to_lossy"
		_:
			return "only_lossy"


## True when a path segment under res:// matches the UI/icon heuristic, or the
## basename is a launcher-style icon name (icon, icon_*, icon-*). Matching is
## segment-based and case-insensitive so "build/" does not match "ui".
static func is_ui_asset_path(src_res: String) -> bool:
	var normalized := src_res.replace("\\", "/").to_lower()
	if normalized.begins_with("res://"):
		normalized = normalized.trim_prefix("res://")
	var segments := normalized.split("/", false)
	for segment in segments:
		if segment in UI_PATH_SEGMENTS:
			return true
	if not segments.is_empty():
		var stem := segments[segments.size() - 1].get_basename()
		if stem == "icon" or stem.begins_with("icon_") or stem.begins_with("icon-"):
			return true
	return false


## Filename heuristic only: tokenizes separators so "camping_table-normal" and
## "cliff_normal_01" match while "iconography" or "abnormal" do not.
static func is_probable_normal_map_name(src_res: String) -> bool:
	var stem := src_res.get_file().get_basename().to_lower()
	var normalized := stem.replace("-", "_").replace(".", "_").replace(" ", "_")
	for token in normalized.split("_", false):
		if token in NORMAL_MAP_NAME_TOKENS:
			return true
	return false


## True when a selected eligible entry came from a Lossless source (compress/mode=0)
## but is currently mapped to lossy VRAM Compressed (compression/mode=0).
static func is_lossy_lossless_entry(entry: Dictionary) -> bool:
	if not bool(entry.get("eligible", false)):
		return false
	if not entry.has("_lossless_params"):
		return false
	var source_params: Dictionary = entry.get("_lossless_params", {})
	if str(source_params.get("compress/mode", "2")).strip_edges() != "0":
		return false
	var mapped: Dictionary = entry.get("mapped_params", {})
	return str(mapped.get("compression/mode", "0")).strip_edges() == "0"


## Advisory risk marker: a Lossless texture that is still on the lossy path, has a
## Detect (0) normal-map source setting, and has a normal-like filename. Switching
## the row to Action > Migrate - Normal Map sets mapped compress/normal_map=1 and
## clears this marker because that uses the normal-map (BC5) specialization.
static func is_possible_detect_normal_map(entry: Dictionary) -> bool:
	if not is_lossy_lossless_entry(entry):
		return false
	var source_params: Dictionary = entry.get("_lossless_params", {})
	if str(source_params.get("compress/normal_map", "0")).strip_edges() != "0":
		return false
	var mapped: Dictionary = entry.get("mapped_params", {})
	if str(mapped.get("compress/normal_map", "0")).strip_edges() == "1":
		return false
	return is_probable_normal_map_name(str(entry.get("source", "")))


static func _projected_vram_delta_for_entry(entry: Dictionary) -> int:
	var bytes := int(entry.get("estimated_bytes", 0))
	var mapped: Dictionary = entry.get("mapped_params", {})
	if str(mapped.get("compression/mode", "0")).strip_edges() == "1":
		return bytes
	if str(mapped.get("compression/high_quality", "false")).strip_edges().to_lower() == "true":
		return int(bytes / 4)
	return int(bytes / 8)


## Summarizes lossy-conversion risk for the currently selected Lossless entries
## from their effective mapped_params, including explicit per-row overrides under
## other policies. Entries mapped to VRAM Uncompressed add nothing.
static func lossy_review_summary(
		selected_entries: Array,
		lossless_policy: int = DEFAULT_LOSSLESS_POLICY
) -> Dictionary:
	var out := {
		"lossless_policy": lossless_policy_name(lossless_policy),
		"lossy_lossless_count": 0,
		"lossy_lossless_bytes": 0,
		"possible_normal_map_count": 0,
		"possible_normal_map_bytes": 0,
		"auto_normal_map_count": 0,
		"auto_normal_map_bytes": 0,
		"lossy_normal_map_count": 0,
		"lossy_normal_map_bytes": 0,
		"estimated_vram_savings_bytes": 0,
	}
	for raw in selected_entries:
		if not raw is Dictionary:
			continue
		var entry: Dictionary = raw
		if not is_lossy_lossless_entry(entry):
			continue
		var bytes := int(entry.get("estimated_bytes", 0))
		out["lossy_lossless_count"] = int(out["lossy_lossless_count"]) + 1
		out["lossy_lossless_bytes"] = int(out["lossy_lossless_bytes"]) + bytes
		var mapped: Dictionary = entry.get("mapped_params", {})
		if str(mapped.get("compress/normal_map", "0")).strip_edges() == "1":
			out["lossy_normal_map_count"] = int(out["lossy_normal_map_count"]) + 1
			out["lossy_normal_map_bytes"] = int(out["lossy_normal_map_bytes"]) + bytes
		if bool(entry.get("normal_map_inferred", false)):
			out["auto_normal_map_count"] = int(out["auto_normal_map_count"]) + 1
			out["auto_normal_map_bytes"] = int(out["auto_normal_map_bytes"]) + bytes
		if is_possible_detect_normal_map(entry):
			out["possible_normal_map_count"] = int(out["possible_normal_map_count"]) + 1
			out["possible_normal_map_bytes"] = int(out["possible_normal_map_bytes"]) + bytes
		var saved := maxi(0, bytes - _projected_vram_delta_for_entry(entry))
		out["estimated_vram_savings_bytes"] = int(out["estimated_vram_savings_bytes"]) + saved
	return out


static func _lossless_reason_category(
		lossless_policy: int,
		bytes: int,
		src_res: String,
		eligible: bool
) -> String:
	if bytes >= TIER_LARGE_BYTES:
		return "large_lossless_uncompressed" if eligible else "lossless_skipped_only_lossy"
	if eligible:
		if lossless_policy == LOSSLESS_POLICY_MIGRATE_LOSSLESS:
			return "promoted_lossless_uncompressed"
		return "promoted_lossless_compressed"
	if lossless_policy == LOSSLESS_POLICY_ONLY_LOSSY:
		return "lossless_skipped_only_lossy"
	if bytes < TIER_MEDIUM_BYTES:
		return "lossless_too_small"
	if is_ui_asset_path(src_res):
		return "lossless_ui_excluded"
	return "lossless_skipped_only_lossy"


static func _apply_lossless_mapping(
		out: Dictionary,
		lossless_params: Dictionary,
		bytes: int,
		lossless_policy: int,
		src_res: String,
		force: bool,
		options: Dictionary
) -> void:
	var map_policy := lossless_policy
	var map_bytes := bytes
	var map_src := src_res
	if force:
		# Explicit overrides bypass the floor/UI gate but still honor the chosen policy
		# or an explicit target format for medium lossless rows.
		map_bytes = maxi(bytes, TIER_MEDIUM_BYTES)
		map_src = ""
		var target := str(options.get("lossless_target", "")).strip_edges().to_lower()
		if bytes < TIER_LARGE_BYTES:
			if target == "uncompressed":
				map_policy = LOSSLESS_POLICY_MIGRATE_LOSSLESS
			elif target == "compressed":
				map_policy = LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
			elif map_policy == LOSSLESS_POLICY_ONLY_LOSSY:
				map_policy = LOSSLESS_POLICY_LOSSLESS_TO_LOSSY
	var detection: Dictionary = out.get("_normal_detection", {})
	var lres := map_texture_params(lossless_params, map_bytes, map_policy, map_src, detection)
	_apply_normal_detection(out, detection)
	var eligible := bool(lres[2])
	out["mode"] = "adopt" if eligible else "skip"
	out["base_mode"] = "adopt" if eligible else "skip"
	out["eligible"] = eligible
	out["reason"] = str(lres[1])
	if eligible and lres[0] is Dictionary:
		out["mapped_params"] = lres[0]
	else:
		out["mapped_params"] = {}
	out["reason_category"] = _lossless_reason_category(map_policy, bytes, src_res, eligible)
	out["lossless_policy"] = lossless_policy_name(lossless_policy)


## Returns an effective entry copy under a lossless policy without touching the
## scanned base entry. `options` accepts:
## - explicit_sources: Array/PackedStringArray of source paths to force-promote
## - force: true to force-promote the entry itself
## - lossless_target: "compressed" or "uncompressed" for forced entries
static func resolve_entry_for_policy(
		entry: Dictionary,
		lossless_policy: int = DEFAULT_LOSSLESS_POLICY,
		options: Dictionary = {}
) -> Dictionary:
	var out: Dictionary = entry.duplicate(true)
	if not out.has("_lossless_params"):
		out["lossless_policy"] = lossless_policy_name(lossless_policy)
		return out
	var src_res := str(out.get("source", ""))
	var force := bool(options.get("force", false))
	if not force:
		var explicit_sources: Variant = options.get("explicit_sources", [])
		if explicit_sources is Array and explicit_sources.has(src_res):
			force = true
		elif explicit_sources is PackedStringArray and explicit_sources.has(src_res):
			force = true
	var lossless_params: Dictionary = out.get("_lossless_params", {})
	_apply_lossless_mapping(
		out,
		lossless_params,
		int(out.get("estimated_bytes", 0)),
		lossless_policy,
		src_res,
		force,
		options
	)
	return out


static func resolve_plan_for_policy(
		plan: Array,
		lossless_policy: int = DEFAULT_LOSSLESS_POLICY,
		options: Dictionary = {}
) -> Array[Dictionary]:
	var out: Array[Dictionary] = []
	for entry in plan:
		if entry is Dictionary:
			out.append(resolve_entry_for_policy(entry, lossless_policy, options))
	return out


# ==============================================================================
# Footprint Tiers & Selection Presets
# ==============================================================================

## LARGE / MEDIUM / SMALL by estimated uncompressed VRAM footprint.
static func recommendation_tier(bytes: int) -> String:
	if bytes >= TIER_LARGE_BYTES:
		return "LARGE"
	if bytes >= TIER_MEDIUM_BYTES:
		return "MEDIUM"
	return "SMALL"


static func _format_bytes(bytes: int) -> String:
	if bytes >= 1024 * 1024:
		return "%.1f MiB" % (float(bytes) / (1024.0 * 1024.0))
	if bytes >= 1024:
		return "%.0f KiB" % (float(bytes) / 1024.0)
	return "%d B" % bytes


## Column 2 note for an eligible row. Status/ineligibility reasons are composed
## by the dialog and take precedence over this text.
static func recommendation_note(bytes: int) -> String:
	var size := _format_bytes(bytes)
	match recommendation_tier(bytes):
		"LARGE":
			return "Recommended (%s) - benefits both load() and DSPreloader" % size
		"MEDIUM":
			return "Migrate if using DSPreloader (%s) - slower in plain load()" % size
		_:
			return "Keep .ctex (%s) - migrate only if batch-prewarmed" % size


static func preset_auto_check_threshold(preset: int) -> int:
	match preset:
		PRESET_SCENE_PREWARM:
			return TIER_MEDIUM_BYTES
		PRESET_ALL_ELIGIBLE:
			return 0
		_:
			return TIER_LARGE_BYTES


static func should_auto_check(bytes: int, preset: int) -> bool:
	return bytes >= preset_auto_check_threshold(preset)


## The imported .ctex header gives the exact inspector footprint without decoding
## the image. Sources that have not been imported yet fall back to file size.
static func _estimate_footprint_bytes(src_res: String) -> int:
	var bytes := 0
	if ClassDB.class_exists("DSTools"):
		bytes = int(DSTools.estimate_imported_texture_bytes(src_res))
	if bytes <= 0:
		var f := FileAccess.open(src_res, FileAccess.READ)
		if f != null:
			bytes = int(f.get_length())
			f.close()
	return maxi(bytes, 0)


static func _blank_footprint_cache() -> Dictionary:
	return {"schema": FOOTPRINT_CACHE_SCHEMA, "entries": {}}


static func _load_footprint_cache() -> Dictionary:
	if not FileAccess.file_exists(FOOTPRINT_CACHE_PATH):
		return _blank_footprint_cache()
	var f := FileAccess.open(FOOTPRINT_CACHE_PATH, FileAccess.READ)
	if f == null:
		return _blank_footprint_cache()
	var text := f.get_as_text()
	f.close()
	var parsed: Variant = JSON.parse_string(text)
	if not parsed is Dictionary:
		return _blank_footprint_cache()
	var cache := parsed as Dictionary
	if int(cache.get("schema", -1)) != FOOTPRINT_CACHE_SCHEMA:
		return _blank_footprint_cache()
	if not cache.has("entries") or not cache["entries"] is Dictionary:
		return _blank_footprint_cache()
	return cache


static func _save_footprint_cache(cache: Dictionary) -> void:
	var err := _atomic_write_bytes(FOOTPRINT_CACHE_PATH, JSON.stringify(cache, "\t").to_utf8_buffer())
	if err != OK:
		push_warning("Migration: could not write footprint cache: %s" % error_string(err))


## Cheap invalidation key: source/sidecar/artifact mtimes plus the destination
## path. Reimports and migrations rewrite the sidecar or artifact, so a stale
## estimate is never reused without a statistics pass over the texture.
static func _footprint_cache_key(src_res: String, entry: Dictionary) -> String:
	var src_mtime := FileAccess.get_modified_time(src_res)
	var import_mtime := FileAccess.get_modified_time(src_res + ".import")
	var artifact := ""
	for d in entry.get("old_dests", []):
		var dest := str(d)
		var low := dest.to_lower()
		if low.ends_with(".dstex") or low.ends_with(".ctex"):
			artifact = "%s:%d" % [dest, FileAccess.get_modified_time(dest)]
			break
	return "%d|%d|%s" % [src_mtime, import_mtime, artifact]


# ==============================================================================
# Project Scanning & Asset Classification
# ==============================================================================

## Serializes a ConfigFile value back into .import syntax. String values must
## stay quoted; str() alone would turn "...=sRGB" into an unquoted identifier.
static func _import_value_to_string(p_value: Variant) -> String:
	if p_value is String:
		var escaped := str(p_value).replace("\\", "\\\\").replace("\"", "\\\"")
		return "\"" + escaped + "\""
	return str(p_value)


## Scans the project from res:// and classifies every supported image file.
## Returns an array of entry dictionaries sorted alphabetically by source path.
## Each entry carries estimated_bytes for the selection presets and tier notes.
static func scan(excludes: Array = [], lossless_policy: int = DEFAULT_LOSSLESS_POLICY) -> Array[Dictionary]:
	var plan: Array[Dictionary] = []
	var normal_index := NORMAL_DETECTOR.build_project_index(excludes)
	_walk_dir("res://", excludes, plan, normal_index)

	var cache := _load_footprint_cache()
	var cached_entries: Dictionary = cache.get("entries", {})
	var used: Dictionary = {}
	var dirty := false
	for entry in plan:
		var src := str(entry.get("source", ""))
		used[src] = true
		var key := _footprint_cache_key(src, entry)
		var cached: Dictionary = cached_entries.get(src, {})
		if cached.has("estimated_bytes") and str(cached.get("key", "")) == key:
			entry["estimated_bytes"] = int(cached["estimated_bytes"])
		else:
			entry["estimated_bytes"] = _estimate_footprint_bytes(src)
			cached_entries[src] = {"key": key, "estimated_bytes": int(entry["estimated_bytes"])}
			dirty = true
		if entry.has("_lossless_params"):
			var lparams: Dictionary = entry["_lossless_params"]
			var ldetection: Dictionary = entry.get("_normal_detection", {})
			var lbytes := int(entry["estimated_bytes"])
			var lres := map_texture_params(lparams, lbytes, lossless_policy, src, ldetection)
			entry["lossless_policy"] = lossless_policy_name(lossless_policy)
			_apply_normal_detection(entry, ldetection)
			if bool(lres[2]):
				entry["mode"] = "adopt"
				entry["base_mode"] = "adopt"
				entry["eligible"] = true
				entry["reason"] = str(lres[1])
				entry["mapped_params"] = lres[0]
			else:
				entry["mode"] = "skip"
				entry["base_mode"] = "skip"
				entry["eligible"] = false
				entry["reason"] = str(lres[1])
				entry["mapped_params"] = {}
			entry["reason_category"] = _lossless_reason_category(lossless_policy, lbytes, src, bool(lres[2]))
	for src in cached_entries.keys():
		if not used.has(src):
			cached_entries.erase(src)
			dirty = true
	if dirty:
		cache["entries"] = cached_entries
		_save_footprint_cache(cache)

	plan.sort_custom(func(a: Dictionary, b: Dictionary) -> bool:
		return str(a.get("source", "")) < str(b.get("source", ""))
	)
	return plan


## Copies detector results onto a plan entry so the UI can warn on inferred normals.
static func _apply_normal_detection(entry: Dictionary, detection: Dictionary) -> void:
	entry["normal_map_inferred"] = bool(detection.get("is_normal", false))
	entry["normal_map_confidence"] = str(detection.get("confidence", "")) if bool(detection.get("is_normal", false)) else ""
	entry["normal_map_rejected"] = bool(detection.get("rejected", false))
	var evidence: Array = []
	var raw: Variant = detection.get("evidence", [])
	if raw is Array:
		for item in raw:
			evidence.append(str(item))
	entry["normal_map_evidence"] = evidence


static func _walk_dir(dir_res: String, excludes: Array, plan: Array[Dictionary], project_index: Dictionary = {}) -> void:
	var rel := dir_res.trim_prefix("res://").trim_prefix("/").trim_prefix("\\")
	if rel != "" and _should_skip_dir(rel, excludes):
		return
	# Godot's EditorFileSystem ignores any directory containing .gdignore (and its subtree),
	# so reimport_files() would silently skip assets inside it.
	if FileAccess.file_exists(dir_res.path_join(".gdignore")):
		return
	var da := DirAccess.open(dir_res)
	if da == null:
		return

	for d in da.get_directories():
		_walk_dir(dir_res.path_join(d), excludes, plan, project_index)

	for fn in da.get_files():
		var ext := fn.get_extension().to_lower()
		if not ext in SUPPORTED_EXTS:
			continue
		var src_res := dir_res.path_join(fn)
		var imp_res := src_res + ".import"

		if not FileAccess.file_exists(imp_res):
			plan.append({
				"source": src_res,
				"mode": "skip",
				"base_mode": "skip",
				"eligible": false,
				"reason": "Missing .import sidecar",
				"reason_category": "missing_sidecar",
				"importer": "",
				"importer_version": 0,
				"uid": "",
				"old_dests": [],
				"mapped_params": {},
			})
			continue

		var cp := _load_import(imp_res)
		if cp == null or not cp.has_section("remap"):
			plan.append({
				"source": src_res,
				"mode": "skip",
				"base_mode": "skip",
				"eligible": false,
				"reason": "Unreadable .import sidecar",
				"reason_category": "unreadable_sidecar",
				"importer": "",
				"importer_version": 0,
				"uid": "",
				"old_dests": [],
				"mapped_params": {},
			})
			continue

		var importer := str(cp.get_value("remap", "importer", "")).strip_edges()
		var iver := int(cp.get_value("remap", "importer_version", 0))
		var uid := str(cp.get_value("remap", "uid", "")).strip_edges()
		var old_dests := _dest_list(cp)

		# Layered lightmap atlases use Godot's 2d_array_texture importer (or an
		# already-converted layered sidecar). Keep every params key, including
		# slices/horizontal and slices/vertical, and retarget only remap.
		if importer == "2d_array_texture" or importer == LAYERED_IMPORTER:
			if importer == LAYERED_IMPORTER and iver == LAYERED_IMPORTER_VERSION:
				var up_layered_params := {}
				if cp.has_section("params"):
					for k in cp.get_section_keys("params"):
						up_layered_params[k] = _import_value_to_string(cp.get_value("params", k, ""))
				plan.append({
					"source": src_res,
					"mode": "up_to_date",
					"base_mode": "up_to_date",
					"eligible": false,
					"reason": "Already on DirectStorage Texture2DArray",
					"reason_category": "up_to_date",
					"importer": importer,
					"importer_version": iver,
					"uid": uid,
					"old_dests": old_dests,
					"mapped_params": up_layered_params,
				})
				continue
			var layered_params := {}
			if cp.has_section("params"):
				for k in cp.get_section_keys("params"):
					layered_params[k] = _import_value_to_string(cp.get_value("params", k, ""))
			# Godot's VRAM Compressed/Uncompressed (2/3) maps onto this
			# importer's 0/1; leave other values untouched.
			if layered_params.has("compress/mode"):
				var mode_text := str(layered_params["compress/mode"]).strip_edges().trim_prefix("\"").trim_suffix("\"")
				var mode := int(mode_text)
				if mode == 2:
					layered_params["compress/mode"] = "0"
				elif mode == 3:
					layered_params["compress/mode"] = "1"
			layered_params["__layered_target"] = "true"
			plan.append({
				"source": src_res,
				"mode": "adopt",
				"base_mode": "adopt",
				"eligible": true,
				"reason": "Layered lightmap atlas -> DirectStorage Texture2DArray",
				"reason_category": "eligible",
				"importer": importer,
				"importer_version": iver,
				"uid": uid,
				"old_dests": old_dests,
				"mapped_params": layered_params,
				"target_importer": LAYERED_IMPORTER,
				"expected_version": LAYERED_IMPORTER_VERSION,
			})
			continue

		# A plain .exr is usually a 2D HDRI/skybox. The 2D DS importer does not
		# recognize exr, so never route it to directstorage_texture.
		if ext == "exr":
			plan.append({
				"source": src_res,
				"mode": "skip",
				"base_mode": "skip",
				"eligible": false,
				"reason": "2D .exr is not supported by the DirectStorage 2D importer",
				"reason_category": "unsupported_source",
				"importer": importer,
				"importer_version": iver,
				"uid": uid,
				"old_dests": old_dests,
				"mapped_params": {},
			})
			continue

		if importer != TARGET_IMPORTER:
			var params := {}
			if cp.has_section("params"):
				for k in cp.get_section_keys("params"):
					params[k] = _import_value_to_string(cp.get_value("params", k, ""))

			var mapped_res: Array
			var detection := {}
			if ext == "dds":
				var compat := check_dds_compatibility(src_res)
				if not bool(compat.get("compatible", false)):
					mapped_res = [null, str(compat.get("reason", "Incompatible DDS - kept on Godot's importer")), false]
				else:
					mapped_res = map_dds_params(params, compat)
			else:
				if str(params.get("compress/normal_map", "0")).strip_edges() == "0":
					detection = NORMAL_DETECTOR.detect(src_res, params, project_index)
				mapped_res = map_texture_params(params, 0, DEFAULT_LOSSLESS_POLICY, src_res, detection)

			var mapped_dict = mapped_res[0]
			var reason_str: String = mapped_res[1]
			var is_eligible: bool = mapped_res[2]

			if not is_eligible:
				var skip_category := "unsupported_codec"
				if ext == "dds":
					skip_category = "dds_incompatible"
				elif str(params.get("compress/mode", "2")).strip_edges() == "0":
					skip_category = "lossless_skipped_only_lossy"
				var skip_entry := {
					"source": src_res,
					"mode": "skip",
					"base_mode": "skip",
					"eligible": false,
					"reason": reason_str,
					"reason_category": skip_category,
					"importer": importer,
					"importer_version": iver,
					"uid": uid,
					"old_dests": old_dests,
					"mapped_params": {},
				}
				if ext != "dds" and str(params.get("compress/mode", "2")).strip_edges() == "0":
					skip_entry["_lossless_params"] = params
					skip_entry["_normal_detection"] = detection
				_apply_normal_detection(skip_entry, detection)
				plan.append(skip_entry)
			else:
				var adopt_entry := {
					"source": src_res,
					"mode": "adopt",
					"base_mode": "adopt",
					"eligible": true,
					"reason": reason_str,
					"reason_category": "eligible",
					"importer": importer,
					"importer_version": iver,
					"uid": uid,
					"old_dests": old_dests,
					"mapped_params": mapped_dict if mapped_dict is Dictionary else _fresh_ds_defaults(),
				}
				_apply_normal_detection(adopt_entry, detection)
				plan.append(adopt_entry)
		elif ext == "dds" and not bool(check_dds_compatibility(src_res).get("compatible", false)):
			var dds_compat := check_dds_compatibility(src_res)
			plan.append({
				"source": src_res,
				"mode": "skip",
				"base_mode": "skip",
				"eligible": false,
				"reason": str(dds_compat.get("reason", "Incompatible DDS")) + " (switch Import As to DDS in Import dock)",
				"reason_category": "dds_incompatible",
				"importer": importer,
				"importer_version": iver,
				"uid": uid,
				"old_dests": old_dests,
				"mapped_params": {},
			})
		elif iver < TARGET_VERSION:
			# An older sidecar still carries compression/source; translate it so the dialog lists
			# the real action (a legacy normal map is not "VRAM Compressed"). Its own mode is part
			# of that answer, so start from the parameters the sidecar states.
			var upgrade_params := _existing_ds_params(cp)
			if cp.has_section("params") and not _has_color_options(cp):
				var legacy_src := int(cp.get_value("params", "compression/source", 1))
				upgrade_params.merge(_legacy_source_options(legacy_src), true)
			plan.append({
				"source": src_res,
				"mode": "upgrade",
				"base_mode": "upgrade",
				"eligible": true,
				"reason": "Upgrade importer v%d -> v%d" % [iver, TARGET_VERSION],
				"reason_category": "eligible",
				"importer": importer,
				"importer_version": iver,
				"uid": uid,
				"old_dests": old_dests,
				"mapped_params": upgrade_params,
			})
		else:
			# Up to date importer version: check if artifact exists and is valid
			var missing := false
			if old_dests.is_empty():
				missing = true
			else:
				for d in old_dests:
					if not FileAccess.file_exists(d) or not _dstex_readable(d):
						missing = true
						break
			if missing:
				plan.append({
					"source": src_res,
					"mode": "repair",
					"base_mode": "repair",
					"eligible": true,
					"reason": "DirectStorage artifact missing or corrupt",
					"reason_category": "eligible",
					"importer": importer,
					"importer_version": iver,
					"uid": uid,
					"old_dests": old_dests,
					"mapped_params": _existing_ds_params(cp),
				})
			else:
				plan.append({
					"source": src_res,
					"mode": "up_to_date",
					"base_mode": "up_to_date",
					"eligible": false,
					"reason": "Already on DirectStorage Texture",
					"reason_category": "up_to_date",
					"importer": importer,
					"importer_version": iver,
					"uid": uid,
					"old_dests": old_dests,
					"mapped_params": _existing_ds_params(cp),
				})


# ==============================================================================
# Coverage Reporting & Embedded Texture Containers
# ==============================================================================

## Finds .gltf/.glb containers respecting the scanner's skip rules and returns
## structured metadata for those that actually contain embedded images. Each
## entry: {"source", "embedded_image_count", "embedded_normal_texture_count"}.
## `embedded_normal_texture_count` counts material normalTexture slots whose
## image is embedded (metadata only, no pixel decoding).
static func inspect_embedded_texture_containers(excludes: Array = []) -> Array[Dictionary]:
	var out: Array[Dictionary] = []
	_walk_embedded_containers("res://", excludes, out)
	out.sort_custom(func(a: Dictionary, b: Dictionary) -> bool:
		return str(a.get("source", "")) < str(b.get("source", ""))
	)
	return out


## Finds .gltf/.glb containers respecting the scanner's skip rules so the coverage
## report can list textures embedded in files this migration tool cannot rewrite.
## Containers without embedded images are omitted.
static func discover_embedded_texture_containers(excludes: Array = []) -> Array[String]:
	var out: Array[String] = []
	for container in inspect_embedded_texture_containers(excludes):
		out.append(str(container.get("source", "")))
	return out


static func _walk_embedded_containers(dir_res: String, excludes: Array, out: Array[Dictionary]) -> void:
	var rel := dir_res.trim_prefix("res://").trim_prefix("/").trim_prefix("\\")
	if rel != "" and _should_skip_dir(rel, excludes):
		return
	if FileAccess.file_exists(dir_res.path_join(".gdignore")):
		return
	var da := DirAccess.open(dir_res)
	if da == null:
		return
	for d in da.get_directories():
		_walk_embedded_containers(dir_res.path_join(d), excludes, out)
	for fn in da.get_files():
		if fn.get_extension().to_lower() in EMBEDDED_TEXTURE_CONTAINER_EXTS:
			var info := _inspect_embedded_texture_container(dir_res.path_join(fn))
			if not info.is_empty():
				out.append(info)


static func _read_embedded_container_json(path: String) -> Variant:
	var f := FileAccess.open(path, FileAccess.READ)
	if f == null:
		return null
	if path.get_extension().to_lower() == "gltf":
		var text := f.get_as_text()
		f.close()
		return JSON.parse_string(text)
	var header := f.get_buffer(20)
	if header.size() < 20:
		f.close()
		return null
	if header.decode_u32(0) != 0x46546C67 or header.decode_u32(16) != 0x4E4F534A:
		f.close()
		return null
	var chunk_len := int(header.decode_u32(12))
	if chunk_len <= 0 or 20 + chunk_len > int(f.get_length()):
		f.close()
		return null
	f.seek(20)
	var chunk := f.get_buffer(chunk_len)
	f.close()
	return JSON.parse_string(chunk.get_string_from_utf8())


static func _inspect_embedded_texture_container(path: String) -> Dictionary:
	var doc: Variant = _read_embedded_container_json(path)
	if not doc is Dictionary:
		return {}
	var doc_dict: Dictionary = doc
	var images_raw: Variant = doc_dict.get("images", [])
	if not images_raw is Array:
		return {}
	var images: Array = images_raw
	if images.is_empty():
		return {}
	var embedded_indices := {}
	var embedded_image_count := 0
	for i in range(images.size()):
		var img_raw: Variant = images[i]
		if not img_raw is Dictionary:
			continue
		var img: Dictionary = img_raw
		var uri := str(img.get("uri", ""))
		if img.has("bufferView") or uri.begins_with("data:"):
			embedded_indices[i] = true
			embedded_image_count += 1
	if embedded_image_count == 0:
		return {}
	var embedded_normal_texture_count := 0
	var textures_raw: Variant = doc_dict.get("textures", [])
	var materials_raw: Variant = doc_dict.get("materials", [])
	if textures_raw is Array and materials_raw is Array:
		var textures: Array = textures_raw
		var materials: Array = materials_raw
		for mat_raw in materials:
			if not mat_raw is Dictionary:
				continue
			var mat: Dictionary = mat_raw
			var normal_raw: Variant = mat.get("normalTexture", null)
			if not normal_raw is Dictionary:
				continue
			var tex_index := int((normal_raw as Dictionary).get("index", -1))
			if tex_index < 0 or tex_index >= textures.size():
				continue
			var tex_raw: Variant = textures[tex_index]
			if not tex_raw is Dictionary:
				continue
			var source_index := int((tex_raw as Dictionary).get("source", -1))
			if embedded_indices.has(source_index):
				embedded_normal_texture_count += 1
	return {
		"source": path,
		"embedded_image_count": embedded_image_count,
		"embedded_normal_texture_count": embedded_normal_texture_count,
	}


## Builds a pure coverage report for a scan plan and the entries selected for migration.
## projected_vram_delta_bytes estimates the selected lossless entries' VRAM after migration:
## uncompressed targets use the full uncompressed footprint; compressed targets divide it by
## 8 (S3TC) or by 4 when high_quality/BC7 is requested. projected_vram_compressed_bytes is
## the same selection if all those entries used S3TC VRAM Compressed (bytes / 8).
static func build_coverage_report(
		plan: Array,
		selected_entries: Array,
		embedded_containers: Array = [],
		lossless_policy: int = DEFAULT_LOSSLESS_POLICY
) -> Dictionary:
	var selected_sources := {}
	for e in selected_entries:
		if e is Dictionary and bool(e.get("eligible", false)):
			selected_sources[str(e.get("source", ""))] = true

	var total_bytes := 0
	var migrated_count := 0
	var migrated_bytes := 0
	var already_count := 0
	var already_bytes := 0
	var skipped_count := 0
	var skipped_bytes := 0
	var skipped_by_reason: Dictionary = {}
	var skipped_candidates: Array[Dictionary] = []
	var projected_vram_delta := 0
	var projected_vram_compressed := 0

	for raw in plan:
		if not raw is Dictionary:
			continue
		var entry: Dictionary = raw
		var src := str(entry.get("source", ""))
		var bytes := int(entry.get("estimated_bytes", 0))
		total_bytes += bytes
		var mode := str(entry.get("mode", "skip"))
		var base_mode := str(entry.get("base_mode", mode))
		if selected_sources.has(src):
			migrated_count += 1
			migrated_bytes += bytes
			if entry.has("_lossless_params"):
				projected_vram_delta += _projected_vram_delta_for_entry(entry)
				projected_vram_compressed += int(bytes / 8)
		elif mode == "up_to_date" or base_mode == "up_to_date":
			already_count += 1
			already_bytes += bytes
		else:
			skipped_count += 1
			skipped_bytes += bytes
			var category := str(entry.get("reason_category", ""))
			if bool(entry.get("eligible", false)):
				category = "eligible_unselected"
			elif category.is_empty():
				category = "unknown"
			var bucket: Dictionary = skipped_by_reason.get(category, {"count": 0, "bytes": 0})
			bucket["count"] = int(bucket["count"]) + 1
			bucket["bytes"] = int(bucket["bytes"]) + bytes
			skipped_by_reason[category] = bucket
			skipped_candidates.append({
				"source": src,
				"estimated_bytes": bytes,
				"reason": str(entry.get("reason", "")),
				"reason_category": category,
			})

	skipped_candidates.sort_custom(func(a: Dictionary, b: Dictionary) -> bool:
		if int(a.get("estimated_bytes", 0)) == int(b.get("estimated_bytes", 0)):
			return str(a.get("source", "")) < str(b.get("source", ""))
		return int(a.get("estimated_bytes", 0)) > int(b.get("estimated_bytes", 0))
	)
	if skipped_candidates.size() > COVERAGE_MAX_LARGEST_SKIPPED:
		skipped_candidates.resize(COVERAGE_MAX_LARGEST_SKIPPED)

	var container_files: Array[String] = []
	var container_embedded_images := 0
	var container_normal_refs := 0
	var has_container_details := false
	for container in embedded_containers:
		if container is Dictionary:
			var info: Dictionary = container
			container_files.append(str(info.get("source", "")))
			container_embedded_images += int(info.get("embedded_image_count", 0))
			container_normal_refs += int(info.get("embedded_normal_texture_count", 0))
			has_container_details = true
		else:
			container_files.append(str(container))
	container_files.sort()
	var embedded_report := {
		"count": container_files.size(),
		"files": container_files,
	}
	if has_container_details:
		embedded_report["embedded_image_count"] = container_embedded_images
		embedded_report["embedded_normal_texture_count"] = container_normal_refs

	var ratio := 0.0
	if total_bytes > 0:
		ratio = float(migrated_bytes) / float(total_bytes)

	return {
		"schema": COVERAGE_SCHEMA,
		"lossless_policy": lossless_policy_name(lossless_policy),
		"total_discovered": plan.size(),
		"total_bytes": total_bytes,
		"migrated_count": migrated_count,
		"migrated_bytes": migrated_bytes,
		"migrated_ratio": ratio,
		"already_directstorage_count": already_count,
		"already_directstorage_bytes": already_bytes,
		"skipped_count": skipped_count,
		"skipped_bytes": skipped_bytes,
		"skipped_by_reason": skipped_by_reason,
		"largest_skipped": skipped_candidates,
		"projected_vram_delta_bytes": projected_vram_delta,
		"projected_vram_compressed_bytes": projected_vram_compressed,
		"embedded_containers": embedded_report,
	}


# ==============================================================================
# ZIP Backup Creation & Restore
# ==============================================================================

## Creates a ZIP backup containing the exact original .import files and a manifest.json.
## The backup is saved inside backup_dir (default: res://.dsgd_migration_backup).
static func create_zip_backup(entries_to_backup: Array, backup_dir: String = DEFAULT_BACKUP_DIR) -> Dictionary:
	var abs_backup_dir := ProjectSettings.globalize_path(backup_dir)
	if not DirAccess.dir_exists_absolute(abs_backup_dir):
		var mk := DirAccess.make_dir_recursive_absolute(abs_backup_dir)
		if mk != OK:
			return {"ok": false, "error": "Failed to create backup directory: %s" % error_string(mk)}

	# Ensure .gdignore is present inside backup_dir so Godot never scans it
	var gdignore_path := backup_dir.path_join(".gdignore")
	if not FileAccess.file_exists(gdignore_path):
		var gf := FileAccess.open(gdignore_path, FileAccess.WRITE)
		if gf != null:
			gf.store_string("")
			gf.close()

	var dt := Time.get_datetime_dict_from_system()
	var time_str := "%04d%02d%02d_%02d%02d%02d" % [dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second]
	var zip_name := "backup_%s.zip" % time_str
	var zip_res_path := backup_dir.path_join(zip_name)
	var zip_abs_path := ProjectSettings.globalize_path(zip_res_path)

	if not ClassDB.class_exists("ZIPPacker"):
		return {"ok": false, "error": "ZIP archive writing is not available in this Godot build (module_zip_enabled=no). Compile Godot with module_zip_enabled=yes."}
	var packer: RefCounted = ClassDB.instantiate("ZIPPacker")
	if packer == null:
		return {"ok": false, "error": "Could not create a ZIPPacker instance."}
	var open_err: Error = packer.open(zip_abs_path, ZIP_APPEND_CREATE)
	if open_err != OK:
		return {"ok": false, "error": "Failed to open ZIPPacker at %s: %s" % [zip_res_path, error_string(open_err)]}

	var manifest_entries: Array = []
	var counter := 0

	for e in entries_to_backup:
		var src_res := str(e.get("source", ""))
		var imp_res := src_res + ".import"
		var imp_bytes := _read_bytes(imp_res)
		var src_bytes := _read_bytes(src_res)
		if imp_bytes.is_empty():
			continue

		counter += 1
		var zip_entry_name := "imports/%04d.import" % counter

		packer.start_file(zip_entry_name)
		packer.write_file(imp_bytes)
		packer.close_file()

		manifest_entries.append({
			"source": src_res,
			"import": imp_res,
			"zip_entry": zip_entry_name,
			"uid": str(e.get("uid", "")),
			"importer": str(e.get("importer", "")),
			"importer_version": int(e.get("importer_version", 0)),
			"source_sha256": _sha256_bytes(src_bytes),
			"import_sha256": _sha256_bytes(imp_bytes),
			"old_dests": e.get("old_dests", []),
			"mode": str(e.get("mode", "")),
			"status": "backed_up",
		})

	var manifest := {
		"schema": SCHEMA,
		"tool_version": "1.0.0",
		"created_unix": Time.get_unix_time_from_system(),
		"created_datetime": Time.get_datetime_string_from_system(),
		"project_root": "res://",
		"target_importer": TARGET_IMPORTER,
		"target_importer_version": TARGET_VERSION,
		"entries": manifest_entries,
	}

	var manifest_bytes := JSON.stringify(manifest, "  ").to_utf8_buffer()
	packer.start_file("manifest.json")
	packer.write_file(manifest_bytes)
	packer.close_file()

	packer.close()

	return {
		"ok": true,
		"zip_res_path": zip_res_path,
		"zip_abs_path": zip_abs_path,
		"count": manifest_entries.size(),
		"manifest": manifest,
	}


## Reads every backup manifest once and indexes the newest stock-Texture2D sidecar
## for each source path. Newest backups are considered first by get_available_backups.
static func build_backup_sidecar_index(backup_dir: String = DEFAULT_BACKUP_DIR) -> Dictionary:
	var index := {}
	if not ClassDB.class_exists("ZIPReader"):
		return index
	for zip_res in get_available_backups(backup_dir):
		var zip_abs := ProjectSettings.globalize_path(zip_res)
		var reader: RefCounted = ClassDB.instantiate("ZIPReader")
		if reader == null:
			continue
		if reader.open(zip_abs) != OK:
			continue
		var manifest_raw: PackedByteArray = reader.read_file("manifest.json")
		reader.close()
		if manifest_raw.is_empty():
			continue
		var parsed: Variant = JSON.parse_string(manifest_raw.get_string_from_utf8())
		if not parsed is Dictionary or not (parsed as Dictionary).has("entries"):
			continue
		for raw_entry in (parsed as Dictionary)["entries"]:
			if not raw_entry is Dictionary:
				continue
			var entry: Dictionary = raw_entry
			var src := str(entry.get("source", ""))
			if src.is_empty() or index.has(src):
				continue
			var importer := str(entry.get("importer", ""))
			if importer.is_empty() or importer == TARGET_IMPORTER or importer == LAYERED_IMPORTER:
				continue
			var zip_entry := str(entry.get("zip_entry", ""))
			if zip_entry.is_empty():
				continue
			index[src] = {
				"zip_res_path": zip_res,
				"zip_entry": zip_entry,
				"uid": str(entry.get("uid", "")),
				"source_sha256": str(entry.get("source_sha256", "")),
				"importer": importer,
				"importer_version": int(entry.get("importer_version", 0)),
			}
	return index


static func read_backup_import_sidecar(info: Dictionary) -> Dictionary:
	if not ClassDB.class_exists("ZIPReader"):
		return {"ok": false, "error": "ZIP archive reading is not available in this Godot build (module_zip_enabled=no)."}
	var zip_res := str(info.get("zip_res_path", ""))
	var zip_entry := str(info.get("zip_entry", ""))
	if zip_res.is_empty() or zip_entry.is_empty():
		return {"ok": false, "error": "Missing backup sidecar reference"}
	if not zip_entry.begins_with("imports/") or not zip_entry.ends_with(".import") or zip_entry.contains(".."):
		return {"ok": false, "error": "Rejected backup sidecar path"}
	var reader: RefCounted = ClassDB.instantiate("ZIPReader")
	if reader == null:
		return {"ok": false, "error": "Could not create a ZIPReader instance."}
	if reader.open(ProjectSettings.globalize_path(zip_res)) != OK:
		return {"ok": false, "error": "Failed to open backup ZIP"}
	var bytes: PackedByteArray = reader.read_file(zip_entry)
	reader.close()
	if bytes.is_empty():
		return {"ok": false, "error": "Failed to read %s from backup ZIP" % zip_entry}
	return {"ok": true, "bytes": bytes}


## Lists all existing backup ZIP files in backup_dir (plus legacy addon backup dir
## when using the default path), sorted newest first by backup filename.
static func get_available_backups(backup_dir: String = DEFAULT_BACKUP_DIR) -> Array[String]:
	var dirs: Array[String] = [backup_dir]
	if backup_dir == DEFAULT_BACKUP_DIR and LEGACY_BACKUP_DIR != backup_dir:
		dirs.append(LEGACY_BACKUP_DIR)
	var out: Array[String] = []
	for dir_path in dirs:
		var da := DirAccess.open(dir_path)
		if da == null:
			continue
		for fn in da.get_files():
			if fn.ends_with(".zip") and fn.begins_with("backup_"):
				out.append(dir_path.path_join(fn))
	out.sort_custom(func(a: String, b: String) -> bool:
		return a.get_file() > b.get_file()
	)
	return out


# ==============================================================================
# .import Mutation & Migration Execution
# ==============================================================================

## Rewrites a .import file's bytes with in-place UID preservation and DirectStorage params.
static func rewrite_import(raw: PackedByteArray, mode: String, mapped_params: Dictionary = {}) -> PackedByteArray:
	var lines := raw.get_string_from_utf8().split("\n")
	var out: Array[String] = []
	var section := ""
	var params_written := false
	var legacy_source := ""

	var layered_target := str(mapped_params.get("__layered_target", "")) == "true"
	var target_importer_name := LAYERED_IMPORTER if layered_target else TARGET_IMPORTER
	var target_type := LAYERED_TYPE if layered_target else "Texture2D"
	# Layered sidecars keep only their own 2d_array-style params. Seeding from
	# the 2D DS_DEFAULTS injected unrelated compression/* keys into them.
	var target_params := {} if layered_target else _fresh_ds_defaults()
	for k in mapped_params.keys():
		if k != "__layered_target":
			target_params[k] = str(mapped_params[k])

	for i in lines.size():
		var ln: String = lines[i]
		var s := ln.strip_edges()

		if s.begins_with("[") and s.ends_with("]"):
			if section == "params" and mode == "adopt" and not params_written:
				for k in target_params.keys():
					out.append("%s=%s" % [k, target_params[k]])
				params_written = true
			section = s.substr(1, s.length() - 2)
			out.append(ln)
			continue

		if section == "remap":
			var stripped := ln.lstrip(" \t")
			if stripped.begins_with("importer=") and mode == "adopt":
				out.append("importer=\"%s\"" % target_importer_name)
			elif stripped.begins_with("type=") and mode == "adopt":
				out.append("type=\"%s\"" % target_type)
			elif stripped.begins_with("importer_version=") and (mode == "adopt" or mode == "upgrade"):
				# Setting version to 0 forces Godot's filesystem cache to invalidate and reimport
				out.append("importer_version=0")
			elif mode == "adopt" and _is_remap_path_key(stripped):
				# Dropping the old artifact mapping is mandatory: rewriting only
				# importer/type/version leaves Godot resolving the source to the
				# superseded .ctex (or .bptc.ctexarray) because _get_path_and_type
				# takes the first matching path/path.<feature> key. With no
				# artifact key the forced reimport regenerates a fresh .dstex path.
				continue
			else:
				out.append(ln)
		elif section == "deps" and mode == "adopt" and _is_dest_key(s):
			continue # Superseded artifact list; reimport rewrites it
		elif section == "params" and mode == "upgrade" and s.begins_with("compression/source="):
			legacy_source = s.split("=")[1].strip_edges().trim_prefix("\"").trim_suffix("\"")
			continue # Translated into the v5 triple below
		elif section == "params" and mode == "adopt":
			continue # Drop old texture params
		else:
			out.append(ln)

	# If [params] was the last section, or if there was no [params] section
	if mode == "adopt" and not params_written:
		if section != "params":
			out.append("")
			out.append("[params]")
			out.append("")
		for k in target_params.keys():
			out.append("%s=%s" % [k, target_params[k]])
		params_written = true

	if mode == "upgrade":
		if not legacy_source.is_empty():
			var legacy_has_colors := false
			for k in COLOR_OPTION_KEYS:
				if _params_has_key(out, k):
					legacy_has_colors = true
					break
			if not legacy_has_colors:
				target_params.merge(_legacy_source_options(int(legacy_source)), true)

		# Explicit caller parameters win over the legacy translation and over the sidecar.
		for k in mapped_params.keys():
			target_params[k] = str(mapped_params[k])

		# Override the keys the caller named in place; every other [params] line is preserved.
		var existing_keys := {}
		var cur := ""
		for i2 in out.size():
			var t := str(out[i2]).strip_edges()
			if t.begins_with("[") and t.ends_with("]"):
				cur = t.substr(1, t.length() - 2)
				continue
			if cur != "params" or not t.contains("="):
				continue
			var key := t.split("=")[0].strip_edges()
			existing_keys[key] = true
			if mapped_params.has(key):
				out[i2] = "%s=%s" % [key, str(mapped_params[key])]

		if not params_written and section != "params":
			out.append("")
			out.append("[params]")
			out.append("")
		for k in target_params.keys():
			if not existing_keys.has(k):
				out.append("%s=%s" % [k, target_params[k]])

	return "\n".join(PackedStringArray(out)).to_utf8_buffer()


## True when the [params] section of an already-built line list carries `key`.
static func _params_has_key(lines: Array[String], key: String) -> bool:
	var cur := ""
	for ln in lines:
		var t := str(ln).strip_edges()
		if t.begins_with("[") and t.ends_with("]"):
			cur = t.substr(1, t.length() - 2)
			continue
		if cur == "params" and t.begins_with(key + "="):
			return true
	return false


## True for a stripped .import assignment line naming a remap artifact: `path` or
## `path.<feature>` (for example `path.s3tc="...ctex"`).
static func _is_remap_path_key(stripped: String) -> bool:
	var eq := stripped.find("=")
	var key := stripped.substr(0, eq).strip_edges() if eq >= 0 else stripped
	return key == "path" or key.begins_with("path.")


## True for the [deps] keys that enumerate imported artifacts.
static func _is_dest_key(stripped: String) -> bool:
	var eq := stripped.find("=")
	var key := stripped.substr(0, eq).strip_edges() if eq >= 0 else stripped
	return key == "files" or key == "dest_files"


## Restores a stock Texture2D sidecar from the backup index recorded on a revert entry.
## Validates source existence/hash and UID; rolls back on UID mismatch.
static func _apply_revert_sidecar(
		e: Dictionary,
		src_res: String,
		imp_res: String,
		previous_raw: PackedByteArray
) -> Dictionary:
	if _validate_restore_target(src_res, imp_res).is_empty():
		return {"ok": false, "error": "Invalid revert target"}
	if not FileAccess.file_exists(src_res):
		return {"ok": false, "error": "Source image missing since backup"}
	var expected_sha := str(e.get("revert_source_sha256", ""))
	if expected_sha.is_empty() or _sha256_bytes(_read_bytes(src_res)) != expected_sha:
		return {"ok": false, "error": "Source image modified since backup"}
	var info := {
		"zip_res_path": str(e.get("revert_zip_path", "")),
		"zip_entry": str(e.get("revert_zip_entry", "")),
	}
	var read_res := read_backup_import_sidecar(info)
	if not bool(read_res.get("ok", false)):
		return {"ok": false, "error": str(read_res.get("error", "Failed to read backup sidecar"))}
	var original_bytes: PackedByteArray = read_res.get("bytes", PackedByteArray())
	var err := _atomic_write_bytes(imp_res, original_bytes)
	if err != OK:
		return {"ok": false, "error": "Atomic write failed: %s" % error_string(err)}
	var post_cp := _load_import(imp_res)
	if post_cp == null:
		_atomic_write_bytes(imp_res, previous_raw)
		return {"ok": false, "error": "Restored sidecar is unreadable"}
	var post_importer := str(post_cp.get_value("remap", "importer", ""))
	var post_uid := str(post_cp.get_value("remap", "uid", ""))
	var expected_importer := str(e.get("target_importer", "texture"))
	if post_importer != expected_importer or post_importer == TARGET_IMPORTER or post_importer == LAYERED_IMPORTER:
		_atomic_write_bytes(imp_res, previous_raw)
		return {"ok": false, "error": "Backup sidecar is not a stock Godot importer sidecar"}
	var expected_uid := str(e.get("uid", ""))
	if not expected_uid.is_empty() and post_uid != expected_uid:
		_atomic_write_bytes(imp_res, previous_raw)
		return {"ok": false, "error": "UID mismatch after revert"}
	return {"ok": true}


## Applies migration to selected entries: rewrites .import files.
## Returns {"ok": true, "reimport_sources": Array[String], "failed": Array[Dictionary]}.
## When full_plan is supplied, also attaches "coverage" for the active policy.
static func apply_migration(
		entries: Array,
		full_plan: Array = [],
		lossless_policy: int = DEFAULT_LOSSLESS_POLICY
) -> Dictionary:
	var reimport_sources: Array[String] = []
	var failed: Array[Dictionary] = []
	var pending_entries: Array[Dictionary] = []

	for e in entries:
		if not bool(e.get("eligible", false)):
			continue
		var src_res := str(e.get("source", ""))
		var imp_res := src_res + ".import"
		var raw := _read_bytes(imp_res)
		if raw.is_empty():
			failed.append({"source": src_res, "error": "Could not read .import"})
			continue

		var mode := str(e.get("mode", "adopt"))
		if mode == "revert":
			var revert_res := _apply_revert_sidecar(e, src_res, imp_res, raw)
			if not bool(revert_res.get("ok", false)):
				failed.append({"source": src_res, "error": str(revert_res.get("error", "Revert failed"))})
				continue
			reimport_sources.append(src_res)
			continue

		var mapped_params: Dictionary = e.get("mapped_params", {})
		var rewritten := rewrite_import(raw, mode, mapped_params)

		var err := _atomic_write_bytes(imp_res, rewritten)
		if err != OK:
			failed.append({"source": src_res, "error": "Atomic write failed: %s" % error_string(err)})
			continue

		# Verify UID preservation
		var post_cp := _load_import(imp_res)
		var post_uid := str(post_cp.get_value("remap", "uid", "")) if post_cp != null else ""
		if not post_uid.is_empty() and not str(e.get("uid", "")).is_empty():
			if post_uid != str(e.get("uid", "")):
				failed.append({"source": src_res, "error": "UID mismatch after rewrite"})
				continue

		var layered := str(mapped_params.get("__layered_target", "")) == "true"
		pending_entries.append({
			"source": src_res,
			"mode": mode,
			"params": mapped_params.duplicate(true),
			"importer": str(e.get("target_importer", LAYERED_IMPORTER if layered else TARGET_IMPORTER)),
			"version": int(e.get("expected_version", LAYERED_IMPORTER_VERSION if layered else TARGET_VERSION)),
			"attempts": 0,
		})
		reimport_sources.append(src_res)

	# The repair marker is replaced on every apply, so a new migration cannot
	# inherit a stale repair list from an earlier run.
	_write_pending_migration(pending_entries)

	var result := {
		"ok": failed.is_empty(),
		"reimport_sources": reimport_sources,
		"failed": failed,
	}
	if not full_plan.is_empty():
		result["coverage"] = build_coverage_report(
			full_plan,
			entries,
			inspect_embedded_texture_containers(),
			lossless_policy
		)
	return result


## Writes the pending-repair marker. An empty list removes any previous marker.
## The marker lives under res://.godot so Godot never scans or imports it.
static func _write_pending_migration(entries: Array[Dictionary]) -> int:
	if entries.is_empty():
		_clear_pending_migration()
		return OK
	var payload := {
		"schema": PENDING_MIGRATION_SCHEMA,
		"entries": entries,
	}
	return _atomic_write_bytes(PENDING_MIGRATION_PATH, JSON.stringify(payload).to_utf8_buffer())


static func _load_pending_migration() -> Array[Dictionary]:
	var raw := _read_bytes(PENDING_MIGRATION_PATH)
	if raw.is_empty():
		return []
	var parsed: Variant = JSON.parse_string(raw.get_string_from_utf8())
	if not (parsed is Dictionary):
		return []
	var payload: Dictionary = parsed
	if int(payload.get("schema", -1)) != PENDING_MIGRATION_SCHEMA:
		return []
	var out: Array[Dictionary] = []
	for item in payload.get("entries", []):
		if item is Dictionary:
			out.append(item)
	return out


static func _clear_pending_migration() -> void:
	if not FileAccess.file_exists(PENDING_MIGRATION_PATH):
		return
	var err := DirAccess.remove_absolute(ProjectSettings.globalize_path(PENDING_MIGRATION_PATH))
	if err != OK:
		push_warning("Migration: failed to clear pending repair marker: %s" % error_string(err))


## Repairs sidecars that the editor rewrote with the stock importer before our
## import plugin was registered (cold first scan imports before plugin init).
## Verified sidecars are dropped from the marker; the marker is removed once no
## entry remains. Bounded to PENDING_MIGRATION_MAX_ATTEMPTS so a permanently
## failing source cannot be rewritten on every editor start.
static func repair_pending_migration() -> Dictionary:
	var pending := _load_pending_migration()
	if pending.is_empty():
		return {"repaired": [], "failed": [], "pending": 0}

	var repaired: Array[String] = []
	var failed: Array[Dictionary] = []
	var remaining: Array[Dictionary] = []

	for item in pending:
		var src := str(item.get("source", ""))
		var imp_res := src + ".import"
		var cp := _load_import(imp_res)
		if cp == null:
			failed.append({"source": src, "error": "Unreadable .import during repair"})
			remaining.append(item)
			continue

		var expected_importer := str(item.get("importer", TARGET_IMPORTER))
		var expected_version := int(item.get("version", TARGET_VERSION))
		var importer := str(cp.get_value("remap", "importer", ""))
		var iver := int(cp.get_value("remap", "importer_version", -1))

		# importer_version=0 means the rewrite happened but no import has run yet.
		# Keep that entry pending: the early pass may still be about to revert it.
		if importer == expected_importer and iver >= expected_version:
			continue

		var attempts := int(item.get("attempts", 0)) + 1
		if attempts > PENDING_MIGRATION_MAX_ATTEMPTS:
			failed.append({"source": src, "error": "Repair attempt limit reached"})
			continue

		var raw := _read_bytes(imp_res)
		if raw.is_empty():
			failed.append({"source": src, "error": "Could not read .import"})
			remaining.append(item)
			continue

		var mode := str(item.get("mode", "adopt"))
		var params: Dictionary = item.get("params", {})
		var err := _atomic_write_bytes(imp_res, rewrite_import(raw, mode, params))
		if err != OK:
			failed.append({"source": src, "error": "Repair write failed: %s" % error_string(err)})
			remaining.append(item)
			continue

		item["attempts"] = attempts
		remaining.append(item)
		repaired.append(src)

	if remaining.is_empty():
		_clear_pending_migration()
	else:
		_write_pending_migration(remaining)

	return {"repaired": repaired, "failed": failed, "pending": remaining.size()}


# ==============================================================================
# Verification & Old Artifact Cleanup
# ==============================================================================

## Verifies migrated entries after EditorFileSystem has reimported them.
static func verify_migration(entries: Array) -> Array[Dictionary]:
	var results: Array[Dictionary] = []

	for e in entries:
		var src_res := str(e.get("source", ""))
		var imp_res := src_res + ".import"
		var cp := _load_import(imp_res)
		if cp == null:
			results.append({"source": src_res, "verified": false, "detail": "Unreadable .import after reimport"})
			continue

		var is_revert := str(e.get("mode", "")) == "revert"
		var importer := str(cp.get_value("remap", "importer", ""))
		var iver := int(cp.get_value("remap", "importer_version", -1))
		var uid := str(cp.get_value("remap", "uid", ""))
		var dests := _dest_list(cp)

		var checks: Array[String] = []
		var expected_importer := str(e.get("target_importer", "texture" if is_revert else TARGET_IMPORTER))
		var expected_version := int(e.get("expected_version", TARGET_VERSION))
		if importer != expected_importer:
			checks.append("importer=%s (expected %s)" % [importer, expected_importer])
		if not is_revert and iver != expected_version:
			checks.append("importer_version=%d (expected %d)" % [iver, expected_version])
		if not str(e.get("uid", "")).is_empty() and uid != str(e.get("uid", "")):
			checks.append("UID changed")
		if dests.is_empty():
			checks.append("No destination artifacts listed")

		for d in dests:
			if not FileAccess.file_exists(d):
				checks.append("Missing artifact: %s" % d.get_file())
			elif is_revert:
				if not _ctex_readable(d):
					checks.append("Corrupt or invalid .ctex: %s" % d.get_file())
			elif not _dstex_readable(d):
				checks.append("Corrupt or invalid .dstex: %s" % d.get_file())

		var ok := checks.is_empty()
		var ok_detail := "Verified OK (Texture2D .ctex valid, UID preserved)" if is_revert else "Verified OK (.dstex valid, UID preserved)"
		results.append({
			"source": src_res,
			"verified": ok,
			"detail": ok_detail if ok else "; ".join(PackedStringArray(checks)),
			"new_dests": dests,
		})

	return results


static func _ctex_readable(res_path: String) -> bool:
	if not res_path.to_lower().ends_with(".ctex"):
		return false
	var bytes := _read_bytes(res_path)
	if bytes.size() < 4:
		return false
	return bytes[0] == 0x47 and bytes[1] == 0x53 and bytes[2] == 0x54 and bytes[3] == 0x32


## The subset of `selected` scan entries whose post-reimport verification passed.
## Keeps the scan dictionaries (and therefore old_dests) intact for the cleanup, and attaches the
## verification's `new_dests`: the scan entries are what carry `old_dests`, the verify results are
## what carry `new_dests`, so the current-destination guard needs both halves in one dictionary.
static func filter_verified_entries(selected: Array, verify_results: Array) -> Array:
	var verified := {}
	for v in verify_results:
		if bool(v.get("verified", false)):
			verified[str(v.get("source", ""))] = v

	var out: Array = []
	for e in selected:
		var src := str(e.get("source", ""))
		if not verified.has(src):
			continue
		var kept: Dictionary = e.duplicate()
		kept["new_dests"] = verified[src].get("new_dests", [])
		out.append(kept)
	return out


## Deletes superseded .dstex artifacts for reverted entries whose migration verified.
## Only .dstex + .md5 under res://.godot/imported/, and never a current destination.
static func cleanup_reverted_artifacts(verified_entries: Array) -> Array[Dictionary]:
	var results: Array[Dictionary] = []
	var allowed_dir := _cleanup_key("res://.godot/imported")
	for e in verified_entries:
		if str(e.get("mode", "")) != "revert":
			continue
		var src_res := str(e.get("source", ""))
		var deleted: Array[String] = []
		var keep := {}
		for nd in e.get("new_dests", []):
			var nds := str(nd).strip_edges()
			if nds.is_empty():
				continue
			keep[_cleanup_key(nds)] = true
			var nd_md5 := _md5_sidecar_path(nds)
			if not nd_md5.is_empty():
				keep[_cleanup_key(nd_md5)] = true
		for od in e.get("old_dests", []):
			var ods := str(od).strip_edges()
			if ods.is_empty():
				continue
			var candidates: Array[String] = [ods]
			var md5 := _md5_sidecar_path(ods)
			if not md5.is_empty():
				candidates.append(md5)
			for cand in candidates:
				var abs_path := ProjectSettings.globalize_path(cand).replace("\\", "/")
				var low := abs_path.to_lower()
				if not low.begins_with(allowed_dir + "/") or low.contains(".."):
					continue
				if not (low.ends_with(".dstex") or low.ends_with(".md5")):
					continue
				if keep.has(low):
					continue
				if FileAccess.file_exists(abs_path) and DirAccess.remove_absolute(abs_path) == OK:
					deleted.append(cand)
		results.append({"source": src_res, "deleted": deleted})
	return results


## Deletes superseded .ctex artifacts for entries whose migration verified. Three guards:
## only a .ctex and the .md5 checksum beside it (never the live .dstex family), only inside
## res://.godot/imported/, and never a path that is still a current destination (new_dests).
static func cleanup_old_artifacts(verified_entries: Array) -> Array[Dictionary]:
	var results: Array[Dictionary] = []
	var allowed_dir := _cleanup_key("res://.godot/imported")

	for e in verified_entries:
		var src_res := str(e.get("source", ""))
		var deleted: Array[String] = []
		var old_dests: Array = e.get("old_dests", [])

		# Current destinations, normalised the same way as the candidates below. A kept artifact
		# also keeps the checksum beside it.
		var keep := {}
		for nd in e.get("new_dests", []):
			var nds := str(nd).strip_edges()
			if nds.is_empty():
				continue
			keep[_cleanup_key(nds)] = true
			var nd_md5 := _md5_sidecar_path(nds)
			if not nd_md5.is_empty():
				keep[_cleanup_key(nd_md5)] = true

		for od in old_dests:
			var ods := str(od).strip_edges()
			if ods.is_empty():
				continue
			# The .md5 sidecar goes through the same predicate as its main artifact.
			for cand in _cleanup_candidates(ods):
				var cand_s := str(cand)
				var abs_path := ProjectSettings.globalize_path(cand_s).replace("\\", "/")
				var low := abs_path.to_lower()
				if not low.begins_with(allowed_dir + "/") or low.contains(".."):
					continue
				if keep.has(low):
					continue
				if not _is_cleanup_artifact(low):
					continue
				if FileAccess.file_exists(abs_path) and DirAccess.remove_absolute(abs_path) == OK:
					deleted.append(cand_s)

		results.append({
			"source": src_res,
			"deleted": deleted,
		})

	return results


## Lower-cased absolute form used by every cleanup path comparison.
static func _cleanup_key(res_path: String) -> String:
	return ProjectSettings.globalize_path(res_path).replace("\\", "/").to_lower()


## The checksum sidecar Godot writes for an imported artifact: `<stem>.md5`, where the stem is
## the destination with its artifact extension removed (`foo-hash.ctex` pairs with `foo-hash.md5`,
## not `foo-hash.ctex.md5`). Returns "" when the destination has no extension.
static func _md5_sidecar_path(dest: String) -> String:
	var base := dest.get_file()
	if base.get_extension().is_empty():
		return ""
	return dest.get_base_dir().path_join(base.get_basename() + ".md5")


## The artifacts a superseded destination may delete: the destination and its checksum. Only a
## .ctex yields candidates - the live .dstex family never does, so cleanup cannot reach it.
static func _cleanup_candidates(dest: String) -> Array[String]:
	var out: Array[String] = []
	if not dest.to_lower().ends_with(".ctex"):
		return out
	out.append(dest)
	var md5 := _md5_sidecar_path(dest)
	if not md5.is_empty():
		out.append(md5)
	return out


## True when a lower-cased absolute path is an artifact cleanup may delete.
static func _is_cleanup_artifact(low_abs_path: String) -> bool:
	for suf in CLEANUP_SUFFIXES:
		if low_abs_path.ends_with(suf):
			return true
	return false


# ==============================================================================
# Rollback / Restore
# ==============================================================================

## Restores original .import files from a ZIP backup and deletes the created .dstex files.
## Caller triggers EditorFileSystem.reimport_files afterwards.
static func restore_from_zip(zip_res_path: String) -> Dictionary:
	if not ClassDB.class_exists("ZIPReader"):
		return {"ok": false, "error": "ZIP archive reading is not available in this Godot build (module_zip_enabled=no). Compile Godot with module_zip_enabled=yes."}
	var zip_abs_path := ProjectSettings.globalize_path(zip_res_path)
	var reader: RefCounted = ClassDB.instantiate("ZIPReader")
	if reader == null:
		return {"ok": false, "error": "Could not create a ZIPReader instance."}
	var err: Error = reader.open(zip_abs_path)
	if err != OK:
		return {"ok": false, "error": "Failed to open ZIP backup: %s" % error_string(err)}

	var manifest_raw: PackedByteArray = reader.read_file("manifest.json")
	if manifest_raw.is_empty():
		reader.close()
		return {"ok": false, "error": "Backup ZIP missing manifest.json"}

	var manifest = JSON.parse_string(manifest_raw.get_string_from_utf8())
	if not manifest is Dictionary or not manifest.has("entries"):
		reader.close()
		return {"ok": false, "error": "Invalid manifest.json in backup ZIP"}

	var reimport_sources: Array[String] = []
	var results: Array[Dictionary] = []
	var allowed_imported_dir := ProjectSettings.globalize_path("res://.godot/imported").replace("\\", "/").to_lower()

	for entry in manifest["entries"]:
		var src_res := str(entry.get("source", ""))
		var imp_res := _validate_restore_target(src_res, str(entry.get("import", src_res + ".import")))
		if imp_res.is_empty():
			results.append({
				"source": src_res,
				"status": "failed",
				"reason": "Rejected manifest entry: destination is not a project image .import sidecar",
			})
			continue
		var zip_entry := str(entry.get("zip_entry", ""))

		# A source that no longer exists cannot be proven unmodified: skip, never restore blind.
		if not FileAccess.file_exists(src_res):
			results.append({
				"source": src_res,
				"status": "skipped",
				"reason": "Source image missing since backup",
			})
			continue
		var cur_src := _read_bytes(src_res)
		if _sha256_bytes(cur_src) != str(entry.get("source_sha256", "")):
			results.append({"source": src_res, "status": "skipped", "reason": "Source image modified since backup"})
			continue

		var original_import_bytes: PackedByteArray = reader.read_file(zip_entry)
		if original_import_bytes.is_empty():
			results.append({"source": src_res, "status": "failed", "reason": "Failed to read %s from ZIP" % zip_entry})
			continue

		# The migrated sidecar is about to be replaced by the pre-migration copy; capture the
		# artifacts it produced first, otherwise the list below describes the restored .ctex world.
		var pre_restore_cp := _load_import(imp_res)
		var dests := _dest_list(pre_restore_cp)

		var write_err := _atomic_write_bytes(imp_res, original_import_bytes)
		if write_err != OK:
			results.append({"source": src_res, "status": "failed", "reason": "Failed to restore %s" % imp_res})
			continue

		# Clean up the .dstex artifacts the migrated sidecar produced, plus the checksum Godot
		# writes beside each one (`<stem>.md5`, not `<artifact>.dstex.md5`).
		for d in dests:
			var abs_d := ProjectSettings.globalize_path(d).replace("\\", "/")
			if abs_d.to_lower().ends_with(".dstex") and abs_d.to_lower().begins_with(allowed_imported_dir + "/") and not abs_d.contains(".."):
				if FileAccess.file_exists(abs_d):
					DirAccess.remove_absolute(abs_d)
				var d_md5 := _md5_sidecar_path(abs_d)
				if not d_md5.is_empty() and FileAccess.file_exists(d_md5):
					DirAccess.remove_absolute(d_md5)

		reimport_sources.append(src_res)
		results.append({"source": src_res, "status": "restored", "reason": "Restored original .import"})

	reader.close()

	return {
		"ok": true,
		"reimport_sources": reimport_sources,
		"results": results,
	}

