# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends Node

## Notify-only update checker for the dsgd addon.
##
## Checks both the Godot Asset Store API and GitHub Releases, then picks the
## newest stable version (preferring Asset Store on a tie). Never downloads,
## extracts, or replaces addon files.

signal check_completed(result: Dictionary)

const LOG_PREFIX: String = "[dsgd Extension] "
const PLUGIN_CFG_PATH: String = "res://addons/directstorage_accelerator/plugin.cfg"
const ASSET_STORE_RELEASES_URL: String = "https://store.godotengine.org/api/v1/releases/mediumeffort/dsgd/?stable_only=true"
const ASSET_STORE_PAGE_URL: String = "https://store.godotengine.org/asset/mediumeffort/dsgd/"
const GITHUB_RELEASES_LATEST_URL: String = "https://api.github.com/repos/medium-effort/godot-directstorage-extension/releases/latest"
const GITHUB_RELEASES_PAGE_PREFIX: String = "https://github.com/medium-effort/godot-directstorage-extension/"

const AUTO_CHECK_SETTING: String = "dsgd/updates/check_on_startup"
const LEGACY_LAST_CHECK_SETTING: String = "dsgd/updates/last_check_unix"
const LEGACY_SKIPPED_VERSION_SETTING: String = "dsgd/updates/skipped_version"
const STATE_CACHE_FILENAME: String = "dsgd_update_checker.json"

const AUTO_CHECK_INTERVAL_SEC: int = 86400
const REQUEST_TIMEOUT_SEC: float = 8.0
const MAX_REDIRECTS: int = 4
const MAX_NOTES_LENGTH: int = 600
const USER_AGENT_HEADER: String = "User-Agent: dsgd-godot-addon-update-checker"

var _http: HTTPRequest = null
var _checking: bool = false
var _force_manual: bool = false
var _current_version: String = ""
var _stage: String = ""
var _asset_store_result: Dictionary = {}
var _github_result: Dictionary = {}


func _exit_tree() -> void:
	cancel()


func is_checking() -> bool:
	return _checking


func cancel() -> void:
	_checking = false
	_stage = ""
	if is_instance_valid(_http):
		_http.cancel_request()
		_http.queue_free()
	_http = null


## Starts an asynchronous notify-only update check against both the Godot
## Asset Store and GitHub Releases. Emits check_completed(result) once both
## requests finish and picks the newest stable version.
func check_for_updates(force_manual: bool = false) -> void:
	if _checking:
		return
	_checking = true
	_force_manual = force_manual
	_current_version = get_current_version()
	_asset_store_result = {}
	_github_result = {}
	_start_request("asset_store", ASSET_STORE_RELEASES_URL, PackedStringArray([
		"Accept: application/json",
		USER_AGENT_HEADER,
	]))


func _start_request(stage: String, url: String, headers: PackedStringArray) -> void:
	if is_instance_valid(_http):
		_http.queue_free()
	_stage = stage
	_http = HTTPRequest.new()
	_http.use_threads = true
	_http.max_redirects = MAX_REDIRECTS
	_http.timeout = REQUEST_TIMEOUT_SEC
	_http.request_completed.connect(_on_request_completed.bind(stage), CONNECT_ONE_SHOT)
	add_child(_http)
	var err := _http.request(url, headers, HTTPClient.METHOD_GET)
	if err != OK:
		_http.queue_free()
		_http = null
		_handle_stage_failure(stage, "Could not start request: %s" % error_string(err))


func _on_request_completed(result: int, response_code: int, _headers: PackedStringArray, body: PackedByteArray, stage: String) -> void:
	if not _checking or stage != _stage:
		return
	if is_instance_valid(_http):
		_http.queue_free()
	_http = null

	if result != HTTPRequest.RESULT_SUCCESS:
		_handle_stage_failure(stage, _http_result_message(result))
		return
	if response_code < 200 or response_code >= 300:
		_handle_stage_failure(stage, "HTTP %d" % response_code)
		return

	var text := body.get_string_from_utf8()
	var parsed: Dictionary = parse_asset_store_releases(text) if stage == "asset_store" else parse_github_release(text)
	if not bool(parsed.get("ok", false)):
		_handle_stage_result(stage, parsed)
		return

	_handle_stage_result(stage, parsed)


func _handle_stage_failure(stage: String, error_message: String) -> void:
	_handle_stage_result(stage, {"ok": false, "error": error_message})


