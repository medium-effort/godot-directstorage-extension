# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends GutTest

const CHECKER = preload("uid://bymj2q6myvs3")


func test_normalize_and_parse_semver() -> void:
	assert_eq(CHECKER.normalize_version(" v1.2.3 "), "1.2.3")
	assert_eq(CHECKER.normalize_version("V2.0.1-rc1"), "2.0.1-rc1")

	var p: Dictionary = CHECKER.parse_semver("v1.10.2-beta.1+build.9")
	assert_true(bool(p["valid"]))
	assert_eq(int(p["major"]), 1)
	assert_eq(int(p["minor"]), 10)
	assert_eq(int(p["patch"]), 2)
	assert_eq(String(p["prerelease"]), "beta.1")

	var two_part: Dictionary = CHECKER.parse_semver("1.4")
	assert_true(bool(two_part["valid"]))
	assert_eq(int(two_part["patch"]), 0)

	assert_false(bool(CHECKER.parse_semver("")["valid"]))
	assert_false(bool(CHECKER.parse_semver("not-a-version")["valid"]))
	assert_false(bool(CHECKER.parse_semver("1.2.3.4")["valid"]))


func test_compare_and_is_newer_version() -> void:
	assert_eq(CHECKER.compare_versions("1.1.0", "1.1.0"), 0)
	assert_eq(CHECKER.compare_versions("1.1.0", "1.2.0"), -1)
	assert_eq(CHECKER.compare_versions("1.10.0", "1.2.0"), 1)
	assert_eq(CHECKER.compare_versions("1.2.0-rc1", "1.2.0"), -1)
	assert_eq(CHECKER.compare_versions("1.2.0", "1.2.0-rc1"), 1)

	assert_true(CHECKER.is_newer_version("1.1.0", "v1.1.1"))
	assert_false(CHECKER.is_newer_version("1.2.0", "1.1.9"))
	assert_false(CHECKER.is_newer_version("1.2.0", "1.2.0-rc1"))
	assert_false(CHECKER.is_newer_version("invalid", "2.0.0"))


func test_parse_asset_store_releases_picks_highest_stable() -> void:
	var payload := JSON.stringify([
		{"version": "v1.0.0", "stable": true, "changes_bbcode": "[b]Initial[/b]"},
		{"version": "v2.0.0-alpha1", "stable": false, "changes_bbcode": "Unstable"},
		{"version": "v1.2.0", "stable": true, "changes_bbcode": "[b]Latest stable[/b]", "min_godot_version": "4.7.2", "max_godot_version": "4.8.99"},
	])
	var res: Dictionary = CHECKER.parse_asset_store_releases(payload)
	assert_true(bool(res["ok"]))
	assert_eq(String(res["version"]), "1.2.0")
	assert_eq(String(res["release_url"]), CHECKER.ASSET_STORE_PAGE_URL)
	assert_eq(String(res["notes"]), "Latest stable")


func test_parse_asset_store_releases_supports_wrapped_dict() -> void:
	var payload := JSON.stringify({
		"releases": [
			{"version_string": "v1.3.0", "stable": true, "changelog": "Wrapped"},
		]
	})
	var res: Dictionary = CHECKER.parse_asset_store_releases(payload)
	assert_true(bool(res["ok"]))
	assert_eq(String(res["version"]), "1.3.0")
	assert_eq(String(res["notes"]), "Wrapped")


func test_parse_asset_store_releases_rejects_bad_or_empty() -> void:
	assert_false(bool(CHECKER.parse_asset_store_releases("{bad")["ok"]))
	assert_false(bool(CHECKER.parse_asset_store_releases("[]")["ok"]))


