// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_scene_slicer.h"

#include <godot_cpp/classes/animation_node.hpp>
#include <godot_cpp/classes/animation_node_state_machine.hpp>
#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/canvas_item.hpp>
#include <godot_cpp/classes/instance_placeholder.hpp>
#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/scene_tree.hpp>
#include <godot_cpp/classes/script.hpp>
#include <godot_cpp/classes/thread.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/window.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/callable.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <atomic>
#include <utility>

namespace godot {

namespace {

constexpr int kMaxSceneNestingDepth = 32;

std::atomic<bool> g_scripted_split_warned{ false };

void warn_scripted_container_split(Node *p_container) {
	if (p_container == nullptr) {
		return;
	}
	bool expected = false;
	if (!g_scripted_split_warned.compare_exchange_strong(expected, true)) {
		return;
	}
	UtilityFunctions::push_warning(String("DSSceneSlicer: slice_scripted_containers is enabled; splitting scripted container \"")
			+ String(p_container->get_name()) + "[" + p_container->get_class() + "]"
			+ "\" across attach ticks. Scripts must not assume children exist in _ready() or @onready; guard child lookups or defer wiring until the mount completes. If this scene's scripts are not written for deferred children, leave slice_scripted_containers disabled (the default) so scripted subtrees stay atomic.");
}

bool is_node_class_name(const String &p_class_name) {
	if (p_class_name.is_empty()) {
		return false;
	}
	if (p_class_name == "Node") {
		return true;
	}
	StringName sn(p_class_name);
	return ClassDB::class_exists(sn) && ClassDB::is_parent_class(sn, StringName("Node"));
}

// Writes one remapped property onto a duplicated resource.
//
// AnimationNodeStateMachine exposes each state's node as "states/<name>/node",
// and that setter is add-only (AnimationNodeStateMachine::add_node), which
// refuses a name it already holds. Re-applying it to a duplicate therefore
// fails with "Condition states.has(p_name) is true", and because add_node
// returns before storing anything the duplicate keeps pointing at the shared
// original node, so a scene-local animation graph silently stays shared.
// Route that one shape through replace_node, which is the setter the property
// was meant to model.
void set_duplicated_resource_property(const Ref<Resource> &p_resource, const StringName &p_prop_name, const Variant &p_value) {
	AnimationNodeStateMachine *state_machine = Object::cast_to<AnimationNodeStateMachine>(p_resource.ptr());
	if (state_machine != nullptr) {
		const String prop = p_prop_name;
		if (prop.begins_with("states/") && prop.ends_with("/node") && prop.length() > 12) {
			const StringName state_name = prop.substr(7, prop.length() - 12);
			const Ref<AnimationNode> node = p_value;
			if (node.is_valid() && state_machine->has_node(state_name)) {
				state_machine->replace_node(state_name, node);
				return;
			}
		}
	}
	p_resource->set(p_prop_name, p_value);
}

} // namespace

void DSSceneSlicer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start", "parent", "packed", "staged_reveal"), &DSSceneSlicer::start, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("start_from_node", "parent", "root", "staged_reveal"), &DSSceneSlicer::start_from_node, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("start_instantiate_only", "packed"), &DSSceneSlicer::start_instantiate_only);
	ClassDB::bind_method(D_METHOD("tick", "budget_usec"), &DSSceneSlicer::tick, DEFVAL(4000));
	ClassDB::bind_method(D_METHOD("is_done"), &DSSceneSlicer::is_done);
	ClassDB::bind_method(D_METHOD("get_phase"), &DSSceneSlicer::get_phase);
	ClassDB::bind_method(D_METHOD("get_instantiate_progress"), &DSSceneSlicer::get_instantiate_progress);
	ClassDB::bind_method(D_METHOD("get_progress"), &DSSceneSlicer::get_progress);
	ClassDB::bind_method(D_METHOD("get_reveal_progress"), &DSSceneSlicer::get_reveal_progress);
	ClassDB::bind_method(D_METHOD("get_root"), &DSSceneSlicer::get_root);
	ClassDB::bind_method(D_METHOD("take_root"), &DSSceneSlicer::take_root);
	ClassDB::bind_method(D_METHOD("cancel"), &DSSceneSlicer::cancel);

	ClassDB::bind_method(D_METHOD("set_slice_instantiate", "enabled"), &DSSceneSlicer::set_slice_instantiate);
	ClassDB::bind_method(D_METHOD("get_slice_instantiate"), &DSSceneSlicer::get_slice_instantiate);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "slice_instantiate"), "set_slice_instantiate", "get_slice_instantiate");

	ClassDB::bind_method(D_METHOD("set_current_scene_on_attach", "enabled"), &DSSceneSlicer::set_current_scene_on_attach);
	ClassDB::bind_method(D_METHOD("get_current_scene_on_attach"), &DSSceneSlicer::get_current_scene_on_attach);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "current_scene_on_attach"), "set_current_scene_on_attach", "get_current_scene_on_attach");

	ClassDB::bind_method(D_METHOD("set_max_slice_depth", "depth"), &DSSceneSlicer::set_max_slice_depth);
	ClassDB::bind_method(D_METHOD("get_max_slice_depth"), &DSSceneSlicer::get_max_slice_depth);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_slice_depth"), "set_max_slice_depth", "get_max_slice_depth");

	ClassDB::bind_method(D_METHOD("set_slice_scripted_containers", "enabled"), &DSSceneSlicer::set_slice_scripted_containers);
	ClassDB::bind_method(D_METHOD("get_slice_scripted_containers"), &DSSceneSlicer::get_slice_scripted_containers);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "slice_scripted_containers"), "set_slice_scripted_containers", "get_slice_scripted_containers");

	ClassDB::bind_method(D_METHOD("set_max_reveals_per_tick", "count"), &DSSceneSlicer::set_max_reveals_per_tick);
	ClassDB::bind_method(D_METHOD("get_max_reveals_per_tick"), &DSSceneSlicer::get_max_reveals_per_tick);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_reveals_per_tick"), "set_max_reveals_per_tick", "get_max_reveals_per_tick");

	BIND_ENUM_CONSTANT(PHASE_IDLE);
	BIND_ENUM_CONSTANT(PHASE_INSTANTIATING);
	BIND_ENUM_CONSTANT(PHASE_ATTACHING);
	BIND_ENUM_CONSTANT(PHASE_REVEALING);
	BIND_ENUM_CONSTANT(PHASE_DONE);

	ADD_SIGNAL(MethodInfo("finished"));
}

