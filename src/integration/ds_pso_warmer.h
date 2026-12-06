// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/packed_scene.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/scene_state.hpp>
#include <godot_cpp/classes/viewport.hpp>
#include <godot_cpp/core/binder_common.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/variant/vector2i.hpp>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace godot {

class Environment;
class Texture2D;
class VoxelGIData;

// Frame-budgeted offscreen PSO warmup helper for D3D12/Vulkan PackedScenes.
//
// Phase 1 (PHASE_SCANNING): Walks SceneState entries and nested sub-scenes
// under a wall-clock microsecond budget without instantiating the level,
// collecting unique material, vertex-format, shadow-mesh, skinning,
// multimesh, GI-mode, and GPUParticles3D permutations.
// Phase 2 (PHASE_WARMING): Renders small 1-triangle probe batches into an
// isolated offscreen SubViewport mirroring the target Viewport's flags so the
// driver compiles PSOs incrementally across frames.
// Phase 3 (PHASE_CLEANUP): Detaches shared resources, frees the offscreen
// SubViewport, and writes a hardware/settings fingerprint cache.
//
// All tree operations run on the main thread; no Godot objects are stored at
// file scope; tree-owned nodes are tracked by ObjectID, never raw pointers.
class DSPsoWarmer : public RefCounted {
	GDCLASS(DSPsoWarmer, RefCounted);

public:
	enum Phase {
		PHASE_IDLE = 0,
		PHASE_SCANNING = 1,
		PHASE_WARMING = 2,
		PHASE_CLEANUP = 3,
		PHASE_DONE = 4,
	};

	DSPsoWarmer();
	~DSPsoWarmer();

	bool start(Node *p_host, const TypedArray<PackedScene> &p_scenes, bool p_force = false);
	bool start_scan_only(const TypedArray<PackedScene> &p_scenes);
	bool tick(int64_t p_budget_usec = 4000);
	void cancel();

	bool is_done() const;
	Phase get_phase() const;
	Vector2i get_scan_progress() const;
	Vector2i get_warm_progress() const;
	int32_t get_permutation_count() const;
	bool was_skipped_from_cache() const;

	String compute_fingerprint(Viewport *p_viewport = nullptr) const;
	bool is_cache_warm(Viewport *p_viewport = nullptr, const TypedArray<PackedScene> &p_scenes = TypedArray<PackedScene>()) const;
	void clear_cache() const;

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	void _save_cache_for_scenes_for_testing(Viewport *p_viewport, const TypedArray<PackedScene> &p_scenes);
#endif

	void set_viewport_size(int32_t p_size);
	int32_t get_viewport_size() const;

	void set_max_probes_per_frame(int32_t p_count);
	int32_t get_max_probes_per_frame() const;

	void set_adaptive_batching(bool p_enabled);
	bool get_adaptive_batching() const;

	void set_include_lights(bool p_enabled);
	bool get_include_lights() const;

	void set_cache_path(const String &p_path);
	String get_cache_path() const;

	void set_environment_override(const Ref<Environment> &p_env);
	Ref<Environment> get_environment_override() const;

	void set_scan_spawnable_scenes(bool p_enabled);
	bool get_scan_spawnable_scenes() const;

protected:
	static void _bind_methods();

private:
	struct ScanFrame {
		Ref<SceneState> state;
		int32_t node_cursor = 0;
		int32_t node_count = 0;
		bool base_pushed = false;
	};

	struct MeshSurfaceInfo {
		uint64_t format_mask = 0;
		bool compressed = false;
		bool has_shadow_mesh = false;
		bool skinned = false;
		Ref<Material> material;
	};

	struct WarmEntry {
		Ref<Material> material;
		Ref<Material> process_material;
		uint64_t format_mask = 0;
		bool compressed = false;
		bool has_shadow_mesh = false;
		bool skinned = false;
		bool multimesh = false;
		int32_t gi_mode = 1;
		int32_t cast_shadow = 1;
		std::string particle_kind;
	};

