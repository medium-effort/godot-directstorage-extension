// Unit and integration tests for DSSceneSlicer.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "integration/ds_scene_slicer.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/packed_scene.hpp>
#include <godot_cpp/classes/scene_tree.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/classes/window.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>

namespace {

using namespace godot;

int s_finished_calls = 0;

void on_slicer_finished() {
	s_finished_calls++;
}

Node *get_test_tree_root() {
	SceneTree *tree = Object::cast_to<SceneTree>(Engine::get_singleton()->get_main_loop());
	if (!tree) {
		return nullptr;
	}
	return tree->get_root();
}

Node *create_attached_parent(gdextest::TestContext &ctx, const char *p_name) {
	Node *tree_root = get_test_tree_root();
	if (!tree_root) {
		return nullptr;
	}
	Node *parent = memnew(Node);
	parent->set_name(p_name);
	tree_root->add_child(parent);
	uint64_t parent_id = parent->get_instance_id();
	ctx.add_teardown([parent_id]() {
		Node *p = Object::cast_to<Node>(ObjectDB::get_instance(parent_id));
		if (p) {
			if (p->get_parent()) {
				p->get_parent()->remove_child(p);
			}
			memdelete(p);
		}
	});
	return parent;
}

GDEX_TEST_T(scene_slicer, zero_child_scene_emits_finished, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerZeroParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Node3D *src = memnew(Node3D);
	src->set_name("ZeroRoot");
	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	s_finished_calls = 0;
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->set_slice_instantiate(false);
	slicer->connect("finished", callable_mp_static(&on_slicer_finished));

	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));
	GDEX_EXPECT_TRUE(slicer->tick(4000));
	GDEX_EXPECT_TRUE(slicer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_finished_calls), static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(slicer->get_reveal_progress() == Vector2i(0, 0));

	// Subsequent ticks must not re-emit finished.
	GDEX_EXPECT_TRUE(slicer->tick(4000));
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_finished_calls), static_cast<int64_t>(1));
}

GDEX_TEST_T(scene_slicer, dangling_root_aborts_safely, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerDanglingParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Node3D *src = memnew(Node3D);
	src->set_name("DanglingRoot");
	for (int i = 0; i < 4; ++i) {
		Node3D *c = memnew(Node3D);
		c->set_name(vformat("Child_%d", i));
		src->add_child(c);
		c->set_owner(src);
	}
	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->set_slice_instantiate(false);
	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));

	Node *attached_root = slicer->get_root();
	GDEX_ASSERT_TRUE(attached_root != nullptr);
	parent->remove_child(attached_root);
	memdelete(attached_root);

	GDEX_EXPECT_TRUE(slicer->get_root() == nullptr);
	GDEX_EXPECT_FALSE(slicer->tick(4000));
	GDEX_EXPECT_EQ(static_cast<int64_t>(slicer->get_phase()), static_cast<int64_t>(DSSceneSlicer::PHASE_IDLE));
}

GDEX_TEST_T(scene_slicer, staged_reveal_respects_cap_and_extra_children, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerRevealParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Node3D *src = memnew(Node3D);
	src->set_name("RevealRoot");
	for (int i = 0; i < 6; ++i) {
		Node3D *c = memnew(Node3D);
		c->set_name(vformat("Vis_%d", i));
		c->set_visible(true);
		src->add_child(c);
		c->set_owner(src);
	}
	for (int i = 0; i < 2; ++i) {
		Node3D *c = memnew(Node3D);
		c->set_name(vformat("Hid_%d", i));
		c->set_visible(false);
		src->add_child(c);
		c->set_owner(src);
	}
	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	s_finished_calls = 0;
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->set_slice_instantiate(false);
	slicer->set_max_reveals_per_tick(2);
	slicer->connect("finished", callable_mp_static(&on_slicer_finished));

	GDEX_ASSERT_TRUE(slicer->start(parent, packed, true));
	Node *root = slicer->get_root();
	GDEX_ASSERT_TRUE(root != nullptr);

	// Insert an extra dynamic child on root to verify reveal tracking does not index by child position.
	Node3D *extra = memnew(Node3D);
	extra->set_name("ExtraDynamic");
	extra->set_visible(false);
	root->add_child(extra);
	root->move_child(extra, 0);

	// Attach all children in one generous tick; transitions to PHASE_REVEALING on a 1-frame boundary.
	GDEX_EXPECT_FALSE(slicer->tick(1000000));
	GDEX_EXPECT_EQ(static_cast<int64_t>(slicer->get_phase()), static_cast<int64_t>(DSSceneSlicer::PHASE_REVEALING));
	GDEX_EXPECT_TRUE(slicer->get_reveal_progress() == Vector2i(0, 6));

	// Reveal 6 visible nodes at max_reveals_per_tick = 2 -> must take 3 ticks.
	GDEX_EXPECT_FALSE(slicer->tick(1000000));
	GDEX_EXPECT_TRUE(slicer->get_reveal_progress() == Vector2i(2, 6));
	GDEX_EXPECT_FALSE(slicer->tick(1000000));
	GDEX_EXPECT_TRUE(slicer->get_reveal_progress() == Vector2i(4, 6));
	GDEX_EXPECT_TRUE(slicer->tick(1000000));
	GDEX_EXPECT_TRUE(slicer->get_reveal_progress() == Vector2i(6, 6));
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_finished_calls), static_cast<int64_t>(1));

	for (int i = 0; i < 6; ++i) {
		Node3D *v = Object::cast_to<Node3D>(root->get_node_or_null(NodePath(vformat("Vis_%d", i))));
		GDEX_ASSERT_TRUE(v != nullptr);
		GDEX_EXPECT_TRUE(v->is_visible());
	}
	for (int i = 0; i < 2; ++i) {
		Node3D *h = Object::cast_to<Node3D>(root->get_node_or_null(NodePath(vformat("Hid_%d", i))));
		GDEX_ASSERT_TRUE(h != nullptr);
		GDEX_EXPECT_FALSE(h->is_visible());
	}
	GDEX_EXPECT_FALSE(extra->is_visible());
}