DSSceneSlicer::DSSceneSlicer() {}

DSSceneSlicer::~DSSceneSlicer() {
	cancel();
}

void DSSceneSlicer::set_slice_instantiate(bool p_enabled) {
	slice_instantiate = p_enabled;
}

bool DSSceneSlicer::get_slice_instantiate() const {
	return slice_instantiate;
}

void DSSceneSlicer::set_current_scene_on_attach(bool p_enabled) {
	current_scene_on_attach = p_enabled;
}

bool DSSceneSlicer::get_current_scene_on_attach() const {
	return current_scene_on_attach;
}

void DSSceneSlicer::set_max_slice_depth(int32_t p_depth) {
	max_slice_depth = std::clamp(p_depth, 1, 32);
}

int32_t DSSceneSlicer::get_max_slice_depth() const {
	return max_slice_depth;
}

void DSSceneSlicer::set_slice_scripted_containers(bool p_enabled) {
	slice_scripted_containers = p_enabled;
}

bool DSSceneSlicer::get_slice_scripted_containers() const {
	return slice_scripted_containers;
}

void DSSceneSlicer::set_max_reveals_per_tick(int32_t p_count) {
	max_reveals_per_tick = std::max<int32_t>(0, p_count);
}

int32_t DSSceneSlicer::get_max_reveals_per_tick() const {
	return max_reveals_per_tick;
}

bool DSSceneSlicer::_get_node_visible(Node *p_node, bool &r_visible) {
	if (Node3D *n3d = Object::cast_to<Node3D>(p_node)) {
		r_visible = n3d->is_visible();
		return true;
	}
	if (CanvasItem *ci = Object::cast_to<CanvasItem>(p_node)) {
		r_visible = ci->is_visible();
		return true;
	}
	return false;
}

void DSSceneSlicer::_set_node_visible(Node *p_node, bool p_visible) {
	if (Node3D *n3d = Object::cast_to<Node3D>(p_node)) {
		n3d->set_visible(p_visible);
	} else if (CanvasItem *ci = Object::cast_to<CanvasItem>(p_node)) {
		ci->set_visible(p_visible);
	}
}

int64_t DSSceneSlicer::_count_scene_nodes(const Ref<SceneState> &p_state, int p_depth) {
	if (p_state.is_null() || p_depth >= kMaxSceneNestingDepth) {
		return 0;
	}
	int64_t total_nodes = 0;
	Ref<SceneState> base = p_state->get_base_scene_state();
	if (base.is_valid()) {
		total_nodes += _count_scene_nodes(base, p_depth + 1);
	}
	const int32_t nc = p_state->get_node_count();
	for (int32_t i = 0; i < nc; ++i) {
		total_nodes++;
		Ref<PackedScene> sub = p_state->get_node_instance(i);
		if (sub.is_valid() && sub->get_state().is_valid()) {
			total_nodes += _count_scene_nodes(sub->get_state(), p_depth + 1);
		}
	}
	return total_nodes;
}

DSSceneSlicer::NodePropertyCache *DSSceneSlicer::_get_node_property_cache(Node *p_node) {
	NodePropertyCacheKey key;
	key.node_class = StringName(p_node->get_class());
	const Variant script_var = p_node->get_script();
	if (script_var.get_type() == Variant::OBJECT) {
		Object *script_obj = script_var;
		if (script_obj != nullptr) {
			key.script_id = script_obj->get_instance_id();
			Script *script = Object::cast_to<Script>(script_obj);
			if (script != nullptr) {
				auto dynamic_it = script_dynamic_property_cache.find(key.script_id);
				bool is_dynamic = false;
				if (dynamic_it != script_dynamic_property_cache.end()) {
					is_dynamic = dynamic_it->second;
				} else {
					const TypedArray<Dictionary> methods = script->get_script_method_list();
					for (int64_t i = 0; i < methods.size(); ++i) {
						const Dictionary method = methods[i];
						const StringName method_name = method.get("name", StringName());
						if (method_name == StringName("_get_property_list") || method_name == StringName("_validate_property")) {
							is_dynamic = true;
							break;
						}
					}
					script_dynamic_property_cache.emplace(key.script_id, is_dynamic);
				}
				if (is_dynamic) {
					return nullptr;
				}
			}
		}
	}
	return &node_property_caches[key];
}

