# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
class_name DSImportManifest
extends RefCounted

## Disk-only ledger of source files currently imported by the DirectStorage importer.
##
## The ledger is derived data: it lives under .godot, is rebuilt by a scan when missing,
## and is never needed by an exported build. All functions are static so they can be
## unit tested without an editor session.

const SCHEMA := 1
const MANIFEST_PATH := "res://.godot/dsgd/import_manifest.json"
const IMPORTER_NAME := "directstorage_texture"

const IMPORTER_SCRIPT = preload("uid://kqg57i3wmiw")
const CORE = preload("uid://cvb6d1b2tbht8")


static func _blank() -> Dictionary:
	return {"schema": SCHEMA, "entries": {}}


static func validate(data: Variant) -> bool:
	if not data is Dictionary:
		return false
	var dict := data as Dictionary
	if int(dict.get("schema", -1)) != SCHEMA:
		return false
	if not dict.has("entries") or not dict["entries"] is Dictionary:
		return false
	var entries := dict["entries"] as Dictionary
	for key in entries.keys():
		if not key is String or not CORE._is_canonical_res_path(key):
			return false
		var entry = entries[key]
		if not entry is Dictionary:
			return false
		if str((entry as Dictionary).get("uid", "")).is_empty():
			return false
		if not (entry as Dictionary).has("params") or not (entry as Dictionary)["params"] is Dictionary:
			return false
	return true


static func load_manifest(path: String = MANIFEST_PATH) -> Dictionary:
	var result := {"ok": false, "reason": "missing", "data": _blank()}
	if not FileAccess.file_exists(path):
		return result
	var file := FileAccess.open(path, FileAccess.READ)
	if file == null:
		result.reason = "unreadable"
		return result
	var text := file.get_as_text()
	file.close()
	var parsed: Variant = JSON.parse_string(text)
	if not parsed is Dictionary:
		result.reason = "invalid_json"
		return result
	if not validate(parsed):
		result.reason = "invalid_schema"
		return result
	result.ok = true
	result.reason = ""
	result.data = parsed
	return result


static func save_manifest(data: Dictionary, path: String = MANIFEST_PATH) -> int:
	if not validate(data):
		return ERR_INVALID_PARAMETER
	var text := JSON.stringify(data, "\t")
	return CORE._atomic_write_bytes(path, text.to_utf8_buffer())


static func new_entry(uid: String, md5: String, format_version: int, params: Dictionary) -> Dictionary:
	return {
		"uid": uid,
		"source_md5": md5,
		"format_version": format_version,
		"importer": IMPORTER_NAME,
		"params": params.duplicate(true),
	}


static func record_entry(data: Dictionary, source: String, uid: String, md5: String, format_version: int, params: Dictionary) -> void:
	if not CORE._is_canonical_res_path(source) or uid.is_empty():
		return
	if not data.has("entries") or not data["entries"] is Dictionary:
		data["entries"] = {}
	(data["entries"] as Dictionary)[source] = new_entry(uid, md5, format_version, params)


static func untrack_entry(data: Dictionary, source: String) -> void:
	if data.has("entries") and data["entries"] is Dictionary:
		(data["entries"] as Dictionary).erase(source)


static func _coerce_option_value(value: Variant) -> Variant:
	if typeof(value) != TYPE_STRING:
		return value
	var text := str(value)
	if text == "true":
		return true
	if text == "false":
		return false
	if text.is_valid_int():
		return int(text)
	if text.is_valid_float():
		return float(text)
	return value


static func migrate_params(params: Dictionary, stored_version: int) -> Dictionary:
	var out := CORE.DS_DEFAULTS.duplicate()
	for key in params.keys():
		out[str(key)] = str(params[key])
	if stored_version < 5 and out.has("compression/source"):
		var legacy := int(out.get("compression/source", 1))
		out.erase("compression/source")
		var mapped := CORE._legacy_source_options(legacy)
		for key in mapped.keys():
			out[str(key)] = str(mapped[key])
	return out


static func prune(data: Dictionary, supported_extensions: PackedStringArray) -> Array[String]:
	var removed: Array[String] = []
	if not data.has("entries") or not data["entries"] is Dictionary:
		return removed
	var entries := data["entries"] as Dictionary
	for key in entries.keys():
		var source := String(key)
		var keep := (
			CORE._is_canonical_res_path(source)
			and FileAccess.file_exists(source)
			and supported_extensions.has(source.get_extension().to_lower())
		)
		if not keep:
			entries.erase(key)
			removed.append(source)
	return removed


