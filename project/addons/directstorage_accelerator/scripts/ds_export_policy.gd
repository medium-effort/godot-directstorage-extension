# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends RefCounted

## Pure decision helpers for the DirectStorage exporter.
##
## Extracted from ds_export_plugin.gd so the shipping rules can be asserted in a
## plain headless test (project/headless_tests/test_export_policy.gd) without a
## Godot export run, the native extension, or an EditorExportPlugin context.
## No side effects: callers apply the result.

## Bundling is off: no archive is built and every payload stays in the PCK.
const OUTCOME_DISABLED: String = "disabled"
## Bundling is on but the preset does not request PCK encryption: the archive is
## written in plaintext and carries no key.
const OUTCOME_PLAINTEXT: String = "plaintext"
## PCK encryption was requested and the key file will land inside the encrypted
## region: the archive is written with a random per-export key.
const OUTCOME_PROTECTED: String = "protected"
## PCK encryption was requested but the key file cannot be delivered: the export
## fails closed, writing no archive and leaving no plaintext payload in the PCK.
const OUTCOME_FAILED: String = "failed"

## Leave the texture in the PCK (intended CPU fallback, or nothing was skipped).
const ACTION_PACK: String = "pack"
## Remove the texture from the PCK: the archive is its only copy.
const ACTION_SKIP: String = "skip"
## Add the texture to the archive.
const ACTION_ADD: String = "add"
## Delete the archive and the staging file: nothing is salvageable.
const ACTION_DELETE: String = "delete"
## Deploy the partial archive: skipped textures exist nowhere else.
const ACTION_SALVAGE: String = "salvage"

## Files the exported game needs beside its executable to reach DirectStorage.
## Godot deploys them from the `.gdextension` `[dependencies]` section, flat in
## the export root (an empty target path).
const RUNTIME_DEPENDENCY_DLLS: PackedStringArray = ["dstorage.dll", "dstoragecore.dll"]


## Whether the shipped game must expect an archive beside the executable.
##
## `project.binary` is written before the archive is finalized, so the claim is
## based on what was actually removed from the PCK: if any payload was skipped,
## the game can only load it from the archive. Zero skips means the PCK is
## self-sufficient, even when a filter removed every texture.
static func resolve_bundle_effective(p_bundle_enabled: bool, p_skipped_payload_count: int) -> bool:
	return p_bundle_enabled and p_skipped_payload_count > 0


## Resolves the .dstex a resource path stands for, or "" when it is not a
## DirectStorage payload. Godot stores the resolved artifact in `path` OR in
## the first matching `path.<feature>` key (VRAM-compressed sidecars are often
## variant-only), so every remap destination key must be considered; prefer an
## existing .dstex, then fall back to any existing destination for importers
## that do not write .dstex themselves.
static func resolve_dstex_path(p_path: String) -> String:
	if p_path.ends_with(".dstex"):
		return p_path if FileAccess.file_exists(p_path) else ""
	var import_path := p_path + ".import"
	if not FileAccess.file_exists(import_path):
		return ""
	var config := ConfigFile.new()
	if config.load(import_path) != OK:
		return ""
	var importer: String = config.get_value("remap", "importer", "")
	var candidates: Array[String] = []
	for k in config.get_section_keys("remap"):
		var key := str(k)
		if key != "path" and not key.begins_with("path."):
			continue
		var candidate := str(config.get_value("remap", k, "")).strip_edges()
		if not candidate.is_empty() and not candidates.has(candidate):
			candidates.append(candidate)
	var remap_path := ""
	for candidate in candidates:
		if candidate.ends_with(".dstex") and FileAccess.file_exists(candidate):
			remap_path = candidate
			break
	if remap_path.is_empty():
		for candidate in candidates:
			if FileAccess.file_exists(candidate):
				remap_path = candidate
				break
	if importer != "directstorage_texture" and not remap_path.ends_with(".dstex"):
		return ""
	return remap_path