bool DSSceneSlicer::_is_node_path_property(Node *p_node, const StringName &p_prop_name, const Variant &p_val, NodePropertyLookup &p_lookup) {
	const Variant::Type vt = p_val.get_type();
	if (vt != Variant::NODE_PATH && vt != Variant::ARRAY && vt != Variant::DICTIONARY) {
		return false;
	}
	// Object::get_property_list() exposes metadata as "metadata/<key>" with the
	// value's own type and never a node conversion hint. SceneState applies
	// metadata after this check runs, so it is not in the list yet either.
	if (String(p_prop_name).begins_with("metadata/")) {
		return false;
	}
	if (!p_lookup.resolved) {
		p_lookup.cache = _get_node_property_cache(p_node);
		p_lookup.resolved = true;
	}
	NodePropertyCache *p_cache = p_lookup.cache;
	PropertyTestKey key;
	key.name = p_prop_name;
	key.value_type = vt;
	if (p_cache != nullptr) {
		auto cached = p_cache->node_path_results.find(key);
		if (cached != p_cache->node_path_results.end()) {
			return cached->second;
		}
	}
	TypedArray<Dictionary> prop_list = p_node->get_property_list();
	const int64_t count = prop_list.size();
	bool found = false;
	bool result = false;
	for (int64_t i = 0; i < count; ++i) {
		Dictionary d = prop_list[i];
		if (StringName(d["name"]) != p_prop_name) {
			continue;
		}
		found = true;
		const int prop_type = d["type"];
		const int hint = d["hint"];
		const String hint_str = d["hint_string"];
		if (vt == Variant::NODE_PATH) {
			result = prop_type == Variant::OBJECT && (hint == PROPERTY_HINT_NODE_TYPE || is_node_class_name(hint_str));
		} else if (vt == Variant::ARRAY && prop_type == Variant::ARRAY) {
			if (hint == PROPERTY_HINT_ARRAY_TYPE && is_node_class_name(hint_str)) {
				result = true;
			} else if (hint == PROPERTY_HINT_TYPE_STRING) {
				const int colon = hint_str.find(":");
				if (colon >= 0 && is_node_class_name(hint_str.substr(colon + 1))) {
					result = true;
				}
			}
		} else if (vt == Variant::DICTIONARY && prop_type == Variant::DICTIONARY) {
			if (hint == PROPERTY_HINT_DICTIONARY_TYPE || hint == PROPERTY_HINT_TYPE_STRING) {
				PackedStringArray parts = hint_str.split(";");
				for (int64_t p = 0; p < parts.size(); ++p) {
					String elem = parts[p];
					const int colon = elem.find(":");
					if (colon >= 0) {
						elem = elem.substr(colon + 1);
					}
					if (is_node_class_name(elem)) {
						result = true;
						break;
					}
				}
			}
		}
		break;
	}
	// Only cache properties that actually resolved against the node's list;
	// dynamic properties may not exist yet on an earlier instance and must be
	// re-queried rather than remembered as absent.
	if (found && p_cache != nullptr) {
		p_cache->node_path_results.emplace(key, result);
	}
	return result;
}

Variant DSSceneSlicer::_remap_local_resource(const Variant &p_value, InstFrame &p_frame, int p_depth) {
	bool changed = false;
	return _remap_local_resource_impl(p_value, p_frame, p_depth, changed);
}