static func build_restore_plan(data: Dictionary, supported_extensions: PackedStringArray) -> Dictionary:
	var victims: Array[Dictionary] = []
	var skipped: Array[String] = []
	if not data.has("entries") or not data["entries"] is Dictionary:
		return {"victims": victims, "skipped": skipped}
	var entries := data["entries"] as Dictionary
	for key in entries.keys():
		var source := String(key)
		if not supported_extensions.has(source.get_extension().to_lower()):
			skipped.append(source)
			continue
		var import_path := source + ".import"
		if not FileAccess.file_exists(import_path):
			skipped.append(source)
			continue
		var config := ConfigFile.new()
		if config.load(import_path) != OK:
			skipped.append(source)
			continue
		var entry = entries[key] as Dictionary
		var uid := str(config.get_value("remap", "uid", ""))
		if uid.is_empty() or uid != str(entry.get("uid", "")):
			skipped.append(source)
			continue
		if FileAccess.get_md5(source) != str(entry.get("source_md5", "")):
			skipped.append(source)
			continue
		var importer := str(config.get_value("remap", "importer", ""))
		if importer == IMPORTER_NAME:
			continue
		victims.append({
			"source": source,
			"entry": entry.duplicate(true),
			"import_path": import_path,
			"current_importer": importer,
		})
	return {"victims": victims, "skipped": skipped}


static func rewrite_sidecar(victim: Dictionary) -> int:
	var import_path := str(victim.get("import_path", ""))
	var config := ConfigFile.new()
	if config.load(import_path) != OK:
		return ERR_CANT_OPEN
	var entry = victim.get("entry", {})
	if not entry is Dictionary:
		return ERR_INVALID_PARAMETER
	config.set_value("remap", "importer", IMPORTER_NAME)
	config.set_value("remap", "importer_version", IMPORTER_SCRIPT.FORMAT_VERSION)
	config.set_value("remap", "type", "Texture2D")
	if config.has_section_key("remap", "metadata"):
		config.erase_section_key("remap", "metadata")
	if config.has_section("params"):
		config.erase_section("params")
	var params := migrate_params((entry as Dictionary).get("params", {}), int((entry as Dictionary).get("format_version", 0)))
	for key in params.keys():
		config.set_value("params", str(key), _coerce_option_value(params[key]))
	var temp_path := import_path + ".tr.tmp"
	if config.save(temp_path) != OK:
		return ERR_FILE_CANT_WRITE
	var bytes := FileAccess.get_file_as_bytes(temp_path)
	DirAccess.remove_absolute(ProjectSettings.globalize_path(temp_path))
	return CORE._atomic_write_bytes(import_path, bytes)


static func apply_restore(victims: Array[Dictionary]) -> Dictionary:
	var reimport: Array[String] = []
	var failed: Array[Dictionary] = []
	for victim in victims:
		var source := str(victim.get("source", ""))
		var error: int = rewrite_sidecar(victim)
		if error != OK:
			failed.append({"source": source, "error": error_string(error)})
		else:
			reimport.append(source)
	return {"reimport": reimport, "failed": failed}


static func verify_restore(victims: Array[Dictionary]) -> Array[Dictionary]:
	var entries: Array[Dictionary] = []
	for victim in victims:
		entries.append({
			"source": str(victim.get("source", "")),
			"uid": str((victim.get("entry", {}) as Dictionary).get("uid", "")),
		})
	return CORE.verify_migration(entries)


static func collect_seed_candidates(excludes: Array = []) -> Array[Dictionary]:
	var candidates: Array[Dictionary] = []
	for candidate in CORE.scan(excludes):
		var entry := candidate as Dictionary
		if str(entry.get("importer", "")) != IMPORTER_NAME:
			continue
		candidates.append(entry)
	return candidates


static func record_seed_candidate(data: Dictionary, entry: Dictionary) -> void:
	var source := str(entry.get("source", ""))
	var uid := str(entry.get("uid", ""))
	var params: Dictionary = entry.get("mapped_params", {})
	if params.is_empty():
		var config := CORE._load_import(source + ".import")
		params = CORE._existing_ds_params(config)
	record_entry(
		data, source, uid,
		FileAccess.get_md5(source),
		IMPORTER_SCRIPT.FORMAT_VERSION,
		params
	)


static func seed_from_project(supported_extensions: PackedStringArray, excludes: Array = []) -> Dictionary:
	var data := _blank()
	for entry in collect_seed_candidates(excludes):
		record_seed_candidate(data, entry)
	return data
