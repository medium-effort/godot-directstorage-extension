# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
class_name DSNormalMapDetector
extends RefCounted

## Heuristics for detecting normal maps in projects using Godot's "Detect"
## normal_map setting. Pure static helpers: no UI, no sidecar rewriting.
##
## Evidence tiers (strongest first):
## 1. confirmed: a material/resource references the texture as normal_texture,
##    or a .gltf/.glb material's normalTexture resolves to the file.
## 2. likely: the filename matches a normal-map token and the decoded pixels
##    pass tangent-space normal-map statistics.
## 3. name_only: the filename matches but the image could not be analyzed;
##    callers must surface this as needing manual review.

const NORMAL_NAME_TOKENS := ["normal", "normals", "normalmap", "nrm", "nrml"]
const ADDON_TREE := "addons/directstorage_accelerator"
const SKIP_DIRS := [".godot", ".git", ".migration_backup", ".dsgd_migration_backup"]
const TEXT_REF_EXTS := ["tres", "material", "tscn"]
const GLTF_EXTS := ["gltf", "glb"]
const SIBLING_SUFFIXES := ["_normal", "-normal", ".normal", "_nrm", "-nrm", "_nrml", "-nrml"]
const SIBLING_TAILS := [
	"_albedo", "_basecolor", "_base_color", "_diffuse", "_color", "_col",
	"-albedo", "-basecolor", "-diffuse", "-color",
]
const SIBLING_EXTS := ["png", "jpg", "jpeg", "webp", "tga"]

const CONFIDENCE_CONFIRMED := "confirmed"
const CONFIDENCE_LIKELY := "likely"
const CONFIDENCE_NAME_ONLY := "name_only"

const MAX_SAMPLES := 2048


## True when the filename's stem contains a normal-map token separated by
## a non-alphanumeric boundary (for example "rock_normal", "wall-nrm").
static func is_probable_normal_map_name(src_res: String) -> bool:
	var base := src_res.get_file().get_basename().to_lower()
	for sep in ["-", ".", "_", " "]:
		base = base.replace(sep, " ")
	for token in base.split(" ", false):
		if token in NORMAL_NAME_TOKENS:
			return true
	return false


## Builds a project-wide index of exact normal-map references in text
## resources and glTF/GLB materials. Result:
## {"normal_refs": { "res://path.png": ["material: res://...", ...] }}
static func build_project_index(excludes: Array = []) -> Dictionary:
	var out := {"normal_refs": {}}
	_walk_index("res://", excludes, out)
	return out


static func _walk_index(dir_res: String, excludes: Array, out: Dictionary) -> void:
	var rel := dir_res.trim_prefix("res://").trim_prefix("/").trim_prefix("\\")
	if rel != "" and _should_skip_dir(rel, excludes):
		return
	if FileAccess.file_exists(dir_res.path_join(".gdignore")):
		return
	var da := DirAccess.open(dir_res)
	if da == null:
		return
	for d in da.get_directories():
		_walk_index(dir_res.path_join(d), excludes, out)
	for fn in da.get_files():
		var ext := fn.get_extension().to_lower()
		var res_path := dir_res.path_join(fn)
		if ext in TEXT_REF_EXTS:
			_scan_text_normal_refs(res_path, out)
		elif ext in GLTF_EXTS:
			_scan_gltf_normal_refs(res_path, out)


static func _should_skip_dir(rel: String, excludes: Array) -> bool:
	var flat := rel.replace("\\", "/").trim_prefix("/")
	for seg in flat.split("/"):
		if seg in SKIP_DIRS or (seg.length() > 0 and seg.begins_with(".")):
			return true
	if flat == ADDON_TREE or flat.begins_with(ADDON_TREE + "/"):
		return true
	for ex in excludes:
		var ex_s := str(ex).replace("\\", "/").trim_prefix("/").trim_prefix("res://")
		if not ex_s.is_empty() and flat.begins_with(ex_s):
			return true
	return false


static func _extract_attr(attrs: String, key: String) -> String:
	var re := RegEx.new()
	re.compile("(?:^|\\s)" + key + "=\"([^\"]*)\"")
	var m := re.search(attrs)
	if m == null:
		return ""
	return m.get_string(1)


static func _scan_text_normal_refs(path: String, out: Dictionary) -> void:
	var f := FileAccess.open(path, FileAccess.READ)
	if f == null:
		return
	var text := f.get_as_text()
	f.close()
	if not text.contains("normal_texture"):
		return
	var ext_paths := {}
	var ext_re := RegEx.new()
	ext_re.compile("\\[ext_resource\\s+([^\\]]+)\\]")
	for m in ext_re.search_all(text):
		var attrs := m.get_string(1)
		var id := _extract_attr(attrs, "id")
		var res_path := _extract_attr(attrs, "path")
		if not id.is_empty() and not res_path.is_empty():
			ext_paths[id] = res_path
	var ref_re := RegEx.new()
	ref_re.compile("normal_texture\\s*=\\s*(?:ExtResource\\(\\s*\"([^\"]+)\"\\s*\\)|\"([^\"]+)\")")
	for m in ref_re.search_all(text):
		var target := m.get_string(1)
		if target.is_empty():
			target = m.get_string(2)
		if ext_paths.has(target):
			target = str(ext_paths[target])
		if target.begins_with("res://"):
			_add_normal_ref(out, target.simplify_path(), "material: %s" % path)