Variant DSSceneSlicer::_remap_local_resource_impl(const Variant &p_value, InstFrame &p_frame, int p_depth, bool &r_changed) {
	r_changed = false;
	if (p_depth >= 16) {
		return p_value;
	}
	if (p_value.get_type() == Variant::OBJECT) {
		Ref<Resource> res = p_value;
		if (res.is_null()) {
			return p_value;
		}
		const uint64_t id = res->get_instance_id();
		auto it = p_frame.local_resources.find(id);
		if (it != p_frame.local_resources.end()) {
			r_changed = true;
			return it->second;
		}
		if (non_local_resources.count(id) > 0) {
			return p_value;
		}
		if (p_frame.visiting_resources.count(id) > 0) {
			return p_value;
		}
		if (res->is_class("PackedScene") || res->is_class("Script")) {
			non_local_resources.insert(id);
			return p_value;
		}
		if (!res->is_local_to_scene()) {
			const String res_path = res->get_path();
			// External standalone resources (without "::" sub-resource marker) and leaf
			// GPU/media resources cannot carry scene-local sub-resources; skipping them
			// avoids expensive property inspection and RenderingServer buffer readbacks.
			if ((!res_path.is_empty() && !res_path.contains("::")) ||
					res->is_class("Texture") ||
					res->is_class("Shader") ||
					res->is_class("Shape3D") ||
					res->is_class("Shape2D") ||
					res->is_class("AudioStream") ||
					res->is_class("Font")) {
				non_local_resources.insert(id);
				return p_value;
			}
		}

		struct VisitingGuard {
			std::unordered_set<uint64_t> &set;
			uint64_t key;
			VisitingGuard(std::unordered_set<uint64_t> &p_set, uint64_t p_key) : set(p_set), key(p_key) {
				set.insert(key);
			}
			~VisitingGuard() {
				set.erase(key);
			}
		} guard(p_frame.visiting_resources, id);

		auto should_scan_prop = [](const Dictionary &p_prop, StringName &r_name) -> bool {
			const int usage = p_prop.get("usage", 0);
			if ((usage & PROPERTY_USAGE_STORAGE) == 0) {
				return false;
			}
			r_name = p_prop.get("name", StringName());
			if (r_name == StringName("script") ||
					r_name == StringName("resource_local_to_scene") ||
					r_name == StringName("resource_path") ||
					r_name == StringName("resource_name") ||
					r_name == StringName("_surfaces")) {
				return false;
			}
			const int prop_type = p_prop.get("type", Variant::NIL);
			return prop_type == Variant::OBJECT ||
					prop_type == Variant::ARRAY ||
					prop_type == Variant::DICTIONARY ||
					prop_type == Variant::NIL;
		};

		if (res->is_local_to_scene()) {
			Ref<Resource> dup = res->duplicate();
			if (dup.is_null()) {
				return p_value;
			}
			p_frame.local_resources.emplace(id, dup);
			p_frame.pending_local_setup.push_back(dup);

			if (ArrayMesh *dup_am = Object::cast_to<ArrayMesh>(dup.ptr())) {
				const int32_t sc = dup_am->get_surface_count();
				for (int32_t s = 0; s < sc; ++s) {
					Ref<Material> mat = dup_am->surface_get_material(s);
					if (mat.is_valid()) {
						bool mat_changed = false;
						Variant remapped = _remap_local_resource_impl(mat, p_frame, p_depth + 1, mat_changed);
						if (mat_changed) {
							dup_am->surface_set_material(s, remapped);
						}
					}
				}
			}

			TypedArray<Dictionary> props = dup->get_property_list();
			for (int64_t i = 0; i < props.size(); ++i) {
				StringName prop_name;
				if (!should_scan_prop(props[i], prop_name)) {
					continue;
				}
				Variant sub_val = dup->get(prop_name);
				const Variant::Type vt = sub_val.get_type();
				if (vt != Variant::OBJECT && vt != Variant::ARRAY && vt != Variant::DICTIONARY) {
					continue;
				}
				bool sub_changed = false;
				Variant remapped = _remap_local_resource_impl(sub_val, p_frame, p_depth + 1, sub_changed);
				if (sub_changed) {
					set_duplicated_resource_property(dup, prop_name, remapped);
				}
			}

			r_changed = true;
			return dup;
		}

		std::vector<std::pair<int32_t, Ref<Material>>> changed_surfaces;
		if (ArrayMesh *am = Object::cast_to<ArrayMesh>(res.ptr())) {
			const int32_t sc = am->get_surface_count();
			for (int32_t s = 0; s < sc; ++s) {
				Ref<Material> mat = am->surface_get_material(s);
				if (mat.is_valid()) {
					bool mat_changed = false;
					Variant remapped = _remap_local_resource_impl(mat, p_frame, p_depth + 1, mat_changed);
					if (mat_changed) {
						changed_surfaces.emplace_back(s, Ref<Material>(remapped));
					}
				}
			}
		}

		std::vector<std::pair<StringName, Variant>> changed_props;
		TypedArray<Dictionary> props = res->get_property_list();
		for (int64_t i = 0; i < props.size(); ++i) {
			StringName prop_name;
			if (!should_scan_prop(props[i], prop_name)) {
				continue;
			}
			Variant sub_val = res->get(prop_name);
			const Variant::Type vt = sub_val.get_type();
			if (vt != Variant::OBJECT && vt != Variant::ARRAY && vt != Variant::DICTIONARY) {
				continue;
			}
			bool sub_changed = false;
			Variant remapped = _remap_local_resource_impl(sub_val, p_frame, p_depth + 1, sub_changed);
			if (sub_changed) {
				changed_props.emplace_back(prop_name, remapped);
			}
		}

		if (changed_props.empty() && changed_surfaces.empty()) {
			non_local_resources.insert(id);
			return p_value;
		}

		Ref<Resource> dup = res->duplicate();
		if (dup.is_null()) {
			return p_value;
		}
		if (ArrayMesh *dup_am = Object::cast_to<ArrayMesh>(dup.ptr())) {
			for (const auto &kv : changed_surfaces) {
				dup_am->surface_set_material(kv.first, kv.second);
			}
		}
		for (const auto &kv : changed_props) {
			set_duplicated_resource_property(dup, kv.first, kv.second);
		}
		p_frame.local_resources.emplace(id, dup);
		p_frame.pending_local_setup.push_back(dup);
		r_changed = true;
		return dup;
	}
	if (p_value.get_type() == Variant::ARRAY) {
		Array src = p_value;
		Array dup;
		for (int64_t i = 0; i < src.size(); ++i) {
			const Variant::Type elem_type = src[i].get_type();
			if (elem_type == Variant::OBJECT || elem_type == Variant::ARRAY || elem_type == Variant::DICTIONARY) {
				bool elem_changed = false;
				Variant remapped = _remap_local_resource_impl(src[i], p_frame, p_depth + 1, elem_changed);
				if (elem_changed) {
					if (!r_changed) {
						dup = src.duplicate();
						r_changed = true;
					}
					dup[i] = remapped;
				}
			}
		}
		return r_changed ? Variant(dup) : p_value;
	}
	if (p_value.get_type() == Variant::DICTIONARY) {
		Dictionary src = p_value;
		Dictionary dup;
		Array keys = src.keys();
		for (int64_t i = 0; i < keys.size(); ++i) {
			Variant k = keys[i];
			Variant v = src[k];
			const Variant::Type val_type = v.get_type();
			if (val_type == Variant::OBJECT || val_type == Variant::ARRAY || val_type == Variant::DICTIONARY) {
				bool val_changed = false;
				Variant remapped = _remap_local_resource_impl(v, p_frame, p_depth + 1, val_changed);
				if (val_changed) {
					if (!r_changed) {
						dup = src.duplicate();
						r_changed = true;
					}
					dup[k] = remapped;
				}
			}
		}
		return r_changed ? Variant(dup) : p_value;
	}
	return p_value;
}

bool DSSceneSlicer::start(Node *p_parent, const Ref<PackedScene> &p_packed, bool p_staged_reveal) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);
	ERR_FAIL_COND_V(p_parent == nullptr, false);
	ERR_FAIL_COND_V(p_packed.is_null(), false);
	ERR_FAIL_COND_V(!p_packed->can_instantiate(), false);

	cancel();

	target_parent_id = p_parent->get_instance_id();
	staged_reveal = p_staged_reveal;
	finished_emitted = false;

	if (!slice_instantiate) {
		Node *inst = p_packed->instantiate();
		ERR_FAIL_COND_V(inst == nullptr, false);
		return _prepare_attach_from_root(p_parent, inst);
	}

	Ref<SceneState> st = p_packed->get_state();
	ERR_FAIL_COND_V(st.is_null() || st->get_node_count() <= 0, false);

	inst_total = _count_scene_nodes(st);
	inst_done = 0;

	InstFrame frame;
	frame.packed_scene = p_packed;
	frame.state = st;
	frame.node_count = st->get_node_count();
	frame.conn_count = st->get_connection_count();
	frame.created_nodes.assign(static_cast<size_t>(frame.node_count), 0);
	inst_stack.push_back(std::move(frame));

	phase = PHASE_INSTANTIATING;
	return true;
}

