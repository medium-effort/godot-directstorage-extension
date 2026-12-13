// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_pso_warmer.h"

#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/config_file.hpp>
#include <godot_cpp/classes/cpu_particles3d.hpp>
#include <godot_cpp/classes/decal.hpp>
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/directional_light3d.hpp>
#include <godot_cpp/classes/display_server.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/environment.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/geometry_instance3d.hpp>
#include <godot_cpp/classes/gpu_particles3d.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/multi_mesh.hpp>
#include <godot_cpp/classes/multi_mesh_instance3d.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/omni_light3d.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/reflection_probe.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/skeleton3d.hpp>
#include <godot_cpp/classes/skin.hpp>
#include <godot_cpp/classes/spot_light3d.hpp>
#include <godot_cpp/classes/sub_viewport.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/thread.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/voxel_gi.hpp>
#include <godot_cpp/classes/voxel_gi_data.hpp>
#include <godot_cpp/classes/world_environment.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/aabb.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/basis.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/node_path.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_color_array.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <algorithm>
#include <cstdio>
#include <string>

namespace godot {

namespace {

constexpr int kMaxSceneNestingDepth = 32;
constexpr uint64_t kDefaultFormatMask =
		Mesh::ARRAY_FORMAT_NORMAL | Mesh::ARRAY_FORMAT_TANGENT | Mesh::ARRAY_FORMAT_TEX_UV;
constexpr uint64_t kTrackedFormatMask =
		Mesh::ARRAY_FORMAT_NORMAL |
		Mesh::ARRAY_FORMAT_TANGENT |
		Mesh::ARRAY_FORMAT_COLOR |
		Mesh::ARRAY_FORMAT_TEX_UV |
		Mesh::ARRAY_FORMAT_TEX_UV2;

bool warm_trace_enabled() {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	OS *os = OS::get_singleton();
	return os != nullptr && os->get_environment("DSGD_PSO_WARM_TRACE") == "1";
#else
	return false;
#endif
}

} // namespace

void DSPsoWarmer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start", "host", "scenes", "force"), &DSPsoWarmer::start, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("start_scan_only", "scenes"), &DSPsoWarmer::start_scan_only);
	ClassDB::bind_method(D_METHOD("tick", "budget_usec"), &DSPsoWarmer::tick, DEFVAL(4000));
	ClassDB::bind_method(D_METHOD("cancel"), &DSPsoWarmer::cancel);

	ClassDB::bind_method(D_METHOD("is_done"), &DSPsoWarmer::is_done);
	ClassDB::bind_method(D_METHOD("get_phase"), &DSPsoWarmer::get_phase);
	ClassDB::bind_method(D_METHOD("get_scan_progress"), &DSPsoWarmer::get_scan_progress);
	ClassDB::bind_method(D_METHOD("get_warm_progress"), &DSPsoWarmer::get_warm_progress);
	ClassDB::bind_method(D_METHOD("get_permutation_count"), &DSPsoWarmer::get_permutation_count);
	ClassDB::bind_method(D_METHOD("was_skipped_from_cache"), &DSPsoWarmer::was_skipped_from_cache);

	ClassDB::bind_method(D_METHOD("compute_fingerprint", "viewport"), &DSPsoWarmer::compute_fingerprint, DEFVAL(nullptr));
	ClassDB::bind_method(D_METHOD("is_cache_warm", "viewport", "scenes"), &DSPsoWarmer::is_cache_warm, DEFVAL(nullptr), DEFVAL(TypedArray<PackedScene>()));
	ClassDB::bind_method(D_METHOD("clear_cache"), &DSPsoWarmer::clear_cache);

	ClassDB::bind_method(D_METHOD("set_viewport_size", "size"), &DSPsoWarmer::set_viewport_size);
	ClassDB::bind_method(D_METHOD("get_viewport_size"), &DSPsoWarmer::get_viewport_size);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "viewport_size"), "set_viewport_size", "get_viewport_size");

	ClassDB::bind_method(D_METHOD("set_max_probes_per_frame", "count"), &DSPsoWarmer::set_max_probes_per_frame);
	ClassDB::bind_method(D_METHOD("get_max_probes_per_frame"), &DSPsoWarmer::get_max_probes_per_frame);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_probes_per_frame"), "set_max_probes_per_frame", "get_max_probes_per_frame");

	ClassDB::bind_method(D_METHOD("set_adaptive_batching", "enabled"), &DSPsoWarmer::set_adaptive_batching);
	ClassDB::bind_method(D_METHOD("get_adaptive_batching"), &DSPsoWarmer::get_adaptive_batching);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "adaptive_batching"), "set_adaptive_batching", "get_adaptive_batching");

	ClassDB::bind_method(D_METHOD("set_include_lights", "enabled"), &DSPsoWarmer::set_include_lights);
	ClassDB::bind_method(D_METHOD("get_include_lights"), &DSPsoWarmer::get_include_lights);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "include_lights"), "set_include_lights", "get_include_lights");

	ClassDB::bind_method(D_METHOD("set_cache_path", "path"), &DSPsoWarmer::set_cache_path);
	ClassDB::bind_method(D_METHOD("get_cache_path"), &DSPsoWarmer::get_cache_path);
	ADD_PROPERTY(PropertyInfo(Variant::STRING, "cache_path"), "set_cache_path", "get_cache_path");

	ClassDB::bind_method(D_METHOD("set_environment_override", "env"), &DSPsoWarmer::set_environment_override);
	ClassDB::bind_method(D_METHOD("get_environment_override"), &DSPsoWarmer::get_environment_override);
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "environment_override", PROPERTY_HINT_RESOURCE_TYPE, "Environment"), "set_environment_override", "get_environment_override");

	ClassDB::bind_method(D_METHOD("set_scan_spawnable_scenes", "enabled"), &DSPsoWarmer::set_scan_spawnable_scenes);
	ClassDB::bind_method(D_METHOD("get_scan_spawnable_scenes"), &DSPsoWarmer::get_scan_spawnable_scenes);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "scan_spawnable_scenes"), "set_scan_spawnable_scenes", "get_scan_spawnable_scenes");

	BIND_ENUM_CONSTANT(PHASE_IDLE);
	BIND_ENUM_CONSTANT(PHASE_SCANNING);
	BIND_ENUM_CONSTANT(PHASE_WARMING);
	BIND_ENUM_CONSTANT(PHASE_CLEANUP);
	BIND_ENUM_CONSTANT(PHASE_DONE);

	ADD_SIGNAL(MethodInfo("finished"));
}

DSPsoWarmer::DSPsoWarmer() {}

DSPsoWarmer::~DSPsoWarmer() {
	cancel();
}

void DSPsoWarmer::set_viewport_size(int32_t p_size) {
	viewport_size = std::clamp<int32_t>(p_size, 64, 512);
}

int32_t DSPsoWarmer::get_viewport_size() const {
	return viewport_size;
}

void DSPsoWarmer::set_max_probes_per_frame(int32_t p_count) {
	max_probes_per_frame = std::clamp<int32_t>(p_count, 1, 8);
}

int32_t DSPsoWarmer::get_max_probes_per_frame() const {
	return max_probes_per_frame;
}

void DSPsoWarmer::set_adaptive_batching(bool p_enabled) {
	adaptive_batching = p_enabled;
}

bool DSPsoWarmer::get_adaptive_batching() const {
	return adaptive_batching;
}

void DSPsoWarmer::set_include_lights(bool p_enabled) {
	include_lights = p_enabled;
}

bool DSPsoWarmer::get_include_lights() const {
	return include_lights;
}

void DSPsoWarmer::set_cache_path(const String &p_path) {
	cache_path = p_path;
}

String DSPsoWarmer::get_cache_path() const {
	return cache_path;
}

void DSPsoWarmer::set_environment_override(const Ref<Environment> &p_env) {
	environment_override = p_env;
}

Ref<Environment> DSPsoWarmer::get_environment_override() const {
	return environment_override;
}

void DSPsoWarmer::set_scan_spawnable_scenes(bool p_enabled) {
	scan_spawnable_scenes = p_enabled;
}

bool DSPsoWarmer::get_scan_spawnable_scenes() const {
	return scan_spawnable_scenes;
}

bool DSPsoWarmer::is_done() const {
	return phase == PHASE_DONE;
}