GDEX_TEST_T(scene_slicer, depth_slicing_splits_scriptless_containers, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerDepthParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Node3D *src = memnew(Node3D);
	src->set_name("DepthRoot");
	Node3D *geom = memnew(Node3D);
	geom->set_name("Geometry");
	src->add_child(geom);
	geom->set_owner(src);

	for (int i = 0; i < 12; ++i) {
		Node3D *leaf = memnew(Node3D);
		leaf->set_name(vformat("Leaf_%d", i));
		geom->add_child(leaf);
		leaf->set_owner(src);
	}

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->set_slice_instantiate(false);
	slicer->set_max_slice_depth(2);

	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));
	GDEX_EXPECT_TRUE(slicer->get_progress() == Vector2i(0, 13));

	int ticks = 0;
	while (!slicer->tick(1) && ticks < 100) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	GDEX_EXPECT_TRUE(slicer->get_progress() == Vector2i(13, 13));

	Node *root = slicer->get_root();
	GDEX_ASSERT_TRUE(root != nullptr);
	Node *attached_geom = root->get_node_or_null(NodePath("Geometry"));
	GDEX_ASSERT_TRUE(attached_geom != nullptr);
	GDEX_EXPECT_EQ(static_cast<int64_t>(attached_geom->get_child_count()), static_cast<int64_t>(12));
	GDEX_EXPECT_TRUE(attached_geom->get_owner() == root);
	GDEX_EXPECT_TRUE(attached_geom->get_child(0)->get_owner() == root);
}

GDEX_TEST_T(scene_slicer, sliced_instantiate_preserves_scene_semantics, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerInstParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	// Build sub-scene first.
	Node3D *sub_root = memnew(Node3D);
	sub_root->set_name("SubRoot");
	sub_root->set_position(Vector3(3.0f, 4.0f, 5.0f));
	Ref<PackedScene> sub_packed;
	sub_packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(sub_packed->pack(sub_root)), static_cast<int64_t>(OK));
	memdelete(sub_root);

	// Build main scene with sub-scene instance, group, signal connection, and local_to_scene resource.
	Node3D *main_root = memnew(Node3D);
	main_root->set_name("MainRoot");

	Node *sub_inst = sub_packed->instantiate();
	sub_inst->set_name("SubInstance");
	main_root->add_child(sub_inst);
	sub_inst->set_owner(main_root);

	Node3D *actor = memnew(Node3D);
	actor->set_name("Actor");
	actor->add_to_group("enemies", true);
	Ref<StandardMaterial3D> mat;
	mat.instantiate();
	mat->set_local_to_scene(true);
	actor->set_meta("local_mat", mat);
	main_root->add_child(actor);
	actor->set_owner(main_root);

	main_root->connect("renamed", Callable(actor, "hide"), Object::CONNECT_PERSIST);

	Ref<PackedScene> main_packed;
	main_packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(main_packed->pack(main_root)), static_cast<int64_t>(OK));
	memdelete(main_root);

	s_finished_calls = 0;
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->set_slice_instantiate(true);
	slicer->connect("finished", callable_mp_static(&on_slicer_finished));

	GDEX_ASSERT_TRUE(slicer->start(parent, main_packed, false));
	GDEX_EXPECT_EQ(static_cast<int64_t>(slicer->get_phase()), static_cast<int64_t>(DSSceneSlicer::PHASE_INSTANTIATING));
	GDEX_EXPECT_GT(slicer->get_instantiate_progress().y, 0);

	int ticks = 0;
	while (!slicer->tick(1) && ticks < 200) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_finished_calls), static_cast<int64_t>(1));

	Node *root = slicer->get_root();
	GDEX_ASSERT_TRUE(root != nullptr);

	Node3D *out_sub = Object::cast_to<Node3D>(root->get_node_or_null(NodePath("SubInstance")));
	GDEX_ASSERT_TRUE(out_sub != nullptr);
	GDEX_EXPECT_TRUE(out_sub->get_position().is_equal_approx(Vector3(3.0f, 4.0f, 5.0f)));

	Node3D *out_actor = Object::cast_to<Node3D>(root->get_node_or_null(NodePath("Actor")));
	GDEX_ASSERT_TRUE(out_actor != nullptr);
	GDEX_EXPECT_TRUE(out_actor->is_in_group("enemies"));

	Ref<StandardMaterial3D> out_mat = out_actor->get_meta("local_mat");
	GDEX_ASSERT_TRUE(out_mat.is_valid());
	GDEX_EXPECT_TRUE(out_mat.ptr() != mat.ptr());

	// Verify persisted signal connection works.
	GDEX_EXPECT_TRUE(out_actor->is_visible());
	root->set_name("RenamedMainRoot");
	GDEX_EXPECT_FALSE(out_actor->is_visible());
}