bool DSSceneSlicer::start_from_node(Node *p_parent, Node *p_root, bool p_staged_reveal) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);
	ERR_FAIL_COND_V(p_parent == nullptr, false);
	ERR_FAIL_COND_V(p_root == nullptr, false);
	ERR_FAIL_COND_V(p_root == p_parent, false);
	ERR_FAIL_COND_V(p_root->get_parent() != nullptr, false);
	ERR_FAIL_COND_V(p_root->is_inside_tree(), false);

	cancel();

	target_parent_id = p_parent->get_instance_id();
	staged_reveal = p_staged_reveal;
	finished_emitted = false;
	inst_total = 0;
	inst_done = 0;

	return _prepare_attach_from_root(p_parent, p_root);
}

bool DSSceneSlicer::start_instantiate_only(const Ref<PackedScene> &p_packed) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);
	ERR_FAIL_COND_V(p_packed.is_null(), false);
	ERR_FAIL_COND_V(!p_packed->can_instantiate(), false);

	cancel();

	Ref<SceneState> st = p_packed->get_state();
	ERR_FAIL_COND_V(st.is_null() || st->get_node_count() <= 0, false);

	instantiate_only = true;
	target_parent_id = 0;
	staged_reveal = false;
	finished_emitted = false;
	inst_total = _count_scene_nodes(st);
	inst_done = 0;

	InstFrame frame;
	frame.packed_scene = p_packed;
	frame.state = st;
	frame.node_count = st->get_node_count();
	frame.conn_count = st->get_connection_count();
	frame.created_nodes.assign(static_cast<size_t>(frame.node_count), 0);
	inst_stack.push_back(std::move(frame));

	phase = PHASE_INSTANTIATING;
	return true;
}