DSPsoWarmer::Phase DSPsoWarmer::get_phase() const {
	return phase;
}

Vector2i DSPsoWarmer::get_scan_progress() const {
	return Vector2i(static_cast<int32_t>(scan_nodes_done), static_cast<int32_t>(scan_nodes_total));
}

Vector2i DSPsoWarmer::get_warm_progress() const {
	return Vector2i(static_cast<int32_t>(warm_cursor), static_cast<int32_t>(permutation_count));
}

int32_t DSPsoWarmer::get_permutation_count() const {
	return permutation_count;
}

bool DSPsoWarmer::was_skipped_from_cache() const {
	return skipped_from_cache;
}

String DSPsoWarmer::compute_fingerprint(Viewport *p_viewport) const {
	PackedStringArray parts;
	parts.push_back("ds_pso_v2");

	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs != nullptr) {
		parts.push_back(rs->get_current_rendering_driver_name());
		parts.push_back(rs->get_video_adapter_name());
		parts.push_back(rs->get_video_adapter_api_version());
	}

	Engine *engine = Engine::get_singleton();
	if (engine != nullptr) {
		Dictionary vi = engine->get_version_info();
		parts.push_back(String(vi.get("hash", "")));
	}

	OS *os = OS::get_singleton();
	if (os != nullptr) {
		String exe_path = os->get_executable_path();
		String pck_path = exe_path.get_basename() + ".pck";
		parts.push_back(FileAccess::file_exists(exe_path) ? String::num_uint64(FileAccess::get_modified_time(exe_path)) : String("0"));
		parts.push_back(FileAccess::file_exists(pck_path) ? String::num_uint64(FileAccess::get_modified_time(pck_path)) : String("0"));
	}

	if (p_viewport != nullptr) {
		parts.push_back(String::num_int64(p_viewport->is_using_hdr_2d() ? 1 : 0));
		parts.push_back(String::num_int64(static_cast<int64_t>(p_viewport->get_msaa_3d())));
		parts.push_back(String::num_int64(static_cast<int64_t>(p_viewport->get_screen_space_aa())));
		parts.push_back(String::num_int64(p_viewport->is_using_taa() ? 1 : 0));
		parts.push_back(String::num_int64(static_cast<int64_t>(p_viewport->get_scaling_3d_mode())));
		parts.push_back(String::num(p_viewport->get_scaling_3d_scale(), 3));
		parts.push_back(String::num_int64(p_viewport->is_using_debanding() ? 1 : 0));
		parts.push_back(String::num_int64(p_viewport->is_using_occlusion_culling() ? 1 : 0));
		parts.push_back(String::num_int64(static_cast<int64_t>(p_viewport->get_anisotropic_filtering_level())));
		parts.push_back(String::num_int64(p_viewport->get_positional_shadow_atlas_size()));
		parts.push_back(String::num_int64(p_viewport->get_positional_shadow_atlas_16_bits() ? 1 : 0));
		for (int q = 0; q < 4; ++q) {
			parts.push_back(String::num_int64(static_cast<int64_t>(p_viewport->get_positional_shadow_atlas_quadrant_subdiv(q))));
		}
		parts.push_back(String::num_int64(static_cast<int64_t>(p_viewport->get_sdf_oversize())));
		parts.push_back(String::num_int64(static_cast<int64_t>(p_viewport->get_sdf_scale())));
	} else {
		parts.push_back("no_viewport");
	}

	if (environment_override.is_valid()) {
		parts.push_back(String::num_int64(environment_override->is_ssao_enabled() ? 1 : 0));
		parts.push_back(String::num_int64(environment_override->is_ssil_enabled() ? 1 : 0));
		parts.push_back(String::num_int64(environment_override->is_glow_enabled() ? 1 : 0));
		parts.push_back(String::num_int64(environment_override->is_volumetric_fog_enabled() ? 1 : 0));
		parts.push_back(String::num_int64(environment_override->is_sdfgi_enabled() ? 1 : 0));
	}

	return String("|").join(parts);
}

String DSPsoWarmer::_compute_scenes_key(const TypedArray<PackedScene> &p_scenes) {
	if (p_scenes.is_empty()) {
		return String();
	}
	std::vector<std::string> paths;
	paths.reserve(static_cast<size_t>(p_scenes.size()));
	for (int64_t i = 0; i < p_scenes.size(); ++i) {
		Ref<PackedScene> ps = p_scenes[i];
		if (ps.is_null()) {
			continue;
		}
		const String p = ps->get_path();
		if (p.is_empty()) {
			return String();
		}
		paths.push_back(std::string(p.utf8().get_data()));
	}
	if (paths.empty()) {
		return String();
	}
	std::sort(paths.begin(), paths.end());
	paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
	std::string joined;
	for (size_t i = 0; i < paths.size(); ++i) {
		if (i > 0) {
			joined += "|";
		}
		joined += paths[i];
	}
	return String("s_") + String::utf8(joined.c_str()).sha256_text().substr(0, 16);
}

bool DSPsoWarmer::is_cache_warm(Viewport *p_viewport, const TypedArray<PackedScene> &p_scenes) const {
	if (cache_path.is_empty() || !FileAccess::file_exists(cache_path)) {
		return false;
	}
	String key = "fingerprint";
	if (!p_scenes.is_empty()) {
		key = _compute_scenes_key(p_scenes);
		if (key.is_empty()) {
			return false;
		}
	}
	Ref<ConfigFile> cfg;
	cfg.instantiate();
	if (cfg->load(cache_path) != OK) {
		return false;
	}
	const String stored = cfg->get_value("pso", key, "");
	return !stored.is_empty() && stored == compute_fingerprint(p_viewport);
}

void DSPsoWarmer::clear_cache() const {
	if (cache_path.is_empty()) {
		return;
	}
	ProjectSettings *ps = ProjectSettings::get_singleton();
	String abs_path = ps != nullptr ? ps->globalize_path(cache_path) : cache_path;
	if (FileAccess::file_exists(abs_path)) {
		DirAccess::remove_absolute(abs_path);
	}
}

void DSPsoWarmer::_save_cache(Viewport *p_viewport) const {
	if (cache_path.is_empty() || active_scenes_key.is_empty()) {
		return;
	}
	Ref<ConfigFile> cfg;
	cfg.instantiate();
	if (FileAccess::file_exists(cache_path)) {
		cfg->load(cache_path);
	}
	const String fp = compute_fingerprint(p_viewport);
	cfg->set_value("pso", active_scenes_key, fp);
	cfg->set_value("pso", "fingerprint", fp);
	cfg->save(cache_path);
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
void DSPsoWarmer::_save_cache_for_scenes_for_testing(Viewport *p_viewport, const TypedArray<PackedScene> &p_scenes) {
	active_scenes_key = _compute_scenes_key(p_scenes);
	_save_cache(p_viewport);
}
#endif

void DSPsoWarmer::_emit_finished_once() {
	if (!finished_emitted) {
		finished_emitted = true;
		emit_signal("finished");
	}
}

bool DSPsoWarmer::start(Node *p_host, const TypedArray<PackedScene> &p_scenes, bool p_force) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);
	ERR_FAIL_COND_V(p_host == nullptr, false);
	ERR_FAIL_COND_V(!p_host->is_inside_tree(), false);

	cancel();

	DisplayServer *ds = DisplayServer::get_singleton();
	if (ds != nullptr && ds->get_name() == String("headless")) {
		phase = PHASE_DONE;
		_emit_finished_once();
		return true;
	}

	Viewport *vp = p_host->get_viewport();
	const String scenes_key = _compute_scenes_key(p_scenes);
	if (!p_force && !cache_path.is_empty() && !scenes_key.is_empty() && is_cache_warm(vp, p_scenes)) {
		skipped_from_cache = true;
		phase = PHASE_DONE;
		_emit_finished_once();
		return true;
	}

	active_scenes_key = scenes_key;
	host_id = p_host->get_instance_id();
	viewport_id = vp != nullptr ? vp->get_instance_id() : 0;
	scan_only = false;

	for (int64_t i = 0; i < p_scenes.size(); ++i) {
		Ref<PackedScene> ps = p_scenes[i];
		if (ps.is_valid()) {
			pending_scenes.push_back(ps);
		}
	}

	phase = PHASE_SCANNING;
	return true;
}