	int32_t viewport_size = 256;
	int32_t max_probes_per_frame = 4;
	bool adaptive_batching = true;
	bool include_lights = true;
	String cache_path = "user://ds_pso_warmup_cache.cfg";
	Ref<Environment> environment_override;
	bool scan_spawnable_scenes = true;

	Phase phase = PHASE_IDLE;
	bool scan_only = false;
	bool finished_emitted = false;
	bool skipped_from_cache = false;

	uint64_t host_id = 0;
	uint64_t viewport_id = 0;
	uint64_t sv_id = 0;
	uint64_t env_node_id = 0;
	uint64_t spot_light_id = 0;
	uint64_t omni_light_id = 0;
	uint64_t dir_light_id = 0;
	uint64_t decal_id = 0;
	uint64_t voxel_gi_id = 0;
	uint64_t reflection_probe_id = 0;
	uint64_t skel_id = 0;

	std::vector<uint64_t> mesh_probe_ids;
	std::vector<uint64_t> multimesh_probe_ids;
	std::vector<uint64_t> cpu_probe_ids;
	std::vector<uint64_t> gpu_probe_ids;

	std::vector<Ref<PackedScene>> pending_scenes;
	std::vector<ScanFrame> scan_stack;
	std::unordered_set<uint64_t> visited_scenes;
	std::unordered_map<uint64_t, std::vector<MeshSurfaceInfo>> mesh_surface_cache;
	std::unordered_map<std::string, size_t> seen_entry_keys;
	std::vector<WarmEntry> entries;
	Ref<Environment> captured_env;
	Ref<Texture2D> captured_projector;
	Ref<Texture2D> captured_decal_albedo;
	Ref<VoxelGIData> captured_voxel_gi_data;
	bool has_decal = false;
	bool has_reflection_probe = false;
	bool has_voxel_gi = false;
	Ref<VoxelGIData> synthetic_voxel_gi_data;
	String active_scenes_key;

	std::unordered_map<std::string, Ref<ArrayMesh>> probe_meshes;
	Ref<Resource> warmup_skin;

	int64_t scan_nodes_done = 0;
	int64_t scan_nodes_total = 0;
	size_t warm_cursor = 0;
	int32_t permutation_count = 0;
	int32_t current_batch_size = 2;
	int64_t last_warm_tick_usec = 0;

	static std::string _material_pso_key(const Ref<Material> &p_mat, int p_depth = 0);
	static bool _material_casts_shadow(const Ref<Material> &p_mat);
	const std::vector<MeshSurfaceInfo> &_get_mesh_surface_info(const Ref<Mesh> &p_mesh);

	void _scan_scene_node(const Ref<SceneState> &p_state, int32_t p_node_idx);
	void _register_mesh_surfaces(
			const Ref<Mesh> &p_mesh,
			const std::unordered_map<int32_t, Ref<Material>> &p_surface_overrides,
			const Ref<Material> &p_mat_override,
			const Ref<Material> &p_mat_overlay,
			bool p_node_skinned,
			bool p_is_multimesh,
			int32_t p_gi_mode,
			int32_t p_cast_shadow,
			const std::string &p_particle_kind,
			const Ref<Material> &p_process_mat);
	void _register_entry(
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
			bool p_allow_default_material = false);

	bool _step_scan(int64_t p_start_usec, int64_t p_budget);
	bool _setup_rig(Node *p_host);
	Ref<ArrayMesh> _get_or_create_probe_mesh(uint64_t p_format_mask, bool p_compressed, bool p_has_shadow_mesh, bool p_skinned);
	static String _compute_scenes_key(const TypedArray<PackedScene> &p_scenes);
	static Ref<VoxelGIData> _create_minimal_voxel_gi_data();
	void _cleanup_rig();
	void _save_cache(Viewport *p_viewport) const;
	void _emit_finished_once();
};

} // namespace godot

VARIANT_ENUM_CAST(godot::DSPsoWarmer::Phase);