bool DSSceneSlicer::_step_instantiate(int64_t p_start_usec, int64_t p_budget) {
	bool did_work = false;

	while (!inst_stack.empty()) {
		if (p_budget > 0 && did_work && (Time::get_singleton()->get_ticks_usec() - p_start_usec) >= p_budget) {
			return false;
		}

		InstFrame &frame = inst_stack.back();

		if (!frame.base_pushed) {
			frame.base_pushed = true;
			Ref<SceneState> base_state = frame.state->get_base_scene_state();
			if (base_state.is_valid() && base_state->get_node_count() > 0) {
				if (inst_stack.size() < kMaxSceneNestingDepth) {
					InstFrame base_frame;
					base_frame.state = base_state;
					base_frame.is_base_scene = true;
					base_frame.parent_frame_node_idx = 0;
					base_frame.node_count = base_state->get_node_count();
					base_frame.conn_count = base_state->get_connection_count();
					base_frame.created_nodes.assign(static_cast<size_t>(base_frame.node_count), 0);
					inst_stack.push_back(std::move(base_frame));
					continue;
				}
			}
		}

		if (frame.node_cursor < frame.node_count) {
			const int32_t i = frame.node_cursor;
			const bool is_placeholder = frame.state->is_node_instance_placeholder(i);
			Ref<PackedScene> sub_packed;
			if (!is_placeholder) {
				sub_packed = frame.state->get_node_instance(i);
			}

			if (sub_packed.is_valid() && frame.created_nodes[static_cast<size_t>(i)] == 0) {
				Ref<SceneState> sub_state = sub_packed->get_state();
				if (sub_state.is_valid() && sub_state->get_node_count() > 0 && inst_stack.size() < kMaxSceneNestingDepth) {
					InstFrame sub_frame;
					sub_frame.packed_scene = sub_packed;
					sub_frame.state = sub_state;
					sub_frame.parent_frame_node_idx = i;
					sub_frame.node_count = sub_state->get_node_count();
					sub_frame.conn_count = sub_state->get_connection_count();
					sub_frame.created_nodes.assign(static_cast<size_t>(sub_frame.node_count), 0);
					inst_stack.push_back(std::move(sub_frame));
					continue;
				}
			}

			Node *scene_root = frame.created_nodes[0] != 0
					? Object::cast_to<Node>(ObjectDB::get_instance(frame.created_nodes[0]))
					: nullptr;

			Node *node = nullptr;
			if (frame.created_nodes[static_cast<size_t>(i)] != 0) {
				node = Object::cast_to<Node>(ObjectDB::get_instance(frame.created_nodes[static_cast<size_t>(i)]));
			} else if (is_placeholder) {
				Variant ph_var = ClassDB::instantiate(StringName("InstancePlaceholder"));
				InstancePlaceholder *ip = Object::cast_to<InstancePlaceholder>(ph_var);
				if (ip != nullptr) {
					ip->set(StringName("instance_path"), frame.state->get_node_instance_placeholder(i));
					ip->set_scene_instance_load_placeholder(true);
					node = ip;
				} else {
					node = memnew(Node);
				}
			} else if (sub_packed.is_valid()) {
				node = sub_packed->instantiate();
			} else {
				StringName type_name = frame.state->get_node_type(i);
				if (type_name.is_empty() && i > 0 && scene_root != nullptr) {
					NodePath np = frame.state->get_node_path(i);
					node = scene_root->get_node_or_null(np);
				} else if (!type_name.is_empty()) {
					Variant inst_v = ClassDB::instantiate(type_name);
					node = Object::cast_to<Node>(inst_v);
					if (node == nullptr) {
						Object *obj = inst_v;
						if (obj != nullptr) {
							memdelete(obj);
						}
						node = memnew(Node);
					}
				}
			}

			if (node != nullptr) {
				frame.created_nodes[static_cast<size_t>(i)] = node->get_instance_id();
				if (i == 0) {
					scene_root = node;
					if (inst_stack.size() == 1 && building_root == nullptr) {
						building_root = node;
						root_id = node->get_instance_id();
					}
				}

				const int32_t prop_count = frame.state->get_node_property_count(i);
				NodePropertyLookup node_property_lookup;
				for (int32_t j = 0; j < prop_count; ++j) {
					StringName prop_name = frame.state->get_node_property_name(i, j);
					Variant prop_val = frame.state->get_node_property_value(i, j);
					if (prop_name == StringName("script")) {
						node->set_script(prop_val);
						// Script properties are part of the node's property list; resolve
						// the class+script cache against the attached script on next use.
						node_property_lookup = NodePropertyLookup();
					} else if (_is_node_path_property(node, prop_name, prop_val, node_property_lookup)) {
						InstFrame::DeferredNodePath dnp;
						dnp.base_id = node->get_instance_id();
						dnp.property = prop_name;
						dnp.value = prop_val;
						frame.deferred_node_paths.push_back(std::move(dnp));
					} else {
						Variant remapped = _remap_local_resource(prop_val, frame);
						node->set(prop_name, remapped);
					}
				}

				PackedStringArray groups = frame.state->get_node_groups(i);
				for (int64_t g = 0; g < groups.size(); ++g) {
					node->add_to_group(StringName(groups[g]), true);
				}

				if (i == 0) {
					if (node->get_name().is_empty() || frame.state->get_node_name(0) != StringName()) {
						node->set_name(frame.state->get_node_name(0));
					}
				} else if (node->get_parent() == nullptr && scene_root != nullptr) {
					node->set_name(frame.state->get_node_name(i));
					NodePath parent_path = frame.state->get_node_path(i, true);
					Node *parent_node = scene_root->get_node_or_null(parent_path);
					if (parent_node != nullptr) {
						parent_node->add_child(node);
						const int32_t desired_index = frame.state->get_node_index(i);
						if (desired_index >= 0 && desired_index < parent_node->get_child_count() - 1) {
							parent_node->move_child(node, desired_index);
						}
					}
				}

				if (i > 0 && scene_root != nullptr) {
					NodePath owner_path = frame.state->get_node_owner_path(i);
					if (!owner_path.is_empty()) {
						Node *owner_node = scene_root->get_node_or_null(owner_path);
						if (owner_node != nullptr && owner_node->is_ancestor_of(node)) {
							node->set_owner(owner_node);
						}
					}
				}
			}

			frame.node_cursor++;
			inst_done++;
			did_work = true;
			continue;
		}

		if (static_cast<size_t>(frame.deferred_path_cursor) < frame.deferred_node_paths.size()) {
			const InstFrame::DeferredNodePath &dnp = frame.deferred_node_paths[static_cast<size_t>(frame.deferred_path_cursor)];
			Node *base = Object::cast_to<Node>(ObjectDB::get_instance(dnp.base_id));
			if (base != nullptr) {
				if (dnp.value.get_type() == Variant::ARRAY) {
					Array paths = dnp.value;
					Variant current = base->get(dnp.property);
					Array resolved = current.get_type() == Variant::ARRAY
							? Array(current).duplicate()
							: Array();
					resolved.resize(paths.size());
					for (int64_t k = 0; k < paths.size(); ++k) {
						resolved[k] = base->get_node_or_null(NodePath(paths[k]));
					}
					base->set(dnp.property, resolved);
				} else if (dnp.value.get_type() == Variant::DICTIONARY) {
					Dictionary paths = dnp.value;
					Variant current = base->get(dnp.property);
					Dictionary resolved = current.get_type() == Variant::DICTIONARY
							? Dictionary(current).duplicate()
							: Dictionary();
					Array keys = paths.keys();
					for (int64_t k = 0; k < keys.size(); ++k) {
						Variant key = keys[k];
						Variant val = paths[key];
						if (val.get_type() == Variant::NODE_PATH) {
							val = base->get_node_or_null(NodePath(val));
						}
						resolved[key] = val;
					}
					base->set(dnp.property, resolved);
				} else if (dnp.value.get_type() == Variant::NODE_PATH) {
					base->set(dnp.property, base->get_node_or_null(NodePath(dnp.value)));
				}
			}
			frame.deferred_path_cursor++;
			did_work = true;
			continue;
		}

		if (!frame.local_setup_done) {
			frame.local_setup_done = true;
			for (const Ref<Resource> &res : frame.pending_local_setup) {
				if (res.is_valid()) {
					res->setup_local_to_scene();
				}
			}
			frame.pending_local_setup.clear();
		}

		if (frame.conn_cursor < frame.conn_count) {
			Node *scene_root = frame.created_nodes[0] != 0
					? Object::cast_to<Node>(ObjectDB::get_instance(frame.created_nodes[0]))
					: nullptr;
			if (scene_root != nullptr) {
				const int32_t c = frame.conn_cursor;
				Node *cfrom = scene_root->get_node_or_null(frame.state->get_connection_source(c));
				Node *cto = scene_root->get_node_or_null(frame.state->get_connection_target(c));
				if (cfrom != nullptr && cto != nullptr) {
					Callable callable(cto, frame.state->get_connection_signal(c)); // replaced below
					callable = Callable(cto, frame.state->get_connection_method(c));
					Array binds = frame.state->get_connection_binds(c);
					if (!binds.is_empty()) {
						callable = callable.bindv(binds);
					}
					const int32_t unbinds = frame.state->get_connection_unbinds(c);
					if (unbinds > 0) {
						callable = callable.unbind(unbinds);
					}
					cfrom->connect(
							frame.state->get_connection_signal(c),
							callable,
							Object::CONNECT_PERSIST | static_cast<uint32_t>(frame.state->get_connection_flags(c)));
				}
			}
			frame.conn_cursor++;
			did_work = true;
			continue;
		}

		Node *frame_root = frame.created_nodes[0] != 0
				? Object::cast_to<Node>(ObjectDB::get_instance(frame.created_nodes[0]))
				: nullptr;
		if (frame_root != nullptr && frame.packed_scene.is_valid()) {
			if (!frame.packed_scene->get_path().is_empty()) {
				frame_root->set_scene_file_path(frame.packed_scene->get_path());
			}
			frame_root->notification(Node::NOTIFICATION_SCENE_INSTANTIATED);
		}

		const int32_t parent_idx = frame.parent_frame_node_idx;
		inst_stack.pop_back();
		if (!inst_stack.empty() && parent_idx >= 0 && frame_root != nullptr) {
			InstFrame &parent_frame = inst_stack.back();
			if (static_cast<size_t>(parent_idx) < parent_frame.created_nodes.size()) {
				parent_frame.created_nodes[static_cast<size_t>(parent_idx)] = frame_root->get_instance_id();
			}
		}
		did_work = true;
	}

	if (instantiate_only) {
		if (building_root == nullptr) {
			cancel();
			return false;
		}
		phase = PHASE_DONE;
		return true;
	}

	Node *target_parent = Object::cast_to<Node>(ObjectDB::get_instance(target_parent_id));
	if (target_parent == nullptr || building_root == nullptr) {
		cancel();
		return false;
	}

	Node *ready_root = building_root;
	building_root = nullptr;
	return _prepare_attach_from_root(target_parent, ready_root);
}