bool DSPsoWarmer::start_scan_only(const TypedArray<PackedScene> &p_scenes) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);

	cancel();
	scan_only = true;

	for (int64_t i = 0; i < p_scenes.size(); ++i) {
		Ref<PackedScene> ps = p_scenes[i];
		if (ps.is_valid()) {
			pending_scenes.push_back(ps);
		}
	}

	phase = PHASE_SCANNING;
	return true;
}

std::string DSPsoWarmer::_material_pso_key(const Ref<Material> &p_mat, int p_depth) {
	if (p_mat.is_null() || p_depth >= 8) {
		return "";
	}

	std::string np_key;
	Ref<Material> np = p_mat->get_next_pass();
	if (np.is_valid()) {
		np_key = "|np:" + _material_pso_key(np, p_depth + 1);
	}

	if (ShaderMaterial *sm = Object::cast_to<ShaderMaterial>(p_mat.ptr())) {
		Ref<Shader> shader = sm->get_shader();
		if (shader.is_null() || shader->get_mode() != Shader::MODE_SPATIAL) {
			return "";
		}
		char buf[64];
		std::snprintf(buf, sizeof(buf), "shader:%llu", static_cast<unsigned long long>(shader->get_instance_id()));
		return std::string(buf) + np_key;
	}

	if (BaseMaterial3D *bm = Object::cast_to<BaseMaterial3D>(p_mat.ptr())) {
		std::string key;
		key.reserve(180);
		key += bm->get_class().utf8().get_data();
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_transparency()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_alpha_antialiasing()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_blend_mode()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_cull_mode()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_depth_draw_mode()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_shading_mode()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_diffuse_mode()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_specular_mode()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_texture_filter()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_billboard_mode()));
		key += ":";
		key += std::to_string(static_cast<int>(bm->get_distance_fade()));
		key += ":";
		key += bm->get_texture(BaseMaterial3D::TEXTURE_ALBEDO).is_valid() ? "1" : "0";
		key += bm->get_texture(BaseMaterial3D::TEXTURE_METALLIC).is_valid() ? "1" : "0";
		key += bm->get_texture(BaseMaterial3D::TEXTURE_ROUGHNESS).is_valid() ? "1" : "0";
		key += ":f";
		for (int f = 0; f < BaseMaterial3D::FEATURE_MAX; ++f) {
			key += bm->get_feature(static_cast<BaseMaterial3D::Feature>(f)) ? '1' : '0';
		}
		key += ":g";
		for (int fl = 0; fl < BaseMaterial3D::FLAG_MAX; ++fl) {
			key += bm->get_flag(static_cast<BaseMaterial3D::Flags>(fl)) ? '1' : '0';
		}
		return key + np_key;
	}

	return "";
}

bool DSPsoWarmer::_material_casts_shadow(const Ref<Material> &p_mat) {
	if (BaseMaterial3D *bm = Object::cast_to<BaseMaterial3D>(p_mat.ptr())) {
		if (bm->get_blend_mode() != BaseMaterial3D::BLEND_MODE_MIX) {
			return false;
		}
		if (bm->get_flag(BaseMaterial3D::FLAG_DISABLE_DEPTH_TEST)) {
			return false;
		}
	}
	return true;
}

const std::vector<DSPsoWarmer::MeshSurfaceInfo> &DSPsoWarmer::_get_mesh_surface_info(const Ref<Mesh> &p_mesh) {
	const uint64_t mid = p_mesh->get_instance_id();
	auto it = mesh_surface_cache.find(mid);
	if (it != mesh_surface_cache.end()) {
		return it->second;
	}

	std::vector<MeshSurfaceInfo> surfaces;
	ArrayMesh *am = Object::cast_to<ArrayMesh>(p_mesh.ptr());
	const bool has_shadow_mesh = am != nullptr && am->get_shadow_mesh().is_valid();

	RenderingServer *rs = RenderingServer::get_singleton();
	const RID mesh_rid = p_mesh->get_rid();
	const int32_t scount = p_mesh->get_surface_count();
	const bool trace = warm_trace_enabled();
	surfaces.reserve(static_cast<size_t>(std::max<int32_t>(0, scount)));

	for (int32_t s = 0; s < scount; ++s) {
		MeshSurfaceInfo info;
		info.has_shadow_mesh = has_shadow_mesh;
		info.material = p_mesh->surface_get_material(s);

		// ArrayMesh exposes the authoritative vertex layout, including UV2. The
		// RID dictionary is only a fallback for Mesh types that do not expose it.
		const uint64_t array_fmt = am != nullptr ? static_cast<uint64_t>(am->surface_get_format(s)) : 0ULL;
		uint64_t rid_fmt = 0;
		if ((array_fmt == 0 || trace) && rs != nullptr && mesh_rid.is_valid()) {
			Dictionary surf_dict = rs->mesh_get_surface(mesh_rid, s);
			rid_fmt = static_cast<uint64_t>(int64_t(surf_dict.get("format", 0)));
		}
		uint64_t raw_fmt = array_fmt != 0 ? array_fmt : rid_fmt;

		if (raw_fmt != 0) {
			info.format_mask = raw_fmt & kTrackedFormatMask;
			info.compressed = (raw_fmt & Mesh::ARRAY_FLAG_COMPRESS_ATTRIBUTES) != 0;
			info.skinned = (raw_fmt & Mesh::ARRAY_FORMAT_BONES) != 0;
		} else {
			Array arrays = p_mesh->surface_get_arrays(s);
			if (arrays.size() == Mesh::ARRAY_MAX) {
				uint64_t mask = 0;
				if (arrays[Mesh::ARRAY_NORMAL].get_type() != Variant::NIL) {
					mask |= Mesh::ARRAY_FORMAT_NORMAL;
				}
				if (arrays[Mesh::ARRAY_TANGENT].get_type() != Variant::NIL) {
					mask |= Mesh::ARRAY_FORMAT_TANGENT;
				}
				if (arrays[Mesh::ARRAY_COLOR].get_type() != Variant::NIL) {
					mask |= Mesh::ARRAY_FORMAT_COLOR;
				}
				if (arrays[Mesh::ARRAY_TEX_UV].get_type() != Variant::NIL) {
					mask |= Mesh::ARRAY_FORMAT_TEX_UV;
				}
				if (arrays[Mesh::ARRAY_TEX_UV2].get_type() != Variant::NIL) {
					mask |= Mesh::ARRAY_FORMAT_TEX_UV2;
				}
				info.format_mask = mask;
				info.skinned = arrays[Mesh::ARRAY_BONES].get_type() != Variant::NIL;
				raw_fmt = mask;
			} else {
				info.format_mask = kDefaultFormatMask;
				raw_fmt = kDefaultFormatMask;
			}
		}

		if (trace) {
			std::fprintf(stdout,
					"DSGD_WARM_SURF mesh=%lld surf=%d rid_fmt=0x%llx array_fmt=0x%llx raw_fmt=0x%llx tracked=0x%llx compressed=%d skinned=%d\n",
					static_cast<long long>(mid), s,
					static_cast<unsigned long long>(rid_fmt),
					static_cast<unsigned long long>(array_fmt),
					static_cast<unsigned long long>(raw_fmt),
					static_cast<unsigned long long>(info.format_mask),
					info.compressed ? 1 : 0,
					info.skinned ? 1 : 0);
		}
		surfaces.push_back(std::move(info));
	}

	auto inserted = mesh_surface_cache.emplace(mid, std::move(surfaces));
	return inserted.first->second;
}