static func _scan_gltf_normal_refs(path: String, out: Dictionary) -> void:
	var doc: Variant = null
	if path.get_extension().to_lower() == "gltf":
		var f := FileAccess.open(path, FileAccess.READ)
		if f == null:
			return
		var text := f.get_as_text()
		f.close()
		doc = JSON.parse_string(text)
	else:
		doc = _parse_glb_json(path)
	if not doc is Dictionary:
		return
	var doc_dict: Dictionary = doc
	var images: Array = doc_dict.get("images", [])
	var textures: Array = doc_dict.get("textures", [])
	var materials: Array = doc_dict.get("materials", [])
	var base_dir := path.get_base_dir()
	for mat in materials:
		if not mat is Dictionary:
			continue
		var mat_dict: Dictionary = mat
		if not mat_dict.has("normalTexture"):
			continue
		var nt: Variant = mat_dict.get("normalTexture")
		if not nt is Dictionary:
			continue
		var tex_index := int((nt as Dictionary).get("index", -1))
		if tex_index < 0 or tex_index >= textures.size():
			continue
		var tex: Variant = textures[tex_index]
		if not tex is Dictionary:
			continue
		var src_index := int((tex as Dictionary).get("source", -1))
		if src_index < 0 or src_index >= images.size():
			continue
		var img: Variant = images[src_index]
		if not img is Dictionary:
			continue
		var uri := str((img as Dictionary).get("uri", ""))
		if uri.is_empty() or uri.begins_with("data:"):
			continue
		uri = uri.uri_decode()
		var target: String
		if uri.begins_with("res://"):
			target = uri
		else:
			target = base_dir.path_join(uri)
		_add_normal_ref(out, target.simplify_path(), "gltf: %s" % path)


static func _parse_glb_json(path: String) -> Variant:
	var f := FileAccess.open(path, FileAccess.READ)
	if f == null:
		return null
	var header := f.get_buffer(20)
	if header.size() < 20:
		f.close()
		return null
	if header.decode_u32(0) != 0x46546C67: # "glTF"
		f.close()
		return null
	if header.decode_u32(16) != 0x4E4F534A: # "JSON"
		f.close()
		return null
	var chunk_len := header.decode_u32(12)
	if 20 + chunk_len > int(f.get_length()):
		f.close()
		return null
	f.seek(20)
	var chunk := f.get_buffer(chunk_len)
	f.close()
	return JSON.parse_string(chunk.get_string_from_utf8())


static func _add_normal_ref(out: Dictionary, target: String, evidence: String) -> void:
	var refs: Dictionary = out["normal_refs"]
	if not refs.has(target):
		refs[target] = []
	var arr: Array = refs[target]
	if not arr.has(evidence):
		arr.append(evidence)