## What to do with one texture payload.
##
## `p_archive_available` is false when the DSPkg object is gone (creation failed,
## or a previous add aborted). A protected build must then keep the payload out
## of the PCK; a plaintext build keeps it so CPU mode still works. The failed
## outcome never adds anything: it exists to fail closed.
static func resolve_file_action(p_outcome: String, p_archive_failed: bool, p_archive_available: bool) -> String:
	if p_outcome == OUTCOME_DISABLED:
		return ACTION_PACK
	if p_outcome == OUTCOME_FAILED:
		return ACTION_SKIP
	if p_archive_failed or not p_archive_available:
		return ACTION_SKIP if p_outcome == OUTCOME_PROTECTED else ACTION_PACK
	return ACTION_ADD


## What to do with the archive after a failed export.
##
## Delete when a protected build must fail loudly, when the gate itself failed,
## or when no texture was skipped yet (the PCK still holds every texture).
## Salvage only when payloads already removed from the PCK exist nowhere else.
static func resolve_failure_action(p_outcome: String, p_archive_entry_count: int) -> String:
	if p_outcome == OUTCOME_PROTECTED or p_outcome == OUTCOME_FAILED or p_archive_entry_count == 0:
		return ACTION_DELETE
	return ACTION_SALVAGE


## Names from `p_names` that the installed runtime directory does not provide.
##
## Both runtime DLLs come from the same package and are loaded as a pair: either
## one alone fails `LoadLibraryExW`, so a half install is not a usable runtime.
## Callers use this to decide whether the runtime counts as installed, which is
## why a missing file here must not be reported as present. `p_source_dir` is a
## filesystem path.
static func missing_runtime_dependencies(p_source_dir: String, p_names: PackedStringArray = RUNTIME_DEPENDENCY_DLLS) -> PackedStringArray:
	var missing: PackedStringArray = []
	for file_name in p_names:
		if p_source_dir.is_empty() or not FileAccess.file_exists(p_source_dir.path_join(file_name)):
			missing.append(file_name)
	return missing


## Copies the runtime DLLs an export is missing from the installed runtime into
## the export directory.
##
## Godot copies the `.gdextension` `[dependencies]` entries as shared objects
## before `_export_end()` runs, so a file still absent in the export directory at
## that point was never declared for the exported target. That is the case for a
## manifest shipped through a channel that cannot bundle Microsoft's
## redistributables: it has no `[dependencies]` section at all. Testing the
## export directory keeps the decision independent of which manifest variant is
## installed and of the engine's per-tag feature matching.
##
## A file already present is never rewritten: the engine's copy may be
## code-signed, and replacing it with the unsigned source would drop that
## signature. `p_source_dir` and `p_target_dir` are filesystem paths.
##
## Returns a dictionary with:
##   "copied"  - PackedStringArray of names written from the source,
##   "present" - PackedStringArray of names the engine already deployed,
##   "missing" - PackedStringArray of names with no source file to copy,
##   "failed"  - Dictionary of name -> Error for copies that failed.
static func deploy_runtime_dependencies(p_source_dir: String, p_target_dir: String, p_names: PackedStringArray = RUNTIME_DEPENDENCY_DLLS) -> Dictionary:
	var copied: PackedStringArray = []
	var present: PackedStringArray = []
	var missing: PackedStringArray = []
	var failed: Dictionary = {}
	if not p_source_dir.is_empty() and not p_target_dir.is_empty() and DirAccess.dir_exists_absolute(p_target_dir):
		for file_name in p_names:
			var target := p_target_dir.path_join(file_name)
			if FileAccess.file_exists(target):
				present.append(file_name)
				continue
			var source := p_source_dir.path_join(file_name)
			if not FileAccess.file_exists(source):
				missing.append(file_name)
				continue
			var err := DirAccess.copy_absolute(source, target)
			if err == OK:
				copied.append(file_name)
			else:
				failed[file_name] = err
	return {"copied": copied, "present": present, "missing": missing, "failed": failed}
