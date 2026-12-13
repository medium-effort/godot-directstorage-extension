// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/packed_scene.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/classes/scene_state.hpp>
#include <godot_cpp/core/binder_common.hpp>
#include <godot_cpp/variant/node_path.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>
#include <godot_cpp/variant/vector2i.hpp>

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace godot {

// Frame-sliced 3-phase scene mounting pipeline for large scenes.
//
// Phase 1 (PHASE_INSTANTIATING): Incrementally builds PackedScene nodes from
// SceneState on the main thread under a wall-clock microsecond budget.
// Phase 2 (PHASE_ATTACHING): Detaches independent branches off-tree (recursing
// through scriptless containers up to max_slice_depth), attaches the root, then
// moves branches to their target parents in O(1) per node under the budget.
// Phase 3 (PHASE_REVEALING): When staged_reveal is true, reveals attached leaf
// branches at most max_reveals_per_tick per tick to spread GPU PSO work.
//
// All tree operations run on the main thread; no Godot objects are stored at
// file scope; tree-owned nodes are tracked by ObjectID, never raw pointers.
class DSSceneSlicer : public RefCounted {
	GDCLASS(DSSceneSlicer, RefCounted);

public:
	enum Phase {
		PHASE_IDLE = 0,
		PHASE_INSTANTIATING = 1,
		PHASE_ATTACHING = 2,
		PHASE_REVEALING = 3,
		PHASE_DONE = 4,
	};

	DSSceneSlicer();
	~DSSceneSlicer();

	bool start(Node *p_parent, const Ref<PackedScene> &p_packed, bool p_staged_reveal = false);
	bool start_from_node(Node *p_parent, Node *p_root, bool p_staged_reveal = false);
	bool start_instantiate_only(const Ref<PackedScene> &p_packed);
	bool tick(int64_t p_budget_usec = 4000);
	bool is_done() const;
	Phase get_phase() const;
	Vector2i get_instantiate_progress() const;
	Vector2i get_progress() const;
	Vector2i get_reveal_progress() const;
	Node *get_root() const;
	Node *take_root();
	void cancel();

	void set_slice_instantiate(bool p_enabled);
	bool get_slice_instantiate() const;

	// When true, a root attached directly under the SceneTree root becomes
	// current_scene in its tree_entered callback, before any _ready runs. With
	// any other parent the flag is ignored and a warning is printed.
	void set_current_scene_on_attach(bool p_enabled);
	bool get_current_scene_on_attach() const;

	void set_max_slice_depth(int32_t p_depth);
	int32_t get_max_slice_depth() const;

	void set_slice_scripted_containers(bool p_enabled);
	bool get_slice_scripted_containers() const;

	void set_max_reveals_per_tick(int32_t p_count);
	int32_t get_max_reveals_per_tick() const;

protected:
	static void _bind_methods();

private:
	struct PropertyTestKey {
		StringName name;
		Variant::Type value_type = Variant::NIL;

		bool operator==(const PropertyTestKey &p_other) const {
			return value_type == p_other.value_type && name == p_other.name;
		}
	};

	struct PropertyTestKeyHash {
		size_t operator()(const PropertyTestKey &p_key) const {
			return static_cast<size_t>(p_key.name.hash()) ^ (static_cast<size_t>(p_key.value_type) * 2654435761u);
		}
	};

	struct NodePropertyCacheKey {
		StringName node_class;
		uint64_t script_id = 0;

		bool operator==(const NodePropertyCacheKey &p_other) const {
			return script_id == p_other.script_id && node_class == p_other.node_class;
		}
	};

	struct NodePropertyCacheKeyHash {
		size_t operator()(const NodePropertyCacheKey &p_key) const {
			size_t hash = static_cast<size_t>(p_key.node_class.hash());
			hash ^= static_cast<size_t>(p_key.script_id) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
			return hash;
		}
	};

	struct NodePropertyCache {
		std::unordered_map<PropertyTestKey, bool, PropertyTestKeyHash> node_path_results;
	};

	struct NodePropertyLookup {
		NodePropertyCache *cache = nullptr;
		bool resolved = false;
	};

	struct InstFrame {
		struct DeferredNodePath {
			uint64_t base_id = 0;
			StringName property;
			Variant value;
		};

		Ref<PackedScene> packed_scene;
		Ref<SceneState> state;
		int32_t parent_frame_node_idx = -1;
		bool is_base_scene = false;
		int32_t node_cursor = 0;
		int32_t node_count = 0;
		int32_t deferred_path_cursor = 0;
		int32_t conn_cursor = 0;
		int32_t conn_count = 0;
		bool base_pushed = false;
		bool local_setup_done = false;
		std::vector<uint64_t> created_nodes;
		std::unordered_map<uint64_t, Ref<Resource>> local_resources;
		std::unordered_set<uint64_t> visiting_resources;
		std::vector<DeferredNodePath> deferred_node_paths;
		std::vector<Ref<Resource>> pending_local_setup;
	};

	struct ParkedEntry {
		uint64_t parent_id = 0;
		uint64_t child_id = 0;
		uint64_t original_owner_id = 0;
	};

	struct RevealEntry {
		uint64_t child_id = 0;
		bool original_visible = true;
	};

	uint64_t target_parent_id = 0;
	uint64_t root_id = 0;
	Node *pending = nullptr;
	Node *building_root = nullptr;
	Phase phase = PHASE_IDLE;
	bool finished_emitted = false;
	bool staged_reveal = false;
	bool instantiate_only = false;
	bool slice_instantiate = true;
	bool current_scene_on_attach = false;
	int32_t max_slice_depth = 4;
	bool slice_scripted_containers = false;
	int32_t max_reveals_per_tick = 2;

	std::vector<InstFrame> inst_stack;
	int64_t inst_done = 0;
	int64_t inst_total = 0;

	std::unordered_map<NodePropertyCacheKey, NodePropertyCache, NodePropertyCacheKeyHash> node_property_caches;
	std::unordered_map<uint64_t, bool> script_dynamic_property_cache;
	std::unordered_set<uint64_t> non_local_resources;

	std::vector<ParkedEntry> attach_queue;
	size_t attach_cursor = 0;

	std::vector<RevealEntry> reveal_queue;
	size_t reveal_cursor = 0;

	static bool _get_node_visible(Node *p_node, bool &r_visible);
	static void _set_node_visible(Node *p_node, bool p_visible);
	static int64_t _count_scene_nodes(const Ref<SceneState> &p_state, int p_depth = 0);
	NodePropertyCache *_get_node_property_cache(Node *p_node);
	bool _is_node_path_property(Node *p_node, const StringName &p_prop_name, const Variant &p_val, NodePropertyLookup &p_lookup);

	Variant _remap_local_resource(const Variant &p_value, InstFrame &p_frame, int p_depth = 0);
	Variant _remap_local_resource_impl(const Variant &p_value, InstFrame &p_frame, int p_depth, bool &r_changed);
	bool _step_instantiate(int64_t p_start_usec, int64_t p_budget);
	bool _prepare_attach_from_root(Node *p_target_parent, Node *p_root);
	void _collect_parked_branches(Node *p_parent, int32_t p_depth);
	void _assign_current_scene_on_enter();
	void _complete_or_emit_finished();
};

} // namespace godot

VARIANT_ENUM_CAST(godot::DSSceneSlicer::Phase);
