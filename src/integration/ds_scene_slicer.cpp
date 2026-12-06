// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_scene_slicer.h"

#include <godot_cpp/classes/thread.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/memory.hpp>

#include <algorithm>
#include <vector>

namespace godot {

void DSSceneSlicer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start", "parent", "packed", "staged_reveal"), &DSSceneSlicer::start, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("tick", "budget_usec"), &DSSceneSlicer::tick, DEFVAL(4000));
	ClassDB::bind_method(D_METHOD("is_done"), &DSSceneSlicer::is_done);
	ClassDB::bind_method(D_METHOD("get_progress"), &DSSceneSlicer::get_progress);
	ClassDB::bind_method(D_METHOD("get_reveal_progress"), &DSSceneSlicer::get_reveal_progress);
	ClassDB::bind_method(D_METHOD("get_root"), &DSSceneSlicer::get_root);
	ClassDB::bind_method(D_METHOD("cancel"), &DSSceneSlicer::cancel);
	ADD_SIGNAL(MethodInfo("finished"));
}

DSSceneSlicer::DSSceneSlicer() {}

DSSceneSlicer::~DSSceneSlicer() {
	cancel();
}

bool DSSceneSlicer::start(Node *p_parent, const Ref<PackedScene> &p_packed, bool p_staged_reveal) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);
	ERR_FAIL_COND_V(p_parent == nullptr, false);
	ERR_FAIL_COND_V(p_packed.is_null(), false);

	cancel();

	root = p_packed->instantiate();
	ERR_FAIL_COND_V(root == nullptr, false);

	pending = memnew(Node);
	pending->set_name("DSSceneSlicerPending");
	staged_reveal = p_staged_reveal;
	original_visible.clear();

	// Snapshot direct children before detaching; removing shifts indices.
	std::vector<Node *> children;
	for (int i = 0; i < root->get_child_count(); ++i) {
		children.push_back(root->get_child(i));
	}
	for (size_t i = 0; i < children.size(); ++i) {
		Node *child = children[i];
		bool was_visible = true;
		if (staged_reveal && child->has_method("is_visible") && child->has_method("set_visible")) {
			was_visible = child->call("is_visible").booleanize();
			child->call("set_visible", false);
		}
		original_visible.push_back(was_visible);
		root->remove_child(child);
		// Parked children have no scene owner while off-tree. Restored on attach.
		child->set_owner(nullptr);
		pending->add_child(child);
	}

	p_parent->add_child(root);
	total = pending->get_child_count();
	attached = 0;
	revealed = 0;
	return true;
}

bool DSSceneSlicer::tick(int64_t p_budget_usec) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), false);
	if (is_done()) {
		return true;
	}
	ERR_FAIL_COND_V(root == nullptr || pending == nullptr, false);

	const int64_t start_usec = Time::get_singleton()->get_ticks_usec();
	const int64_t budget = std::max<int64_t>(0, p_budget_usec);

	while (pending->get_child_count() > 0) {
		if (budget > 0 && Time::get_singleton()->get_ticks_usec() - start_usec >= budget) {
			break;
		}
		Node *child = pending->get_child(0);
		pending->remove_child(child);
		root->add_child(child);
		child->set_owner(root);
		attached++;
	}

	if (staged_reveal && pending->get_child_count() == 0 && revealed < total) {
		while (revealed < total) {
			if (budget > 0 && Time::get_singleton()->get_ticks_usec() - start_usec >= budget) {
				break;
			}
			Node *child = root->get_child(static_cast<int>(revealed));
			const bool was_visible = static_cast<size_t>(revealed) < original_visible.size()
					? original_visible[static_cast<size_t>(revealed)]
					: true;
			if (child != nullptr && child->has_method("set_visible")) {
				child->call("set_visible", was_visible);
			}
			revealed++;
		}
	}

	if (is_done()) {
		emit_signal("finished");
	}
	return is_done();
}

bool DSSceneSlicer::is_done() const {
	if (pending == nullptr || pending->get_child_count() != 0) {
		return false;
	}
	return !staged_reveal || revealed >= total;
}

Vector2i DSSceneSlicer::get_progress() const {
	return Vector2i(static_cast<int>(attached), static_cast<int>(total));
}

Vector2i DSSceneSlicer::get_reveal_progress() const {
	return Vector2i(static_cast<int>(revealed), static_cast<int>(total));
}

Node *DSSceneSlicer::get_root() const {
	return root;
}

void DSSceneSlicer::cancel() {
	if (pending != nullptr) {
		memdelete(pending);
		pending = nullptr;
	}
	root = nullptr;
	attached = 0;
	total = 0;
	revealed = 0;
	staged_reveal = false;
	original_visible.clear();
}

} // namespace godot