void DSPsoWarmer::_register_entry(
		const Ref<Material> &p_mat,
		uint64_t p_format_mask,
		bool p_compressed,
		bool p_has_shadow_mesh,
		bool p_skinned,
		bool p_is_multimesh,
		int32_t p_gi_mode,
		int32_t p_cast_shadow,
		const std::string &p_particle_kind,
		const Ref<Material> &p_process_mat,
		bool p_allow_default_material) {
	if (p_mat.is_null() && !p_allow_default_material) {
		return;
	}
	const std::string mkey = p_mat.is_null() ? std::string("default") : _material_pso_key(p_mat);
	if (mkey.empty()) {
		return;
	}

	char suffix[160];
	const unsigned long long pm_id = (p_particle_kind == "gpu" && p_process_mat.is_valid())
			? static_cast<unsigned long long>(p_process_mat->get_instance_id())
			: 0ULL;
	std::snprintf(
			suffix,
			sizeof(suffix),
			"|f:%llu|c:%d|sm:%d|s:%d|m:%d|g:%d|pk:%s|pm:%llu",
			static_cast<unsigned long long>(p_format_mask),
			p_compressed ? 1 : 0,
			p_has_shadow_mesh ? 1 : 0,
			p_skinned ? 1 : 0,
			p_is_multimesh ? 1 : 0,
			p_gi_mode,
			p_particle_kind.c_str(),
			pm_id);

	std::string full_key = mkey + suffix;
	if (warm_trace_enabled()) {
		std::fprintf(stdout,
				"DSGD_WARM_ENTRY key=%s fmt=0x%llx gi=%d shadow=%d multi=%d\n",
				full_key.c_str(),
				static_cast<unsigned long long>(p_format_mask),
				p_gi_mode, p_cast_shadow, p_is_multimesh ? 1 : 0);
	}
	auto existing = seen_entry_keys.find(full_key);
	if (existing != seen_entry_keys.end()) {
		if (p_cast_shadow != GeometryInstance3D::SHADOW_CASTING_SETTING_OFF) {
			entries[existing->second].cast_shadow = p_cast_shadow;
		}
		return;
	}

	WarmEntry entry;
	entry.material = p_mat;
	entry.process_material = p_process_mat;
	entry.format_mask = p_format_mask;
	entry.compressed = p_compressed;
	entry.has_shadow_mesh = p_has_shadow_mesh;
	entry.skinned = p_skinned;
	entry.multimesh = p_is_multimesh;
	entry.gi_mode = p_gi_mode;
	entry.cast_shadow = p_cast_shadow;
	entry.particle_kind = p_particle_kind;

	seen_entry_keys.emplace(std::move(full_key), entries.size());
	entries.push_back(std::move(entry));
	permutation_count = static_cast<int32_t>(entries.size());
}

void DSPsoWarmer::_register_mesh_surfaces(
		const Ref<Mesh> &p_mesh,
		const std::unordered_map<int32_t, Ref<Material>> &p_surface_overrides,
		const Ref<Material> &p_mat_override,
		const Ref<Material> &p_mat_overlay,
		bool p_node_skinned,
		bool p_is_multimesh,
		int32_t p_gi_mode,
		int32_t p_cast_shadow,
		const std::string &p_particle_kind,
		const Ref<Material> &p_process_mat) {
	if (p_mesh.is_null()) {
		return;
	}
	const std::vector<MeshSurfaceInfo> &surfaces = _get_mesh_surface_info(p_mesh);
	if (surfaces.empty()) {
		if (p_mat_override.is_valid()) {
			_register_entry(p_mat_override, kDefaultFormatMask, false, false, p_node_skinned, p_is_multimesh, p_gi_mode, p_cast_shadow, p_particle_kind, p_process_mat);
		} else if (p_process_mat.is_valid()) {
			_register_entry(Ref<Material>(), kDefaultFormatMask, false, false, p_node_skinned, p_is_multimesh, p_gi_mode, p_cast_shadow, p_particle_kind, p_process_mat, true);
		}
		_register_entry(p_mat_overlay, kDefaultFormatMask, false, false, p_node_skinned, p_is_multimesh, p_gi_mode, p_cast_shadow, p_particle_kind, p_process_mat);
		return;
	}
	for (size_t s = 0; s < surfaces.size(); ++s) {
		const MeshSurfaceInfo &info = surfaces[s];
		const bool skinned = p_node_skinned || info.skinned;
		Ref<Material> surf_mat = info.material;
		auto ov_it = p_surface_overrides.find(static_cast<int32_t>(s));
		if (ov_it != p_surface_overrides.end() && ov_it->second.is_valid()) {
			surf_mat = ov_it->second;
		}
		if (p_mat_override.is_valid()) {
			_register_entry(p_mat_override, info.format_mask, info.compressed, info.has_shadow_mesh, skinned, p_is_multimesh, p_gi_mode, p_cast_shadow, p_particle_kind, p_process_mat);
		} else if (surf_mat.is_valid()) {
			_register_entry(surf_mat, info.format_mask, info.compressed, info.has_shadow_mesh, skinned, p_is_multimesh, p_gi_mode, p_cast_shadow, p_particle_kind, p_process_mat);
		} else {
			_register_entry(Ref<Material>(), info.format_mask, info.compressed, info.has_shadow_mesh, skinned, p_is_multimesh, p_gi_mode, p_cast_shadow, p_particle_kind, p_process_mat, true);
		}
		if (p_mat_overlay.is_valid()) {
			_register_entry(p_mat_overlay, info.format_mask, info.compressed, info.has_shadow_mesh, skinned, p_is_multimesh, p_gi_mode, p_cast_shadow, p_particle_kind, p_process_mat);
		}
	}
}