func _handle_stage_result(stage: String, res: Dictionary) -> void:
	if stage == "asset_store":
		_asset_store_result = res
		_start_request("github", GITHUB_RELEASES_LATEST_URL, PackedStringArray([
			"Accept: application/vnd.github+json",
			USER_AGENT_HEADER,
		]))
		return

	_github_result = res
	var best: Dictionary = pick_best_release(_asset_store_result, _github_result)
	if not bool(best.get("ok", false)):
		_checking = false
		_stage = ""
		set_last_check_unix(int(Time.get_unix_time_from_system()))
		check_completed.emit({
			"ok": false,
			"source": "",
			"current_version": _current_version,
			"latest_version": "",
			"update_available": false,
			"skipped": false,
			"release_url": ASSET_STORE_PAGE_URL,
			"notes": "",
			"error": String(best.get("error", "Unknown error")),
			"asset_store": _asset_store_result.duplicate(),
			"github": _github_result.duplicate(),
		})
		return

	_finish_success(String(best.get("source", "")), best)


## Picks the newest stable release across Asset Store and GitHub.
## On equal versions, prefers Asset Store.
static func pick_best_release(asset_store_res: Dictionary, github_res: Dictionary) -> Dictionary:
	var store_ok := bool(asset_store_res.get("ok", false))
	var gh_ok := bool(github_res.get("ok", false))
	if not store_ok and not gh_ok:
		var errs := PackedStringArray()
		var store_err := String(asset_store_res.get("error", ""))
		var gh_err := String(github_res.get("error", ""))
		if not store_err.is_empty():
			errs.append("Asset Store: %s" % store_err)
		if not gh_err.is_empty():
			errs.append("GitHub: %s" % gh_err)
		return {"ok": false, "source": "", "error": "; ".join(errs) if not errs.is_empty() else "Both sources failed"}
	if store_ok and not gh_ok:
		var out := asset_store_res.duplicate()
		out["source"] = "asset_store"
		return out
	if gh_ok and not store_ok:
		var out := github_res.duplicate()
		out["source"] = "github"
		return out
	var store_ver := String(asset_store_res.get("version", ""))
	var gh_ver := String(github_res.get("version", ""))
	if compare_versions(store_ver, gh_ver) < 0:
		var out := github_res.duplicate()
		out["source"] = "github"
		return out
	var out := asset_store_res.duplicate()
	out["source"] = "asset_store"
	return out


func _finish_success(source: String, parsed: Dictionary) -> void:
	_checking = false
	_stage = ""
	set_last_check_unix(int(Time.get_unix_time_from_system()))

	var latest_version := String(parsed.get("version", ""))
	var release_url := String(parsed.get("release_url", ""))
	if not is_allowed_release_url(release_url):
		release_url = ASSET_STORE_PAGE_URL
	var available := is_newer_version(_current_version, latest_version)
	var skipped_version := get_skipped_version()
	var skipped := (not _force_manual) and available and (not skipped_version.is_empty()) and (normalize_version(skipped_version) == normalize_version(latest_version))

	check_completed.emit({
		"ok": true,
		"source": source,
		"current_version": _current_version,
		"latest_version": latest_version,
		"update_available": available,
		"skipped": skipped,
		"release_url": release_url,
		"notes": String(parsed.get("notes", "")),
		"error": "",
		"asset_store": _asset_store_result.duplicate(),
		"github": _github_result.duplicate(),
	})


static func _http_result_message(result: int) -> String:
	match result:
		HTTPRequest.RESULT_CANT_CONNECT:
			return "Could not connect"
		HTTPRequest.RESULT_CANT_RESOLVE:
			return "Could not resolve host"
		HTTPRequest.RESULT_CONNECTION_ERROR:
			return "Connection error"
		HTTPRequest.RESULT_TLS_HANDSHAKE_ERROR:
			return "TLS handshake failed"
		HTTPRequest.RESULT_TIMEOUT:
			return "Request timed out"
		HTTPRequest.RESULT_REDIRECT_LIMIT_REACHED:
			return "Too many redirects"
		_:
			return "Request failed (%d)" % result


static func get_current_version(cfg_path: String = PLUGIN_CFG_PATH) -> String:
	var cfg := ConfigFile.new()
	if cfg.load(cfg_path) != OK:
		return ""
	return normalize_version(String(cfg.get_value("plugin", "version", "")))


static func normalize_version(raw: String) -> String:
	var trimmed := raw.strip_edges()
	if trimmed.begins_with("v") or trimmed.begins_with("V"):
		trimmed = trimmed.substr(1)
	return trimmed.strip_edges()