## Decodes the source image and classifies it with tangent-space normal-map
## statistics. Samples are strided so only a bounded number of pixels are read.
## Returns {"ok": bool, "is_normal_map": bool, "metrics": Dictionary}.
static func inspect_pixels(src_res: String) -> Dictionary:
	var img := Image.new()
	var err := img.load(ProjectSettings.globalize_path(src_res))
	if err != OK or img.is_empty():
		return {"ok": false, "is_normal_map": false, "metrics": {}}
	if img.is_compressed():
		if img.decompress() != OK:
			return {"ok": false, "is_normal_map": false, "metrics": {}}
	if img.get_format() != Image.FORMAT_RGBA8 and img.get_format() != Image.FORMAT_RGB8:
		img.convert(Image.FORMAT_RGBA8)
	var w := img.get_width()
	var h := img.get_height()
	if w <= 0 or h <= 0:
		return {"ok": false, "is_normal_map": false, "metrics": {}}
	var step := maxi(1, int(ceil(sqrt(float(w * h) / float(MAX_SAMPLES)))))
	var count := 0.0
	var sum_r := 0.0
	var sum_g := 0.0
	var sum_b := 0.0
	var sum_r2 := 0.0
	var sum_g2 := 0.0
	var sum_b2 := 0.0
	var blue_dominant := 0.0
	var near_unit := 0.0
	for y in range(0, h, step):
		for x in range(0, w, step):
			var c := img.get_pixel(x, y)
			var r := c.r
			var g := c.g
			var b := c.b
			sum_r += r
			sum_g += g
			sum_b += b
			sum_r2 += r * r
			sum_g2 += g * g
			sum_b2 += b * b
			if b > r and b > g:
				blue_dominant += 1.0
			var nx := 2.0 * r - 1.0
			var ny := 2.0 * g - 1.0
			var nz := 2.0 * b - 1.0
			var length := sqrt(nx * nx + ny * ny + nz * nz)
			if absf(length - 1.0) <= 0.25:
				near_unit += 1.0
			count += 1.0
	if count <= 0.0:
		return {"ok": false, "is_normal_map": false, "metrics": {}}
	var inv := 1.0 / count
	var mean_r := sum_r * inv
	var mean_g := sum_g * inv
	var mean_b := sum_b * inv
	var std_r := sqrt(maxf(0.0, sum_r2 * inv - mean_r * mean_r))
	var std_g := sqrt(maxf(0.0, sum_g2 * inv - mean_g * mean_g))
	var std_b := sqrt(maxf(0.0, sum_b2 * inv - mean_b * mean_b))
	var frac_blue := blue_dominant * inv
	var frac_unit := near_unit * inv
	var blue_ok := frac_blue >= 0.85 and mean_b >= 0.60 and std_b <= 0.30
	var centred_ok := absf(mean_r - 0.5) <= 0.22 and absf(mean_g - 0.5) <= 0.22
	var unit_ok := frac_unit >= 0.75
	var is_normal := blue_ok and centred_ok and unit_ok
	return {
		"ok": true,
		"is_normal_map": is_normal,
		"metrics": {
			"mean_r": mean_r,
			"mean_g": mean_g,
			"mean_b": mean_b,
			"std_r": std_r,
			"std_g": std_g,
			"std_b": std_b,
			"blue_dominant_fraction": frac_blue,
			"near_unit_fraction": frac_unit,
		},
	}


## Returns the path of a sibling albedo/basecolor texture sharing the normal
## map's stem, or "" when none is found. Corroborating evidence only.
static func sibling_hint(src_res: String) -> String:
	var stem := src_res.get_file().get_basename()
	var lower := stem.to_lower()
	var matched_suffix := ""
	for suffix in SIBLING_SUFFIXES:
		if lower.ends_with(suffix):
			matched_suffix = suffix
			break
	if matched_suffix.is_empty():
		return ""
	var base_stem := stem.substr(0, stem.length() - matched_suffix.length())
	if base_stem.is_empty():
		return ""
	var dir_res := src_res.get_base_dir()
	var da := DirAccess.open(dir_res)
	if da == null:
		return ""
	var lookup := {}
	for fn in da.get_files():
		lookup[fn.to_lower()] = fn
	for tail in SIBLING_TAILS:
		for ext in SIBLING_EXTS:
			var candidate: String = (base_stem + str(tail) + "." + str(ext)).to_lower()
			if lookup.has(candidate):
				return dir_res.path_join(str(lookup[candidate]))
	return ""


## Detects whether a texture with Godot's "Detect" setting should be treated
## as a normal map. Only applies when compress/normal_map == "0".
## Returns {"applies", "is_normal", "confidence", "evidence", "rejected"}.
## `rejected` is true when the filename matched a normal-map token but pixel
## statistics rejected normal-map content; callers should surface a manual
## review warning without auto-converting the row.
static func detect(src_res: String, params: Dictionary, project_index: Dictionary = {}) -> Dictionary:
	var out := {
		"applies": false,
		"is_normal": false,
		"confidence": "",
		"evidence": [],
		"rejected": false,
	}
	if str(params.get("compress/normal_map", "0")).strip_edges() != "0":
		return out
	out["applies"] = true

	var refs: Array = []
	var ref_map: Variant = project_index.get("normal_refs", {})
	if ref_map is Dictionary:
		var ref_dict: Dictionary = ref_map
		var raw_refs: Variant = ref_dict.get(src_res, [])
		if raw_refs is Array:
			refs = raw_refs
	if not refs.is_empty():
		out["is_normal"] = true
		out["confidence"] = CONFIDENCE_CONFIRMED
		out["evidence"] = refs.duplicate()
		return out

	if not is_probable_normal_map_name(src_res):
		return out

	var evidence: Array[String] = ["filename matches a normal-map name token"]
	var pixels := inspect_pixels(src_res)
	if bool(pixels.get("ok", false)):
		if bool(pixels.get("is_normal_map", false)):
			evidence.append("pixel statistics match a tangent-space normal map")
			var sibling := sibling_hint(src_res)
			if not sibling.is_empty():
				evidence.append("sibling texture: %s" % sibling)
			out["is_normal"] = true
			out["confidence"] = CONFIDENCE_LIKELY
			out["evidence"] = evidence
		else:
			evidence.append("pixel statistics reject normal-map content")
			out["evidence"] = evidence
			out["rejected"] = true
		return out

	evidence.append("source pixels could not be analyzed")
	out["is_normal"] = true
	out["confidence"] = CONFIDENCE_NAME_ONLY
	out["evidence"] = evidence
	return out