void DSPsoWarmer::_scan_scene_node(const Ref<SceneState> &p_state, int32_t p_node_idx) {
	const StringName node_type = p_state->get_node_type(p_node_idx);
	std::string particle_kind;
	if (node_type == StringName("CPUParticles3D")) {
		particle_kind = "cpu";
	} else if (node_type == StringName("GPUParticles3D")) {
		particle_kind = "gpu";
	} else if (node_type == StringName("Decal")) {
		has_decal = true;
	} else if (node_type == StringName("ReflectionProbe") || node_type == StringName("LightmapGI")) {
		has_reflection_probe = true;
	} else if (node_type == StringName("VoxelGI")) {
		has_voxel_gi = true;
	}

	int32_t node_gi_mode = GeometryInstance3D::GI_MODE_STATIC;
	int32_t node_cast_shadow = GeometryInstance3D::SHADOW_CASTING_SETTING_ON;
	Ref<Mesh> node_mesh;
	Ref<MultiMesh> node_multimesh;
	bool has_skeleton = false;
	bool has_draw_pass = false;
	Ref<Material> mat_override;
	Ref<Material> mat_overlay;
	Ref<Material> process_mat;
	std::unordered_map<int32_t, Ref<Material>> surface_overrides;
	std::vector<Ref<Material>> extra_materials;
	std::vector<Ref<Mesh>> pass_meshes;

	const int32_t prop_count = p_state->get_node_property_count(p_node_idx);
	for (int32_t p = 0; p < prop_count; ++p) {
		const StringName pname_sn = p_state->get_node_property_name(p_node_idx, p);
		const Variant val = p_state->get_node_property_value(p_node_idx, p);
		if (val.get_type() == Variant::PACKED_STRING_ARRAY && scan_spawnable_scenes && pname_sn == StringName("_spawnable_scenes")) {
			PackedStringArray spawn_paths = val;
			ResourceLoader *rl = ResourceLoader::get_singleton();
			if (rl != nullptr) {
				for (int64_t sp = 0; sp < spawn_paths.size(); ++sp) {
					const String path = spawn_paths[sp];
					if (path.is_empty()) {
						continue;
					}
					Ref<Resource> res = rl->load(path, "PackedScene", ResourceLoader::CACHE_MODE_REUSE);
					Ref<PackedScene> sub = res;
					if (sub.is_valid() && visited_scenes.find(sub->get_instance_id()) == visited_scenes.end()) {
						pending_scenes.push_back(sub);
					}
				}
			}
			continue;
		}
		if (val.get_type() != Variant::OBJECT) {
			if (pname_sn == StringName("gi_mode") && val.get_type() == Variant::INT) {
				node_gi_mode = int32_t(val);
			} else if (pname_sn == StringName("cast_shadow") && val.get_type() == Variant::INT) {
				node_cast_shadow = int32_t(val);
			} else if (pname_sn == StringName("skeleton") && val.get_type() == Variant::NODE_PATH) {
				has_skeleton = !NodePath(val).is_empty();
			}
			continue;
		}

		if (pname_sn == StringName("environment") && captured_env.is_null()) {
			Ref<Environment> env = val;
			if (env.is_valid()) {
				captured_env = env;
			}
			continue;
		}
		if (pname_sn == StringName("light_projector") && captured_projector.is_null()) {
			Ref<Texture2D> proj = val;
			if (proj.is_valid()) {
				captured_projector = proj;
			}
			continue;
		}
		if (pname_sn == StringName("texture_albedo")) {
			has_decal = true;
			if (captured_decal_albedo.is_null()) {
				Ref<Texture2D> alb = val;
				if (alb.is_valid()) {
					captured_decal_albedo = alb;
				}
			}
			continue;
		}
		Ref<VoxelGIData> vgd = val;
		if (vgd.is_valid()) {
			has_voxel_gi = true;
			if (captured_voxel_gi_data.is_null()) {
				captured_voxel_gi_data = vgd;
			}
			continue;
		}

		Ref<PackedScene> prop_ps = val;
		if (prop_ps.is_valid()) {
			if (visited_scenes.find(prop_ps->get_instance_id()) == visited_scenes.end()) {
				pending_scenes.push_back(prop_ps);
			}
			continue;
		}

		Ref<Mesh> m = val;
		if (m.is_valid()) {
			if (pname_sn == StringName("mesh")) {
				node_mesh = m;
			} else {
				if (String(pname_sn).begins_with("draw_pass_")) {
					has_draw_pass = true;
				}
				pass_meshes.push_back(m);
			}
			continue;
		}

		Ref<MultiMesh> mm = val;
		if (mm.is_valid()) {
			node_multimesh = mm;
			continue;
		}

		Ref<Material> mat = val;
		if (mat.is_valid()) {
			if (pname_sn == StringName("material_override")) {
				mat_override = mat;
			} else if (pname_sn == StringName("material_overlay")) {
				mat_overlay = mat;
			} else if (pname_sn == StringName("process_material")) {
				process_mat = mat;
			} else {
				const String pname = pname_sn;
				if (pname.begins_with("surface_material_override/")) {
					const String idx_str = pname.trim_prefix("surface_material_override/");
					if (idx_str.is_valid_int()) {
						surface_overrides[static_cast<int32_t>(idx_str.to_int())] = mat;
					}
				} else {
					extra_materials.push_back(mat);
				}
			}
		}
	}

	if (particle_kind.empty() && (process_mat.is_valid() || has_draw_pass)) {
		particle_kind = "gpu";
	}
	const bool is_particles = !particle_kind.empty();

	for (const Ref<Mesh> &pm : pass_meshes) {
		_register_mesh_surfaces(pm, surface_overrides, mat_override, mat_overlay, false, is_particles, node_gi_mode, node_cast_shadow, particle_kind, process_mat);
	}
	if (node_mesh.is_valid()) {
		_register_mesh_surfaces(node_mesh, surface_overrides, mat_override, mat_overlay, has_skeleton, is_particles, node_gi_mode, node_cast_shadow, particle_kind, Ref<Material>());
	}
	if (node_multimesh.is_valid() && node_multimesh->get_mesh().is_valid()) {
		_register_mesh_surfaces(node_multimesh->get_mesh(), surface_overrides, mat_override, mat_overlay, false, true, node_gi_mode, node_cast_shadow, "", Ref<Material>());
	}
	if (node_mesh.is_null() && node_multimesh.is_null() && pass_meshes.empty()) {
		_register_entry(mat_override, kDefaultFormatMask, false, false, has_skeleton, is_particles, node_gi_mode, node_cast_shadow, particle_kind, process_mat);
		_register_entry(mat_overlay, kDefaultFormatMask, false, false, has_skeleton, is_particles, node_gi_mode, node_cast_shadow, particle_kind, process_mat);
		for (const auto &kv : surface_overrides) {
			_register_entry(kv.second, kDefaultFormatMask, false, false, has_skeleton, is_particles, node_gi_mode, node_cast_shadow, particle_kind, process_mat);
		}
	}
	for (const Ref<Material> &em : extra_materials) {
		_register_entry(em, kDefaultFormatMask, false, false, has_skeleton, is_particles, node_gi_mode, node_cast_shadow, particle_kind, Ref<Material>());
	}
}

bool DSPsoWarmer::_step_scan(int64_t p_start_usec, int64_t p_budget) {
	bool did_work = false;

	while (!scan_stack.empty() || !pending_scenes.empty()) {
		if (p_budget > 0 && did_work && (Time::get_singleton()->get_ticks_usec() - p_start_usec) >= p_budget) {
			return false;
		}

		if (scan_stack.empty()) {
			Ref<PackedScene> next_scene = pending_scenes.back();
			pending_scenes.pop_back();
			if (next_scene.is_null()) {
				continue;
			}
			const uint64_t sid = next_scene->get_instance_id();
			if (!visited_scenes.insert(sid).second) {
				continue;
			}
			Ref<SceneState> st = next_scene->get_state();
			if (st.is_valid() && st->get_node_count() > 0) {
				ScanFrame sf;
				sf.state = st;
				sf.node_count = st->get_node_count();
				scan_nodes_total += sf.node_count;
				scan_stack.push_back(std::move(sf));
			}
			continue;
		}

		ScanFrame &frame = scan_stack.back();
		if (!frame.base_pushed) {
			frame.base_pushed = true;
			Ref<SceneState> base = frame.state->get_base_scene_state();
			if (base.is_valid() && base->get_node_count() > 0 && scan_stack.size() < kMaxSceneNestingDepth) {
				ScanFrame bf;
				bf.state = base;
				bf.node_count = base->get_node_count();
				scan_nodes_total += bf.node_count;
				scan_stack.push_back(std::move(bf));
				continue;
			}
		}

		if (frame.node_cursor < frame.node_count) {
			const int32_t i = frame.node_cursor++;
			Ref<PackedScene> sub = frame.state->get_node_instance(i);
			if (sub.is_valid() && visited_scenes.find(sub->get_instance_id()) == visited_scenes.end()) {
				pending_scenes.push_back(sub);
			}
			_scan_scene_node(frame.state, i);
			scan_nodes_done++;
			did_work = true;
			continue;
		}

		scan_stack.pop_back();
		did_work = true;
	}

	return true;
}

Ref<ArrayMesh> DSPsoWarmer::_get_or_create_probe_mesh(uint64_t p_format_mask, bool p_compressed, bool p_has_shadow_mesh, bool p_skinned) {
	char key_buf[96];
	std::snprintf(
			key_buf,
			sizeof(key_buf),
			"%llu:%d:%d:%d",
			static_cast<unsigned long long>(p_format_mask),
			p_compressed ? 1 : 0,
			p_has_shadow_mesh ? 1 : 0,
			p_skinned ? 1 : 0);
	std::string key(key_buf);
	auto it = probe_meshes.find(key);
	if (it != probe_meshes.end()) {
		return it->second;
	}

	uint64_t eff_mask = p_format_mask;
	if (p_compressed && (eff_mask & Mesh::ARRAY_FORMAT_NORMAL) != 0) {
		eff_mask |= Mesh::ARRAY_FORMAT_TANGENT;
	}

	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);

	PackedVector3Array verts;
	verts.push_back(Vector3(-0.001f, -0.001f, 0.0f));
	verts.push_back(Vector3(0.0f, 0.001f, 0.0f));
	verts.push_back(Vector3(0.001f, -0.001f, 0.0f));
	arrays[Mesh::ARRAY_VERTEX] = verts;

	if ((eff_mask & Mesh::ARRAY_FORMAT_NORMAL) != 0) {
		PackedVector3Array normals;
		normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
		normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
		normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
		arrays[Mesh::ARRAY_NORMAL] = normals;
	}
	if ((eff_mask & Mesh::ARRAY_FORMAT_TANGENT) != 0) {
		PackedFloat32Array tangents;
		for (int i = 0; i < 3; ++i) {
			tangents.push_back(1.0f);
			tangents.push_back(0.0f);
			tangents.push_back(0.0f);
			tangents.push_back(1.0f);
		}
		arrays[Mesh::ARRAY_TANGENT] = tangents;
	}
	if ((eff_mask & Mesh::ARRAY_FORMAT_COLOR) != 0) {
		PackedColorArray colors;
		colors.push_back(Color(1.0f, 1.0f, 1.0f, 1.0f));
		colors.push_back(Color(1.0f, 1.0f, 1.0f, 1.0f));
		colors.push_back(Color(1.0f, 1.0f, 1.0f, 1.0f));
		arrays[Mesh::ARRAY_COLOR] = colors;
	}
	if ((eff_mask & Mesh::ARRAY_FORMAT_TEX_UV) != 0) {
		PackedVector2Array uvs;
		uvs.push_back(Vector2(0.0f, 0.0f));
		uvs.push_back(Vector2(0.5f, 1.0f));
		uvs.push_back(Vector2(1.0f, 0.0f));
		arrays[Mesh::ARRAY_TEX_UV] = uvs;
	}
	if ((eff_mask & Mesh::ARRAY_FORMAT_TEX_UV2) != 0) {
		PackedVector2Array uv2s;
		uv2s.push_back(Vector2(0.0f, 0.0f));
		uv2s.push_back(Vector2(0.5f, 1.0f));
		uv2s.push_back(Vector2(1.0f, 0.0f));
		arrays[Mesh::ARRAY_TEX_UV2] = uv2s;
	}
	if (p_skinned) {
		PackedInt32Array bones;
		PackedFloat32Array weights;
		for (int i = 0; i < 3; ++i) {
			bones.push_back(0);
			bones.push_back(0);
			bones.push_back(0);
			bones.push_back(0);
			weights.push_back(1.0f);
			weights.push_back(0.0f);
			weights.push_back(0.0f);
			weights.push_back(0.0f);
		}
		arrays[Mesh::ARRAY_BONES] = bones;
		arrays[Mesh::ARRAY_WEIGHTS] = weights;
	}

	PackedInt32Array indices;
	indices.push_back(0);
	indices.push_back(1);
	indices.push_back(2);
	indices.push_back(0);
	indices.push_back(2);
	indices.push_back(1);
	arrays[Mesh::ARRAY_INDEX] = indices;

	const uint64_t flags = p_compressed ? Mesh::ARRAY_FLAG_COMPRESS_ATTRIBUTES : 0ULL;
	Ref<ArrayMesh> mesh;
	mesh.instantiate();
	mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays, TypedArray<Array>(), Dictionary(), flags);

	if (p_has_shadow_mesh) {
		Array s_arrays;
		s_arrays.resize(Mesh::ARRAY_MAX);
		s_arrays[Mesh::ARRAY_VERTEX] = verts;
		if (p_skinned) {
			s_arrays[Mesh::ARRAY_BONES] = arrays[Mesh::ARRAY_BONES];
			s_arrays[Mesh::ARRAY_WEIGHTS] = arrays[Mesh::ARRAY_WEIGHTS];
		}
		s_arrays[Mesh::ARRAY_INDEX] = indices;
		Ref<ArrayMesh> sm;
		sm.instantiate();
		sm->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, s_arrays, TypedArray<Array>(), Dictionary(), flags);
		mesh->set_shadow_mesh(sm);
	}

	probe_meshes.emplace(std::move(key), mesh);
	return mesh;
}