static func parse_semver(raw: String) -> Dictionary:
	var norm := normalize_version(raw)
	if norm.is_empty():
		return {"valid": false, "major": 0, "minor": 0, "patch": 0, "prerelease": ""}
	var plus_idx := norm.find("+")
	if plus_idx != -1:
		norm = norm.substr(0, plus_idx)
	var prerelease := ""
	var dash_idx := norm.find("-")
	if dash_idx != -1:
		prerelease = norm.substr(dash_idx + 1).strip_edges()
		norm = norm.substr(0, dash_idx)
	var parts := norm.split(".")
	if parts.size() < 2 or parts.size() > 3:
		return {"valid": false, "major": 0, "minor": 0, "patch": 0, "prerelease": ""}
	for p in parts:
		if not p.is_valid_int() or int(p) < 0:
			return {"valid": false, "major": 0, "minor": 0, "patch": 0, "prerelease": ""}
	return {
		"valid": true,
		"major": int(parts[0]),
		"minor": int(parts[1]),
		"patch": int(parts[2]) if parts.size() == 3 else 0,
		"prerelease": prerelease,
	}


## Returns -1 if a < b, 0 if equal, 1 if a > b.
static func compare_versions(a: String, b: String) -> int:
	var pa := parse_semver(a)
	var pb := parse_semver(b)
	if not bool(pa["valid"]) or not bool(pb["valid"]):
		return 0
	for key in ["major", "minor", "patch"]:
		var va := int(pa[key])
		var vb := int(pb[key])
		if va < vb:
			return -1
		if va > vb:
			return 1
	var pre_a := String(pa["prerelease"])
	var pre_b := String(pb["prerelease"])
	if pre_a == pre_b:
		return 0
	if pre_a.is_empty():
		return 1
	if pre_b.is_empty():
		return -1
	if pre_a < pre_b:
		return -1
	return 1


static func is_newer_version(current: String, candidate: String) -> bool:
	var pc := parse_semver(current)
	var pn := parse_semver(candidate)
	if not bool(pc["valid"]) or not bool(pn["valid"]):
		return false
	return compare_versions(current, candidate) < 0


static func is_allowed_release_url(url: String) -> bool:
	return url.begins_with(ASSET_STORE_PAGE_URL) or url.begins_with(GITHUB_RELEASES_PAGE_PREFIX)


static func truncate_notes(raw: String, max_len: int = MAX_NOTES_LENGTH) -> String:
	var trimmed := raw.strip_edges()
	if max_len <= 0 or trimmed.length() <= max_len:
		return trimmed
	return trimmed.substr(0, max_len).strip_edges() + "..."


static func should_auto_check(enabled: bool, last_check_unix: int, now_unix: int, interval_sec: int = AUTO_CHECK_INTERVAL_SEC) -> bool:
	if not enabled:
		return false
	if last_check_unix <= 0:
		return true
	return (now_unix - last_check_unix) >= interval_sec


static func parse_asset_store_releases(body_text: String) -> Dictionary:
	var json := JSON.new()
	if json.parse(body_text) != OK:
		return {"ok": false, "error": "Unexpected Asset Store JSON payload"}
	var parsed: Variant = json.data
	var items: Array = []
	if typeof(parsed) == TYPE_ARRAY:
		items = parsed as Array
	elif typeof(parsed) == TYPE_DICTIONARY:
		var dict := parsed as Dictionary
		for key in ["releases", "results", "data", "items"]:
			if dict.has(key) and typeof(dict[key]) == TYPE_ARRAY:
				items = dict[key] as Array
				break
	else:
		return {"ok": false, "error": "Unexpected Asset Store JSON payload"}

	var best_version := ""
	var best_notes := ""
	for entry in items:
		if typeof(entry) != TYPE_DICTIONARY:
			continue
		var rel := entry as Dictionary
		if rel.has("stable") and not bool(rel["stable"]):
			continue
		var raw_ver := String(rel.get("version", ""))
		if raw_ver.is_empty():
			raw_ver = String(rel.get("version_string", ""))
		if raw_ver.is_empty():
			raw_ver = String(rel.get("tag_name", ""))
		var norm := normalize_version(raw_ver)
		if not bool(parse_semver(norm)["valid"]):
			continue
		if best_version.is_empty() or compare_versions(best_version, norm) < 0:
			best_version = norm
			var raw_notes := String(rel.get("changes_bbcode", ""))
			if raw_notes.is_empty():
				raw_notes = String(rel.get("changelog", ""))
			if raw_notes.is_empty():
				raw_notes = String(rel.get("notes", ""))
			best_notes = truncate_notes(_strip_bbcode(raw_notes))

	if best_version.is_empty():
		return {"ok": false, "error": "No stable release found on Asset Store"}

	return {
		"ok": true,
		"version": best_version,
		"release_url": ASSET_STORE_PAGE_URL,
		"notes": best_notes,
		"error": "",
	}


