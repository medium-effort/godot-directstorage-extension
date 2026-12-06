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
#include <godot_cpp/variant/vector2i.hpp>

#include <cstdint>
#include <vector>

namespace godot {

// Frame-sliced attachment helper for off-tree instantiated scenes.
//
// This class does not replace PackedScene::instantiate() or Node::add_child().
// It instantiates off-tree, parks independent top-level branches in an
// off-tree container, attaches the root, then moves branches to the parent a
// few at a time under a wall-clock microsecond budget. All tree operations
// run on the main thread; no Godot objects are stored at file scope.
class DSSceneSlicer : public RefCounted {
	GDCLASS(DSSceneSlicer, RefCounted);

public:
	DSSceneSlicer();
	~DSSceneSlicer();

	bool start(Node *p_parent, const Ref<PackedScene> &p_packed, bool p_staged_reveal = false);
	bool tick(int64_t p_budget_usec);
	bool is_done() const;
	Vector2i get_progress() const;
	Vector2i get_reveal_progress() const;
	Node *get_root() const;
	void cancel();

protected:
	static void _bind_methods();

private:
	Node *root = nullptr;
	Node *pending = nullptr;
	int64_t attached = 0;
	int64_t total = 0;
	int64_t revealed = 0;
	bool staged_reveal = false;
	std::vector<bool> original_visible;
};

} // namespace godot