Ref<VoxelGIData> DSPsoWarmer::_create_minimal_voxel_gi_data() {
	Ref<VoxelGIData> data;
	data.instantiate();

	PackedByteArray octree_cells;
	octree_cells.resize(32);
	octree_cells.fill(0);

	PackedByteArray data_cells;
	data_cells.resize(16);
	data_cells.fill(0);

	PackedByteArray distance_field;
	distance_field.resize(64);
	distance_field.fill(255);

	PackedInt32Array level_counts;
	level_counts.push_back(1);

	const AABB bounds(Vector3(-8.0f, -8.0f, -8.0f), Vector3(16.0f, 16.0f, 16.0f));
	const Transform3D to_cell(Basis::from_scale(Vector3(0.25f, 0.25f, 0.25f)), Vector3(2.0f, 2.0f, 2.0f));
	data->allocate(to_cell, bounds, Vector3(4.0f, 4.0f, 4.0f), octree_cells, data_cells, distance_field, level_counts);
	return data;
}

bool DSPsoWarmer::_setup_rig(Node *p_host) {
	SubViewport *sv = memnew(SubViewport);
	sv->set_name("DSPsoWarmerViewport");
	sv->set_size(Vector2i(viewport_size, viewport_size));
	sv->set_use_own_world_3d(true);
	sv->set_clear_mode(SubViewport::CLEAR_MODE_ALWAYS);
	sv->set_update_mode(SubViewport::UPDATE_DISABLED);

	Viewport *main_vp = p_host->get_viewport();
	if (main_vp != nullptr) {
		sv->set_use_hdr_2d(main_vp->is_using_hdr_2d());
		sv->set_msaa_3d(main_vp->get_msaa_3d());
		sv->set_screen_space_aa(main_vp->get_screen_space_aa());
		sv->set_use_taa(main_vp->is_using_taa());
		sv->set_scaling_3d_mode(main_vp->get_scaling_3d_mode());
		sv->set_scaling_3d_scale(main_vp->get_scaling_3d_scale());
		sv->set_use_debanding(main_vp->is_using_debanding());
		sv->set_use_occlusion_culling(main_vp->is_using_occlusion_culling());
		sv->set_anisotropic_filtering_level(main_vp->get_anisotropic_filtering_level());
		sv->set_mesh_lod_threshold(main_vp->get_mesh_lod_threshold());
		sv->set_positional_shadow_atlas_size(main_vp->get_positional_shadow_atlas_size());
		sv->set_positional_shadow_atlas_16_bits(main_vp->get_positional_shadow_atlas_16_bits());
		for (int q = 0; q < 4; ++q) {
			sv->set_positional_shadow_atlas_quadrant_subdiv(q, main_vp->get_positional_shadow_atlas_quadrant_subdiv(q));
		}
		sv->set_sdf_oversize(main_vp->get_sdf_oversize());
		sv->set_sdf_scale(main_vp->get_sdf_scale());
	}

	p_host->add_child(sv);
	sv_id = sv->get_instance_id();

	Camera3D *cam = memnew(Camera3D);
	cam->set_name("DSPsoWarmerCam");
	cam->set_current(true);
	sv->add_child(cam);

	Node3D *rig = memnew(Node3D);
	rig->set_name("DSPsoWarmerRig");
	rig->set_position(Vector3(0.0f, 0.0f, -1.5f));
	cam->add_child(rig);

	Ref<Environment> source_env = environment_override.is_valid() ? environment_override : captured_env;
	if (source_env.is_valid()) {
		WorldEnvironment *env_node = memnew(WorldEnvironment);
		env_node->set_name("DSPsoWarmerEnv");
		Ref<Environment> dup_env = source_env->duplicate();
		if (dup_env.is_valid()) {
			dup_env->set_bg_color(Color(0.0f, 0.0f, 0.0f, 1.0f));
			dup_env->set_ambient_light_color(Color(0.0f, 0.0f, 0.0f, 1.0f));
			dup_env->set_fog_light_color(Color(0.0f, 0.0f, 0.0f, 1.0f));
			env_node->set_environment(dup_env);
		}
		sv->add_child(env_node);
		env_node_id = env_node->get_instance_id();
	}

	if (include_lights) {
		DirectionalLight3D *dir = memnew(DirectionalLight3D);
		dir->set_name("DSPsoWarmerDir");
		dir->set_param(Light3D::PARAM_ENERGY, 0.001f);
		dir->set_shadow(true);
		rig->add_child(dir);
		dir_light_id = dir->get_instance_id();

		OmniLight3D *omni = memnew(OmniLight3D);
		omni->set_name("DSPsoWarmerOmni");
		omni->set_param(Light3D::PARAM_ENERGY, 0.001f);
		omni->set_param(Light3D::PARAM_RANGE, 3.0f);
		omni->set_position(Vector3(0.0f, 0.25f, 0.75f));
		omni->set_shadow(true);
		rig->add_child(omni);
		omni_light_id = omni->get_instance_id();

		SpotLight3D *spot = memnew(SpotLight3D);
		spot->set_name("DSPsoWarmerSpot");
		spot->set_param(Light3D::PARAM_ENERGY, 0.001f);
		spot->set_param(Light3D::PARAM_RANGE, 5.0f);
		spot->set_param(Light3D::PARAM_SPOT_ANGLE, 45.0f);
		spot->set_position(Vector3(0.0f, 0.25f, 0.75f));
		spot->set_shadow(true);
		if (captured_projector.is_valid()) {
			spot->set_projector(captured_projector);
		}
		rig->add_child(spot);
		spot_light_id = spot->get_instance_id();
	}

	if (has_decal) {
		Decal *decal = memnew(Decal);
		decal->set_name("DSPsoWarmerDecal");
		decal->set_size(Vector3(1.5f, 2.0f, 1.5f));
		if (captured_decal_albedo.is_valid()) {
			decal->set_texture(Decal::TEXTURE_ALBEDO, captured_decal_albedo);
		}
		rig->add_child(decal);
		decal_id = decal->get_instance_id();
	}

	Ref<VoxelGIData> vgi_data = captured_voxel_gi_data;
	if (vgi_data.is_null() && has_voxel_gi) {
		synthetic_voxel_gi_data = _create_minimal_voxel_gi_data();
		vgi_data = synthetic_voxel_gi_data;
	}
	if (vgi_data.is_valid()) {
		VoxelGI *vgi = memnew(VoxelGI);
		vgi->set_name("DSPsoWarmerVoxelGI");
		vgi->set_size(Vector3(16.0f, 16.0f, 16.0f));
		vgi->set_probe_data(vgi_data);
		rig->add_child(vgi);
		voxel_gi_id = vgi->get_instance_id();
	}

	if (has_reflection_probe) {
		ReflectionProbe *rp = memnew(ReflectionProbe);
		rp->set_name("DSPsoWarmerReflectionProbe");
		rp->set_update_mode(ReflectionProbe::UPDATE_ONCE);
		rp->set_size(Vector3(16.0f, 16.0f, 16.0f));
		rig->add_child(rp);
		reflection_probe_id = rp->get_instance_id();
	}

	bool has_skinned = false;
	bool has_multimesh = false;
	bool has_cpu_particles = false;
	bool has_gpu_particles = false;
	for (const WarmEntry &e : entries) {
		if (e.skinned) {
			has_skinned = true;
		}
		if (e.multimesh) {
			has_multimesh = true;
		}
		if (e.particle_kind == "cpu") {
			has_cpu_particles = true;
		} else if (e.particle_kind == "gpu") {
			has_gpu_particles = true;
		}
	}

	if (has_skinned) {
		Skeleton3D *skel = memnew(Skeleton3D);
		skel->set_name("DSPsoWarmerSkeleton");
		skel->add_bone("root");
		rig->add_child(skel);
		skel_id = skel->get_instance_id();

		Ref<Skin> skin;
		skin.instantiate();
		skin->add_bind(0, Transform3D());
		warmup_skin = skin;
	}

	Ref<ArrayMesh> default_mesh = _get_or_create_probe_mesh(kDefaultFormatMask, false, false, false);
	const int32_t slot_count = std::min<int32_t>(max_probes_per_frame, static_cast<int32_t>(entries.size()));
	current_batch_size = std::min<int32_t>(2, slot_count);

	for (int32_t i = 0; i < slot_count; ++i) {
		const float x_off = (static_cast<float>(i) - 0.5f * static_cast<float>(slot_count - 1)) * 0.01f;

		MeshInstance3D *mi = memnew(MeshInstance3D);
		mi->set_position(Vector3(x_off, 0.0f, 0.0f));
		mi->set_extra_cull_margin(16384.0f);
		mi->set_cast_shadows_setting(GeometryInstance3D::SHADOW_CASTING_SETTING_ON);
		mi->set_visible(false);
		rig->add_child(mi);
		mesh_probe_ids.push_back(mi->get_instance_id());

		if (has_multimesh) {
			MultiMeshInstance3D *mmi = memnew(MultiMeshInstance3D);
			mmi->set_position(Vector3(x_off, 0.0f, 0.0f));
			mmi->set_extra_cull_margin(16384.0f);
			mmi->set_cast_shadows_setting(GeometryInstance3D::SHADOW_CASTING_SETTING_ON);
			mmi->set_visible(false);
			Ref<MultiMesh> mm;
			mm.instantiate();
			mm->set_transform_format(MultiMesh::TRANSFORM_3D);
			mm->set_use_colors(true);
			mm->set_use_custom_data(true);
			mm->set_mesh(default_mesh);
			mm->set_instance_count(1);
			mm->set_instance_transform(0, Transform3D());
			mm->set_instance_color(0, Color(1.0f, 1.0f, 1.0f, 1.0f));
			mm->set_instance_custom_data(0, Color(0.0f, 0.0f, 0.0f, 1.0f));
			mmi->set_multimesh(mm);
			rig->add_child(mmi);
			multimesh_probe_ids.push_back(mmi->get_instance_id());
		}

		if (has_cpu_particles) {
			CPUParticles3D *cp = memnew(CPUParticles3D);
			cp->set_position(Vector3(x_off, 0.0f, 0.0f));
			cp->set_extra_cull_margin(16384.0f);
			cp->set_amount(1);
			cp->set_lifetime(0.5);
			cp->set_gravity(Vector3(0.0f, 0.0f, 0.0f));
			cp->set_mesh(default_mesh);
			cp->set_emitting(false);
			cp->set_visible(false);
			rig->add_child(cp);
			cpu_probe_ids.push_back(cp->get_instance_id());
		}

		if (has_gpu_particles) {
			GPUParticles3D *gp = memnew(GPUParticles3D);
			gp->set_position(Vector3(x_off, 0.0f, 0.0f));
			gp->set_extra_cull_margin(16384.0f);
			gp->set_amount(1);
			gp->set_lifetime(0.5);
			gp->set_draw_pass_mesh(0, default_mesh);
			gp->set_emitting(false);
			gp->set_visible(false);
			rig->add_child(gp);
			gpu_probe_ids.push_back(gp->get_instance_id());
		}
	}

	return true;
}