func test_parse_github_release() -> void:
	var ok_payload := JSON.stringify({
		"tag_name": "v1.4.0",
		"html_url": "https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.4.0",
		"body": "Release notes",
		"draft": false,
		"prerelease": false,
	})
	var res: Dictionary = CHECKER.parse_github_release(ok_payload)
	assert_true(bool(res["ok"]))
	assert_eq(String(res["version"]), "1.4.0")
	assert_eq(String(res["notes"]), "Release notes")

	var prerelease := JSON.stringify({
		"tag_name": "v1.5.0-rc1",
		"html_url": "https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.5.0-rc1",
		"prerelease": true,
	})
	assert_false(bool(CHECKER.parse_github_release(prerelease)["ok"]))

	var untrusted := JSON.stringify({
		"tag_name": "v9.9.9",
		"html_url": "https://example.com/evil",
		"draft": false,
		"prerelease": false,
	})
	assert_false(bool(CHECKER.parse_github_release(untrusted)["ok"]))


func test_is_allowed_release_url() -> void:
	assert_true(CHECKER.is_allowed_release_url("https://store.godotengine.org/asset/mediumeffort/dsgd/"))
	assert_true(CHECKER.is_allowed_release_url("https://github.com/medium-effort/godot-directstorage-extension/releases/tag/v1.2.0"))
	assert_false(CHECKER.is_allowed_release_url("https://example.com/asset"))
	assert_false(CHECKER.is_allowed_release_url("http://store.godotengine.org/asset/mediumeffort/dsgd/"))


func test_should_auto_check() -> void:
	assert_false(CHECKER.should_auto_check(false, 0, 100000))
	assert_true(CHECKER.should_auto_check(true, 0, 100000))
	assert_false(CHECKER.should_auto_check(true, 1000, 1000 + 3600, 86400))
	assert_true(CHECKER.should_auto_check(true, 1000, 1000 + 86400, 86400))


func test_truncate_notes() -> void:
	assert_eq(CHECKER.truncate_notes("  short  ", 20), "short")
	assert_eq(CHECKER.truncate_notes("abcdefghij", 5), "abcde...")


func test_pick_best_release() -> void:
	var store_11 := {"ok": true, "version": "1.1.0", "release_url": CHECKER.ASSET_STORE_PAGE_URL, "notes": "store"}
	var store_12 := {"ok": true, "version": "1.2.0", "release_url": CHECKER.ASSET_STORE_PAGE_URL, "notes": "store"}
	var gh_11 := {"ok": true, "version": "1.1.0", "release_url": CHECKER.GITHUB_RELEASES_PAGE_PREFIX + "releases/tag/v1.1.0", "notes": "gh"}
	var gh_13 := {"ok": true, "version": "1.3.0", "release_url": CHECKER.GITHUB_RELEASES_PAGE_PREFIX + "releases/tag/v1.3.0", "notes": "gh"}
	var err_store := {"ok": false, "error": "HTTP 404"}
	var err_gh := {"ok": false, "error": "timeout"}

	var tie: Dictionary = CHECKER.pick_best_release(store_11, gh_11)
	assert_true(bool(tie["ok"]))
	assert_eq(String(tie["source"]), "asset_store")

	var gh_newer: Dictionary = CHECKER.pick_best_release(store_11, gh_13)
	assert_true(bool(gh_newer["ok"]))
	assert_eq(String(gh_newer["source"]), "github")
	assert_eq(String(gh_newer["version"]), "1.3.0")

	var store_newer: Dictionary = CHECKER.pick_best_release(store_12, gh_11)
	assert_true(bool(store_newer["ok"]))
	assert_eq(String(store_newer["source"]), "asset_store")
	assert_eq(String(store_newer["version"]), "1.2.0")

	var only_gh: Dictionary = CHECKER.pick_best_release(err_store, gh_13)
	assert_true(bool(only_gh["ok"]))
	assert_eq(String(only_gh["source"]), "github")

	var only_store: Dictionary = CHECKER.pick_best_release(store_12, err_gh)
	assert_true(bool(only_store["ok"]))
	assert_eq(String(only_store["source"]), "asset_store")

	var both_fail: Dictionary = CHECKER.pick_best_release(err_store, err_gh)
	assert_false(bool(both_fail["ok"]))
	assert_true(String(both_fail["error"]).contains("Asset Store: HTTP 404"))
	assert_true(String(both_fail["error"]).contains("GitHub: timeout"))