static func _strip_bbcode(raw: String) -> String:
	var re := RegEx.new()
	if re.compile("\\[/?[a-zA-Z][^\\]]*\\]") != OK:
		return raw
	return re.sub(raw, "", true)


static func parse_github_release(body_text: String) -> Dictionary:
	var json := JSON.new()
	if json.parse(body_text) != OK:
		return {"ok": false, "error": "Unexpected GitHub JSON payload"}
	var parsed: Variant = json.data
	if typeof(parsed) != TYPE_DICTIONARY:
		return {"ok": false, "error": "Unexpected GitHub JSON payload"}
	var rel := parsed as Dictionary
	if bool(rel.get("draft", false)) or bool(rel.get("prerelease", false)):
		return {"ok": false, "error": "Latest GitHub release is not stable"}
	var norm := normalize_version(String(rel.get("tag_name", "")))
	if not bool(parse_semver(norm)["valid"]):
		return {"ok": false, "error": "Missing or invalid GitHub tag_name"}
	var url := String(rel.get("html_url", ""))
	if not is_allowed_release_url(url):
		return {"ok": false, "error": "Untrusted GitHub release URL"}
	return {
		"ok": true,
		"version": norm,
		"release_url": url,
		"notes": truncate_notes(String(rel.get("body", ""))),
		"error": "",
	}


static func _get_editor_settings() -> EditorSettings:
	if not Engine.is_editor_hint():
		return null
	return EditorInterface.get_editor_settings()


static func _get_state_cache_path() -> String:
	if not Engine.is_editor_hint():
		return ""
	var paths := EditorInterface.get_editor_paths()
	if paths == null:
		return ""
	return paths.get_cache_dir().path_join(STATE_CACHE_FILENAME)


static func _load_state() -> Dictionary:
	var cache_path := _get_state_cache_path()
	if cache_path.is_empty() or not FileAccess.file_exists(cache_path):
		return {}
	var json := JSON.new()
	if json.parse(FileAccess.get_file_as_string(cache_path)) != OK:
		return {}
	return json.data as Dictionary if typeof(json.data) == TYPE_DICTIONARY else {}


static func _save_state(state: Dictionary) -> void:
	var cache_path := _get_state_cache_path()
	if cache_path.is_empty():
		return
	var file := FileAccess.open(cache_path, FileAccess.WRITE)
	if file == null:
		return
	file.store_string(JSON.stringify(state))


## Removes old bookkeeping keys from EditorSettings so only check_on_startup
## appears under Editor Settings > Dsgd > Updates.
static func _erase_legacy_editor_settings() -> void:
	var settings := _get_editor_settings()
	if settings == null:
		return
	for key in [LEGACY_LAST_CHECK_SETTING, LEGACY_SKIPPED_VERSION_SETTING]:
		if settings.has_setting(key):
			settings.erase(key)


static func is_auto_check_enabled() -> bool:
	_erase_legacy_editor_settings()
	var settings := _get_editor_settings()
	if settings == null or not settings.has_setting(AUTO_CHECK_SETTING):
		return false
	return bool(settings.get_setting(AUTO_CHECK_SETTING))


static func set_auto_check_enabled(enabled: bool) -> void:
	_erase_legacy_editor_settings()
	var settings := _get_editor_settings()
	if settings == null:
		return
	settings.set_setting(AUTO_CHECK_SETTING, enabled)


static func get_last_check_unix() -> int:
	_erase_legacy_editor_settings()
	return int(_load_state().get("last_check_unix", 0))


static func set_last_check_unix(unix: int) -> void:
	_erase_legacy_editor_settings()
	var state := _load_state()
	state["last_check_unix"] = unix
	_save_state(state)


static func get_skipped_version() -> String:
	_erase_legacy_editor_settings()
	return normalize_version(String(_load_state().get("skipped_version", "")))


static func set_skipped_version(version: String) -> void:
	_erase_legacy_editor_settings()
	var state := _load_state()
	state["skipped_version"] = normalize_version(version)
	_save_state(state)