void DSPsoWarmer::_cleanup_rig() {
	if (env_node_id != 0) {
		if (WorldEnvironment *env_node = Object::cast_to<WorldEnvironment>(ObjectDB::get_instance(env_node_id))) {
			env_node->set_environment(Ref<Environment>());
		}
		env_node_id = 0;
	}
	if (spot_light_id != 0) {
		if (SpotLight3D *spot = Object::cast_to<SpotLight3D>(ObjectDB::get_instance(spot_light_id))) {
			spot->set_projector(Ref<Texture2D>());
		}
		spot_light_id = 0;
	}
	if (decal_id != 0) {
		if (Decal *decal = Object::cast_to<Decal>(ObjectDB::get_instance(decal_id))) {
			decal->set_texture(Decal::TEXTURE_ALBEDO, Ref<Texture2D>());
		}
		decal_id = 0;
	}
	if (voxel_gi_id != 0) {
		if (VoxelGI *vgi = Object::cast_to<VoxelGI>(ObjectDB::get_instance(voxel_gi_id))) {
			vgi->set_probe_data(Ref<VoxelGIData>());
		}
		voxel_gi_id = 0;
	}
	reflection_probe_id = 0;
	for (uint64_t id : mesh_probe_ids) {
		if (MeshInstance3D *mi = Object::cast_to<MeshInstance3D>(ObjectDB::get_instance(id))) {
			mi->set_material_override(Ref<Material>());
			mi->set_skin(Ref<Skin>());
			mi->set_skeleton_path(NodePath());
			mi->set_mesh(Ref<Mesh>());
		}
	}
	for (uint64_t id : multimesh_probe_ids) {
		if (MultiMeshInstance3D *mmi = Object::cast_to<MultiMeshInstance3D>(ObjectDB::get_instance(id))) {
			mmi->set_material_override(Ref<Material>());
			mmi->set_multimesh(Ref<MultiMesh>());
		}
	}
	for (uint64_t id : cpu_probe_ids) {
		if (CPUParticles3D *cp = Object::cast_to<CPUParticles3D>(ObjectDB::get_instance(id))) {
			cp->set_emitting(false);
			cp->set_material_override(Ref<Material>());
		}
	}
	for (uint64_t id : gpu_probe_ids) {
		if (GPUParticles3D *gp = Object::cast_to<GPUParticles3D>(ObjectDB::get_instance(id))) {
			gp->set_emitting(false);
			gp->set_material_override(Ref<Material>());
			gp->set_process_material(Ref<Material>());
			gp->set_draw_pass_mesh(0, Ref<Mesh>());
		}
	}
	if (sv_id != 0) {
		if (SubViewport *sv = Object::cast_to<SubViewport>(ObjectDB::get_instance(sv_id))) {
			sv->set_update_mode(SubViewport::UPDATE_DISABLED);
			if (sv->get_parent() != nullptr) {
				sv->get_parent()->remove_child(sv);
			}
			sv->queue_free();
		}
		sv_id = 0;
	}

	mesh_probe_ids.clear();
	multimesh_probe_ids.clear();
	cpu_probe_ids.clear();
	gpu_probe_ids.clear();
	spot_light_id = 0;
	omni_light_id = 0;
	dir_light_id = 0;
	skel_id = 0;
	warmup_skin.unref();
	probe_meshes.clear();
	captured_env.unref();
	captured_projector.unref();
	captured_decal_albedo.unref();
	captured_voxel_gi_data.unref();
	synthetic_voxel_gi_data.unref();
	has_decal = false;
	has_reflection_probe = false;
	has_voxel_gi = false;
}