void DSSceneSlicer::_collect_parked_branches(Node *p_parent, int32_t p_depth) {
	const int32_t child_count = p_parent->get_child_count(false);
	if (child_count <= 0) {
		return;
	}

	std::vector<Node *> children;
	children.reserve(static_cast<size_t>(child_count));
	for (int32_t i = 0; i < child_count; ++i) {
		children.push_back(p_parent->get_child(i, false));
	}

	for (Node *child : children) {
		if (child == nullptr) {
			continue;
		}

		const bool has_script = child->get_script().get_type() != Variant::NIL;
		const bool should_recurse = (p_depth < max_slice_depth) &&
				(child->get_child_count(false) > 0) &&
				(slice_scripted_containers || !has_script);

		Node *orig_owner = child->get_owner();
		const uint64_t orig_owner_id = orig_owner != nullptr ? orig_owner->get_instance_id() : 0;

		ParkedEntry entry;
		entry.parent_id = p_parent->get_instance_id();
		entry.child_id = child->get_instance_id();
		entry.original_owner_id = orig_owner_id;
		attach_queue.push_back(entry);

		if (should_recurse) {
			if (has_script && slice_scripted_containers) {
				warn_scripted_container_split(child);
			}
			_collect_parked_branches(child, p_depth + 1);
		} else if (staged_reveal) {
			bool was_visible = false;
			if (_get_node_visible(child, was_visible) && was_visible) {
				_set_node_visible(child, false);
				RevealEntry rev;
				rev.child_id = child->get_instance_id();
				rev.original_visible = true;
				reveal_queue.push_back(rev);
			}
		}

		p_parent->remove_child(child);
		child->set_owner(nullptr);
		pending->add_child(child);
	}
}

bool DSSceneSlicer::_prepare_attach_from_root(Node *p_target_parent, Node *p_root) {
	root_id = p_root->get_instance_id();
	attach_queue.clear();
	attach_cursor = 0;
	reveal_queue.clear();
	reveal_cursor = 0;

	const bool root_has_script = p_root->get_script().get_type() != Variant::NIL;
	const int32_t root_children_before = p_root->get_child_count(false);
	if (slice_scripted_containers || !root_has_script) {
		if (slice_scripted_containers && root_has_script && root_children_before > 0) {
			warn_scripted_container_split(p_root);
		}
		pending = memnew(Node);
		pending->set_name("DSSceneSlicerPending");
		_collect_parked_branches(p_root, 1);
	}

	if (current_scene_on_attach) {
		SceneTree *tree = p_target_parent->get_tree();
		if (tree != nullptr && static_cast<Node *>(tree->get_root()) == p_target_parent) {
			p_root->connect(StringName("tree_entered"),
					callable_mp(this, &DSSceneSlicer::_assign_current_scene_on_enter),
					Object::CONNECT_ONE_SHOT);
		} else {
			UtilityFunctions::push_warning(
					"DSSceneSlicer: current_scene_on_attach requires the SceneTree root as parent; the previous current scene is kept.");
		}
	}

	p_target_parent->add_child(p_root);

	if (!attach_queue.empty()) {
		phase = PHASE_ATTACHING;
	} else if (staged_reveal && !reveal_queue.empty()) {
		phase = PHASE_REVEALING;
	} else {
		if (pending != nullptr) {
			memdelete(pending);
			pending = nullptr;
		}
		phase = PHASE_DONE;
	}
	return true;
}