GDEX_TEST_T(scene_slicer, start_from_node_slices_off_tree_root, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerFromNodeParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Node3D *off_tree = memnew(Node3D);
	off_tree->set_name("OffTreeRoot");
	for (int i = 0; i < 5; ++i) {
		Node3D *c = memnew(Node3D);
		c->set_name(vformat("Branch_%d", i));
		off_tree->add_child(c);
	}

	s_finished_calls = 0;
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->connect("finished", callable_mp_static(&on_slicer_finished));

	GDEX_ASSERT_TRUE(slicer->start_from_node(parent, off_tree, false));
	GDEX_EXPECT_TRUE(slicer->get_progress() == Vector2i(0, 5));

	int ticks = 0;
	while (!slicer->tick(1) && ticks < 50) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_finished_calls), static_cast<int64_t>(1));
	GDEX_EXPECT_EQ(static_cast<int64_t>(off_tree->get_child_count()), static_cast<int64_t>(5));
}

GDEX_TEST_T(scene_slicer, cancel_cleans_up_mid_instantiate_and_mid_attach, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerCancelParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Node3D *src = memnew(Node3D);
	src->set_name("CancelRoot");
	for (int i = 0; i < 6; ++i) {
		Node3D *c = memnew(Node3D);
		c->set_name(vformat("Node_%d", i));
		src->add_child(c);
		c->set_owner(src);
	}
	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	// Cancel mid-instantiate.
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->set_slice_instantiate(true);
	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));
	GDEX_EXPECT_FALSE(slicer->tick(1));
	slicer->cancel();
	GDEX_EXPECT_EQ(static_cast<int64_t>(slicer->get_phase()), static_cast<int64_t>(DSSceneSlicer::PHASE_IDLE));
	GDEX_EXPECT_TRUE(slicer->get_root() == nullptr);
	GDEX_EXPECT_FALSE(slicer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(parent->get_child_count()), static_cast<int64_t>(0));

	// Cancel mid-attach.
	slicer->set_slice_instantiate(false);
	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));
	GDEX_EXPECT_FALSE(slicer->tick(1));
	slicer->cancel();
	GDEX_EXPECT_EQ(static_cast<int64_t>(slicer->get_phase()), static_cast<int64_t>(DSSceneSlicer::PHASE_IDLE));
	GDEX_EXPECT_TRUE(slicer->get_root() == nullptr);
	GDEX_EXPECT_FALSE(slicer->is_done());
}

GDEX_TEST_T(scene_slicer, instantiate_only_and_take_root, gdextest::TAG_UNIT) {
	(void)ctx;
	Node3D *src = memnew(Node3D);
	src->set_name("InstOnlyRoot");
	for (int i = 0; i < 6; ++i) {
		Node3D *c = memnew(Node3D);
		c->set_name(vformat("Child_%d", i));
		src->add_child(c);
		c->set_owner(src);
	}
	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	s_finished_calls = 0;
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->connect("finished", callable_mp_static(&on_slicer_finished));

	GDEX_ASSERT_TRUE(slicer->start_instantiate_only(packed));
	int ticks = 0;
	while (!slicer->tick(1) && ticks < 100) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_finished_calls), static_cast<int64_t>(1));

	Node *peek_root = slicer->get_root();
	GDEX_ASSERT_TRUE(peek_root != nullptr);
	GDEX_EXPECT_FALSE(peek_root->is_inside_tree());

	Node *taken = slicer->take_root();
	GDEX_ASSERT_TRUE(taken == peek_root);
	GDEX_EXPECT_TRUE(slicer->take_root() == nullptr);
	GDEX_EXPECT_EQ(static_cast<int64_t>(taken->get_child_count()), static_cast<int64_t>(6));

	// Cancelling after take_root() must not free the transferred node.
	slicer->cancel();
	GDEX_EXPECT_EQ(static_cast<int64_t>(taken->get_child_count()), static_cast<int64_t>(6));
	memdelete(taken);
}

} // namespace