bool DSPsoWarmer::tick(int64_t p_budget_usec) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);

	if (phase == PHASE_IDLE) {
		return false;
	}
	if (phase == PHASE_DONE) {
		_emit_finished_once();
		return true;
	}

	const int64_t start_usec = Time::get_singleton()->get_ticks_usec();
	const int64_t budget = std::max<int64_t>(0, p_budget_usec);

	if (phase == PHASE_SCANNING) {
		if (!_step_scan(start_usec, budget)) {
			return false;
		}
		if (scan_only) {
			phase = PHASE_DONE;
			_emit_finished_once();
			return true;
		}
		if (entries.empty()) {
			Viewport *vp = Object::cast_to<Viewport>(ObjectDB::get_instance(viewport_id));
			_save_cache(vp);
			phase = PHASE_DONE;
			_emit_finished_once();
			return true;
		}

		Node *host = Object::cast_to<Node>(ObjectDB::get_instance(host_id));
		if (host == nullptr || !host->is_inside_tree()) {
			cancel();
			return false;
		}
		if (!_setup_rig(host)) {
			cancel();
			return false;
		}
		phase = PHASE_WARMING;
		last_warm_tick_usec = Time::get_singleton()->get_ticks_usec();
		return false;
	}

	if (phase == PHASE_WARMING) {
		Node *host = Object::cast_to<Node>(ObjectDB::get_instance(host_id));
		SubViewport *sv = Object::cast_to<SubViewport>(ObjectDB::get_instance(sv_id));
		if (host == nullptr || !host->is_inside_tree() || sv == nullptr) {
			cancel();
			return false;
		}

		const int64_t now_usec = Time::get_singleton()->get_ticks_usec();
		if (adaptive_batching && warm_cursor > 0 && last_warm_tick_usec > 0) {
			const double frame_ms = static_cast<double>(now_usec - last_warm_tick_usec) / 1000.0;
			if (frame_ms > 200.0) {
				current_batch_size = 1;
			} else if (frame_ms > 60.0) {
				current_batch_size = std::max<int32_t>(current_batch_size - 1, 1);
			} else if (frame_ms < 25.0) {
				current_batch_size = std::min<int32_t>(current_batch_size + 1, static_cast<int32_t>(mesh_probe_ids.size()));
			}
		}
		last_warm_tick_usec = now_usec;

		const size_t remaining = entries.size() - warm_cursor;
		const size_t used = std::min<size_t>(static_cast<size_t>(current_batch_size), remaining);

		for (size_t p_idx = 0; p_idx < mesh_probe_ids.size(); ++p_idx) {
			MeshInstance3D *mi = Object::cast_to<MeshInstance3D>(ObjectDB::get_instance(mesh_probe_ids[p_idx]));
			MultiMeshInstance3D *mmi = p_idx < multimesh_probe_ids.size()
					? Object::cast_to<MultiMeshInstance3D>(ObjectDB::get_instance(multimesh_probe_ids[p_idx]))
					: nullptr;
			CPUParticles3D *cp = p_idx < cpu_probe_ids.size()
					? Object::cast_to<CPUParticles3D>(ObjectDB::get_instance(cpu_probe_ids[p_idx]))
					: nullptr;
			GPUParticles3D *gp = p_idx < gpu_probe_ids.size()
					? Object::cast_to<GPUParticles3D>(ObjectDB::get_instance(gpu_probe_ids[p_idx]))
					: nullptr;

			if (mi != nullptr) {
				mi->set_material_override(Ref<Material>());
				mi->set_visible(false);
			}
			if (mmi != nullptr) {
				mmi->set_material_override(Ref<Material>());
				mmi->set_visible(false);
			}
			if (cp != nullptr) {
				cp->set_material_override(Ref<Material>());
				cp->set_emitting(false);
				cp->set_visible(false);
			}
			if (gp != nullptr) {
				gp->set_material_override(Ref<Material>());
				gp->set_process_material(Ref<Material>());
				gp->set_emitting(false);
				gp->set_visible(false);
			}

			if (p_idx >= used) {
				continue;
			}

			const WarmEntry &e = entries[warm_cursor + p_idx];
			const GeometryInstance3D::ShadowCastingSetting shadow_setting = _material_casts_shadow(e.material)
					? static_cast<GeometryInstance3D::ShadowCastingSetting>(e.cast_shadow)
					: GeometryInstance3D::SHADOW_CASTING_SETTING_OFF;
			const GeometryInstance3D::GIMode gi_mode = static_cast<GeometryInstance3D::GIMode>(e.gi_mode);
			const bool probe_skinned = e.skinned && e.particle_kind.empty() && !e.multimesh;
			Ref<ArrayMesh> pmesh = _get_or_create_probe_mesh(e.format_mask, e.compressed, e.has_shadow_mesh, probe_skinned);

			if (e.particle_kind == "cpu" && cp != nullptr) {
				cp->set_mesh(pmesh);
				cp->set_material_override(e.material);
				cp->set_gi_mode(gi_mode);
				cp->set_cast_shadows_setting(shadow_setting);
				cp->set_emitting(true);
				cp->set_visible(true);
			} else if (e.particle_kind == "gpu" && gp != nullptr) {
				gp->set_draw_pass_mesh(0, pmesh);
				gp->set_process_material(e.process_material);
				gp->set_material_override(e.material);
				gp->set_gi_mode(gi_mode);
				gp->set_cast_shadows_setting(shadow_setting);
				gp->set_emitting(true);
				gp->set_visible(true);
			} else if (e.multimesh && mmi != nullptr && mmi->get_multimesh().is_valid()) {
				mmi->get_multimesh()->set_mesh(pmesh);
				mmi->set_material_override(e.material);
				mmi->set_gi_mode(gi_mode);
				mmi->set_cast_shadows_setting(shadow_setting);
				mmi->set_visible(true);
			} else if (mi != nullptr) {
				mi->set_mesh(pmesh);
				if (probe_skinned) {
					mi->set_skeleton_path(NodePath("../DSPsoWarmerSkeleton"));
					mi->set_skin(Object::cast_to<Skin>(warmup_skin.ptr()));
				} else {
					mi->set_skeleton_path(NodePath());
					mi->set_skin(Ref<Skin>());
				}
				mi->set_material_override(e.material);
				mi->set_gi_mode(gi_mode);
				mi->set_cast_shadows_setting(shadow_setting);
				mi->set_visible(true);
			}
		}

		sv->set_update_mode(SubViewport::UPDATE_ONCE);
		warm_cursor += used;
		if (warm_cursor >= entries.size()) {
			phase = PHASE_CLEANUP;
		}
		return false;
	}

	if (phase == PHASE_CLEANUP) {
		Viewport *vp = Object::cast_to<Viewport>(ObjectDB::get_instance(viewport_id));
		_cleanup_rig();
		entries.clear();
		seen_entry_keys.clear();
		mesh_surface_cache.clear();
		visited_scenes.clear();
		_save_cache(vp);
		phase = PHASE_DONE;
		_emit_finished_once();
		return true;
	}

	return false;
}

void DSPsoWarmer::cancel() {
	_cleanup_rig();
	pending_scenes.clear();
	scan_stack.clear();
	visited_scenes.clear();
	mesh_surface_cache.clear();
	seen_entry_keys.clear();
	entries.clear();
	host_id = 0;
	viewport_id = 0;
	scan_nodes_done = 0;
	scan_nodes_total = 0;
	warm_cursor = 0;
	permutation_count = 0;
	current_batch_size = 2;
	last_warm_tick_usec = 0;
	scan_only = false;
	finished_emitted = false;
	skipped_from_cache = false;
	has_decal = false;
	has_reflection_probe = false;
	has_voxel_gi = false;
	synthetic_voxel_gi_data.unref();
	active_scenes_key = String();
	phase = PHASE_IDLE;
}

} // namespace godot