void DSSceneSlicer::_assign_current_scene_on_enter() {
	Node *root = Object::cast_to<Node>(ObjectDB::get_instance(root_id));
	if (root == nullptr) {
		return;
	}
	SceneTree *tree = root->get_tree();
	if (tree != nullptr && static_cast<Node *>(tree->get_root()) == root->get_parent()) {
		tree->set_current_scene(root);
	}
}

void DSSceneSlicer::_complete_or_emit_finished() {
	if (pending != nullptr) {
		memdelete(pending);
		pending = nullptr;
	}
	phase = PHASE_DONE;
	if (!finished_emitted) {
		finished_emitted = true;
		emit_signal("finished");
	}
}

bool DSSceneSlicer::tick(int64_t p_budget_usec) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);

	if (phase == PHASE_IDLE) {
		return false;
	}
	if (phase == PHASE_DONE) {
		_complete_or_emit_finished();
		return true;
	}

	if (phase == PHASE_INSTANTIATING) {
		if (!instantiate_only && ObjectDB::get_instance(target_parent_id) == nullptr) {
			cancel();
			return false;
		}
	} else {
		if (ObjectDB::get_instance(root_id) == nullptr) {
			cancel();
			return false;
		}
	}

	const int64_t start_usec = Time::get_singleton()->get_ticks_usec();
	const int64_t budget = std::max<int64_t>(0, p_budget_usec);

	if (phase == PHASE_INSTANTIATING) {
		if (!_step_instantiate(start_usec, budget)) {
			return false;
		}
		if (phase == PHASE_DONE) {
			_complete_or_emit_finished();
			return true;
		}
		if (budget > 0 && (Time::get_singleton()->get_ticks_usec() - start_usec) >= budget) {
			return false;
		}
	}

	if (phase == PHASE_ATTACHING) {
		int64_t attached_this_tick = 0;
		while (attach_cursor < attach_queue.size()) {
			if (budget > 0 && attached_this_tick > 0 && (Time::get_singleton()->get_ticks_usec() - start_usec) >= budget) {
				break;
			}
			const ParkedEntry &e = attach_queue[attach_cursor++];
			Node *parent = Object::cast_to<Node>(ObjectDB::get_instance(e.parent_id));
			Node *child = Object::cast_to<Node>(ObjectDB::get_instance(e.child_id));
			if (parent != nullptr && child != nullptr && child->get_parent() == pending) {
				pending->remove_child(child);
				parent->add_child(child);
				if (e.original_owner_id != 0) {
					Node *orig_owner = Object::cast_to<Node>(ObjectDB::get_instance(e.original_owner_id));
					if (orig_owner != nullptr && orig_owner->is_ancestor_of(child)) {
						child->set_owner(orig_owner);
					}
				}
				attached_this_tick++;
			}
		}

		if (attach_cursor >= attach_queue.size()) {
			if (staged_reveal && !reveal_queue.empty()) {
				phase = PHASE_REVEALING;
				return false;
			}
			_complete_or_emit_finished();
			return true;
		}
		return false;
	}

	if (phase == PHASE_REVEALING) {
		int32_t revealed_this_tick = 0;
		while (reveal_cursor < reveal_queue.size()) {
			if (max_reveals_per_tick > 0 && revealed_this_tick >= max_reveals_per_tick) {
				break;
			}
			if (budget > 0 && revealed_this_tick > 0 && (Time::get_singleton()->get_ticks_usec() - start_usec) >= budget) {
				break;
			}
			const RevealEntry &r = reveal_queue[reveal_cursor++];
			Node *child = Object::cast_to<Node>(ObjectDB::get_instance(r.child_id));
			if (child != nullptr) {
				_set_node_visible(child, r.original_visible);
			}
			revealed_this_tick++;
		}

		if (reveal_cursor >= reveal_queue.size()) {
			_complete_or_emit_finished();
			return true;
		}
		return false;
	}

	return false;
}

bool DSSceneSlicer::is_done() const {
	return phase == PHASE_DONE;
}

DSSceneSlicer::Phase DSSceneSlicer::get_phase() const {
	return phase;
}

Vector2i DSSceneSlicer::get_instantiate_progress() const {
	return Vector2i(static_cast<int>(inst_done), static_cast<int>(inst_total));
}

Vector2i DSSceneSlicer::get_progress() const {
	return Vector2i(static_cast<int>(attach_cursor), static_cast<int>(attach_queue.size()));
}

Vector2i DSSceneSlicer::get_reveal_progress() const {
	if (!staged_reveal) {
		return Vector2i(0, 0);
	}
	return Vector2i(static_cast<int>(reveal_cursor), static_cast<int>(reveal_queue.size()));
}

Node *DSSceneSlicer::get_root() const {
	if (root_id == 0) {
		return nullptr;
	}
	return Object::cast_to<Node>(ObjectDB::get_instance(root_id));
}

Node *DSSceneSlicer::take_root() {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), nullptr);
	if (!instantiate_only || phase != PHASE_DONE || building_root == nullptr) {
		return nullptr;
	}
	Node *out = building_root;
	building_root = nullptr;
	root_id = 0;
	return out;
}

void DSSceneSlicer::cancel() {
	if (building_root != nullptr) {
		memdelete(building_root);
		building_root = nullptr;
	}
	if (pending != nullptr) {
		memdelete(pending);
		pending = nullptr;
	}
	inst_stack.clear();
	inst_done = 0;
	inst_total = 0;
	node_property_caches.clear();
	script_dynamic_property_cache.clear();
	non_local_resources.clear();
	attach_queue.clear();
	attach_cursor = 0;
	reveal_queue.clear();
	reveal_cursor = 0;
	target_parent_id = 0;
	root_id = 0;
	phase = PHASE_IDLE;
	finished_emitted = false;
	staged_reveal = false;
	instantiate_only = false;
}

} // namespace godot
