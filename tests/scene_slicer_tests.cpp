// Unit and integration tests for DSSceneSlicer.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "integration/ds_scene_slicer.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/box_mesh.hpp>
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/gd_script.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/packed_scene.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/resource_saver.hpp>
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

GDEX_TEST_T(scene_slicer, preserves_unique_name_in_owner, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerUniqueNameParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Node3D *src = memnew(Node3D);
	src->set_name("UniqueRoot");
	Node3D *holder = memnew(Node3D);
	holder->set_name("Holder");
	src->add_child(holder);
	holder->set_owner(src);

	Node3D *uniq = memnew(Node3D);
	uniq->set_name("UniqueChild");
	holder->add_child(uniq);
	uniq->set_owner(src);
	uniq->set_unique_name_in_owner(true);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));
	int ticks = 0;
	while (!slicer->tick(4000) && ticks < 100) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());

	Node *mounted_root = slicer->get_root();
	GDEX_ASSERT_TRUE(mounted_root != nullptr);
	Node *found = mounted_root->get_node_or_null(NodePath("%UniqueChild"));
	GDEX_EXPECT_TRUE(found != nullptr);
	if (found != nullptr) {
		GDEX_EXPECT_TRUE(found->is_unique_name_in_owner());
	}
}

GDEX_TEST_T(scene_slicer, scripted_root_preserves_children_on_attach_by_default, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerScriptedRootParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	const String root_script_path = "user://gdextest_slicer_root_script.gd";
	const String optin_script_path = "user://gdextest_slicer_optin_script.gd";
	ctx.add_teardown([root_script_path, optin_script_path]() {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		for (const String &p : { root_script_path, optin_script_path }) {
			String abs_path = ps != nullptr ? ps->globalize_path(p) : p;
			if (FileAccess::file_exists(abs_path)) {
				DirAccess::remove_absolute(abs_path);
			}
		}
	});

	{
		Ref<FileAccess> f = FileAccess::open(root_script_path, FileAccess::WRITE);
		GDEX_ASSERT_TRUE(f.is_valid());
		f->store_string(
				"@tool\n"
				"extends Node3D\n"
				"@onready var first_child = $Child_0\n"
				"var ready_child_count: int = -1\n"
				"func _ready() -> void:\n"
				"\tready_child_count = get_child_count()\n");
		f->close();
	}
	Ref<GDScript> root_script = ResourceLoader::get_singleton()->load(root_script_path, "GDScript", ResourceLoader::CACHE_MODE_REPLACE);
	GDEX_ASSERT_TRUE(root_script.is_valid());
	GDEX_ASSERT_EQ(static_cast<int64_t>(root_script->reload()), static_cast<int64_t>(OK));
	GDEX_EXPECT_TRUE(root_script->can_instantiate());

	Node3D *src = memnew(Node3D);
	src->set_name("ScriptedRoot");
	src->set_script(root_script);
	GDEX_EXPECT_EQ(static_cast<int64_t>(src->get("ready_child_count").get_type()), static_cast<int64_t>(Variant::INT));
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

	s_finished_calls = 0;
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	slicer->set_slice_instantiate(true);
	slicer->connect("finished", callable_mp_static(&on_slicer_finished));

	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));
	GDEX_EXPECT_EQ(static_cast<int64_t>(slicer->get_phase()), static_cast<int64_t>(DSSceneSlicer::PHASE_INSTANTIATING));
	int ticks = 0;
	while (!slicer->tick(1) && ticks < 100) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_finished_calls), static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(slicer->get_progress() == Vector2i(0, 0));

	Node *mounted_root = slicer->get_root();
	GDEX_ASSERT_TRUE(mounted_root != nullptr);
	GDEX_EXPECT_TRUE(mounted_root->get_script().get_type() != Variant::NIL);
	GDEX_EXPECT_EQ(static_cast<int64_t>(mounted_root->get_child_count()), static_cast<int64_t>(4));
	Variant ready_count_var = mounted_root->get("ready_child_count");
	GDEX_EXPECT_EQ(static_cast<int64_t>(ready_count_var.get_type()), static_cast<int64_t>(Variant::INT));
	GDEX_EXPECT_EQ(static_cast<int64_t>(int32_t(ready_count_var)), static_cast<int64_t>(4));
	Object *first_child_obj = mounted_root->get("first_child");
	GDEX_EXPECT_TRUE(Object::cast_to<Node>(first_child_obj) != nullptr);

	// Opt-in slice_scripted_containers=true still parks all children when safe.
	{
		Ref<FileAccess> f = FileAccess::open(optin_script_path, FileAccess::WRITE);
		GDEX_ASSERT_TRUE(f.is_valid());
		f->store_string(
				"@tool\n"
				"extends Node3D\n"
				"var ready_child_count: int = -1\n"
				"func _ready() -> void:\n"
				"\tready_child_count = get_child_count()\n");
		f->close();
	}
	Ref<GDScript> optin_script = ResourceLoader::get_singleton()->load(optin_script_path, "GDScript", ResourceLoader::CACHE_MODE_REPLACE);
	GDEX_ASSERT_TRUE(optin_script.is_valid());
	GDEX_ASSERT_EQ(static_cast<int64_t>(optin_script->reload()), static_cast<int64_t>(OK));

	Node3D *src2 = memnew(Node3D);
	src2->set_name("OptInScriptedRoot");
	src2->set_script(optin_script);
	for (int i = 0; i < 4; ++i) {
		Node3D *c = memnew(Node3D);
		c->set_name(vformat("Child_%d", i));
		src2->add_child(c);
		c->set_owner(src2);
	}
	Ref<PackedScene> packed2;
	packed2.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed2->pack(src2)), static_cast<int64_t>(OK));
	memdelete(src2);

	Ref<DSSceneSlicer> slicer2;
	slicer2.instantiate();
	slicer2->set_slice_instantiate(false);
	slicer2->set_slice_scripted_containers(true);
	GDEX_ASSERT_TRUE(slicer2->start(parent, packed2, false));
	GDEX_EXPECT_TRUE(slicer2->get_progress() == Vector2i(0, 4));
	int ticks2 = 0;
	while (!slicer2->tick(1) && ticks2 < 50) {
		ticks2++;
	}
	GDEX_EXPECT_TRUE(slicer2->is_done());
	GDEX_EXPECT_TRUE(slicer2->get_progress() == Vector2i(4, 4));
	Node *mounted_root2 = slicer2->get_root();
	GDEX_ASSERT_TRUE(mounted_root2 != nullptr);
	Variant ready_count_var2 = mounted_root2->get("ready_child_count");
	GDEX_EXPECT_EQ(static_cast<int64_t>(ready_count_var2.get_type()), static_cast<int64_t>(Variant::INT));
	GDEX_EXPECT_EQ(static_cast<int64_t>(int32_t(ready_count_var2)), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(mounted_root2->get_child_count()), static_cast<int64_t>(4));
}

GDEX_TEST_T(scene_slicer, scripted_node_reference_property_is_deferred, gdextest::TAG_UNIT) {
	Node *parent = create_attached_parent(ctx, "SlicerScriptedTargetParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	const String script_path = "user://gdextest_slicer_target_script.gd";
	ctx.add_teardown([script_path]() {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		String abs_path = ps != nullptr ? ps->globalize_path(script_path) : script_path;
		if (FileAccess::file_exists(abs_path)) {
			DirAccess::remove_absolute(abs_path);
		}
	});
	{
		Ref<FileAccess> f = FileAccess::open(script_path, FileAccess::WRITE);
		GDEX_ASSERT_TRUE(f.is_valid());
		f->store_string(
				"@tool\n"
				"extends Node3D\n"
				"@export var target: Node3D\n");
		f->close();
	}
	Ref<GDScript> script = ResourceLoader::get_singleton()->load(script_path, "GDScript", ResourceLoader::CACHE_MODE_REPLACE);
	GDEX_ASSERT_TRUE(script.is_valid());
	GDEX_ASSERT_EQ(static_cast<int64_t>(script->reload()), static_cast<int64_t>(OK));

	Node3D *src = memnew(Node3D);
	src->set_name("ScriptedTargetRoot");
	src->set_script(script);
	Node3D *target = memnew(Node3D);
	target->set_name("Target");
	src->add_child(target);
	target->set_owner(src);
	src->set("target", target);
	GDEX_ASSERT_TRUE(Object::cast_to<Node>(src->get("target")) == target);
	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	GDEX_ASSERT_TRUE(slicer->start(parent, packed, false));
	int ticks = 0;
	while (!slicer->tick(1) && ticks < 100) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	Node *mounted_root = slicer->get_root();
	GDEX_ASSERT_TRUE(mounted_root != nullptr);
	Node *resolved = Object::cast_to<Node>(mounted_root->get("target"));
	Node *target_node = mounted_root->get_node_or_null(NodePath("Target"));
	GDEX_ASSERT_TRUE(target_node != nullptr);
	GDEX_EXPECT_TRUE(resolved == target_node);
}

GDEX_TEST_T(scene_slicer, remaps_nested_local_to_scene_in_non_local_resource, gdextest::TAG_UNIT) {
	Ref<StandardMaterial3D> local_mat;
	local_mat.instantiate();
	local_mat->set_local_to_scene(true);
	local_mat->set_albedo(Color(0.2f, 0.4f, 0.6f, 1.0f));

	Ref<BoxMesh> local_mesh;
	local_mesh.instantiate();
	local_mesh->set_local_to_scene(false);
	local_mesh->set_material(local_mat);

	Ref<StandardMaterial3D> shared_mat;
	shared_mat.instantiate();
	shared_mat->set_local_to_scene(false);
	shared_mat->set_albedo(Color(0.5f, 0.5f, 0.5f, 1.0f));

	Ref<BoxMesh> shared_mesh;
	shared_mesh.instantiate();
	shared_mesh->set_local_to_scene(false);
	shared_mesh->set_material(shared_mat);

	Node3D *src = memnew(Node3D);
	src->set_name("NestedLocalRoot");

	MeshInstance3D *mesh_a = memnew(MeshInstance3D);
	mesh_a->set_name("MeshA");
	mesh_a->set_mesh(local_mesh);
	src->add_child(mesh_a);
	mesh_a->set_owner(src);

	MeshInstance3D *mesh_b = memnew(MeshInstance3D);
	mesh_b->set_name("MeshB");
	mesh_b->set_mesh(local_mesh);
	src->add_child(mesh_b);
	mesh_b->set_owner(src);

	MeshInstance3D *mesh_shared = memnew(MeshInstance3D);
	mesh_shared->set_name("MeshShared");
	mesh_shared->set_mesh(shared_mesh);
	src->add_child(mesh_shared);
	mesh_shared->set_owner(src);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	auto instantiate_sliced = [&ctx, &packed]() -> Node * {
		Ref<DSSceneSlicer> slicer;
		slicer.instantiate();
		if (!slicer->start_instantiate_only(packed)) {
			return nullptr;
		}
		int ticks = 0;
		while (!slicer->tick(1) && ticks < 100) {
			ticks++;
		}
		if (!slicer->is_done()) {
			return nullptr;
		}
		Node *root = slicer->take_root();
		if (root != nullptr) {
			uint64_t id = root->get_instance_id();
			ctx.add_teardown([id]() {
				Node *n = Object::cast_to<Node>(ObjectDB::get_instance(id));
				if (n != nullptr) {
					memdelete(n);
				}
			});
		}
		return root;
	};

	Node *root1 = instantiate_sliced();
	Node *root2 = instantiate_sliced();
	GDEX_ASSERT_TRUE(root1 != nullptr);
	GDEX_ASSERT_TRUE(root2 != nullptr);

	MeshInstance3D *out_a1 = Object::cast_to<MeshInstance3D>(root1->get_node_or_null(NodePath("MeshA")));
	MeshInstance3D *out_b1 = Object::cast_to<MeshInstance3D>(root1->get_node_or_null(NodePath("MeshB")));
	MeshInstance3D *out_s1 = Object::cast_to<MeshInstance3D>(root1->get_node_or_null(NodePath("MeshShared")));
	MeshInstance3D *out_a2 = Object::cast_to<MeshInstance3D>(root2->get_node_or_null(NodePath("MeshA")));
	MeshInstance3D *out_s2 = Object::cast_to<MeshInstance3D>(root2->get_node_or_null(NodePath("MeshShared")));
	GDEX_ASSERT_TRUE(out_a1 != nullptr && out_b1 != nullptr && out_s1 != nullptr && out_a2 != nullptr && out_s2 != nullptr);

	Ref<BoxMesh> mesh_a1 = out_a1->get_mesh();
	Ref<BoxMesh> mesh_b1 = out_b1->get_mesh();
	Ref<BoxMesh> mesh_a2 = out_a2->get_mesh();
	GDEX_ASSERT_TRUE(mesh_a1.is_valid() && mesh_b1.is_valid() && mesh_a2.is_valid());

	// Intra-scene sharing preserved, but isolated from source and from instance 2.
	GDEX_EXPECT_TRUE(mesh_a1.ptr() == mesh_b1.ptr());
	GDEX_EXPECT_TRUE(mesh_a1.ptr() != local_mesh.ptr());
	GDEX_EXPECT_TRUE(mesh_a1.ptr() != mesh_a2.ptr());

	Ref<StandardMaterial3D> mat_a1 = mesh_a1->get_material();
	Ref<StandardMaterial3D> mat_a2 = mesh_a2->get_material();
	GDEX_ASSERT_TRUE(mat_a1.is_valid() && mat_a2.is_valid());
	GDEX_EXPECT_TRUE(mat_a1.ptr() != local_mat.ptr());
	GDEX_EXPECT_TRUE(mat_a1.ptr() != mat_a2.ptr());

	mat_a1->set_albedo(Color(1.0f, 0.0f, 0.0f, 1.0f));
	GDEX_EXPECT_TRUE(mat_a2->get_albedo().is_equal_approx(Color(0.2f, 0.4f, 0.6f, 1.0f)));

	// Non-local mesh with non-local material remains shared across instances.
	GDEX_EXPECT_TRUE(out_s1->get_mesh().ptr() == out_s2->get_mesh().ptr());
	GDEX_EXPECT_TRUE(out_s1->get_mesh().ptr() == shared_mesh.ptr());
}

GDEX_TEST_T(scene_slicer, remaps_nested_local_resources_per_subscene_instance, gdextest::TAG_UNIT) {
	const String leaf_path = "user://gdextest_slicer_nested_leaf.tscn";
	const String main_path = "user://gdextest_slicer_nested_main.tscn";
	ctx.add_teardown([leaf_path, main_path]() {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		for (const String &p : { leaf_path, main_path }) {
			String abs_path = ps != nullptr ? ps->globalize_path(p) : p;
			if (FileAccess::file_exists(abs_path)) {
				DirAccess::remove_absolute(abs_path);
			}
		}
	});

	Ref<StandardMaterial3D> local_mat;
	local_mat.instantiate();
	local_mat->set_local_to_scene(true);
	local_mat->set_albedo(Color(0.25f, 0.35f, 0.45f, 1.0f));

	Ref<BoxMesh> local_mesh;
	local_mesh.instantiate();
	local_mesh->set_local_to_scene(false);
	local_mesh->set_material(local_mat);

	Ref<BoxMesh> shared_mesh;
	shared_mesh.instantiate();
	shared_mesh->set_local_to_scene(false);

	Node3D *leaf = memnew(Node3D);
	leaf->set_name("Leaf");
	MeshInstance3D *mesh_local = memnew(MeshInstance3D);
	mesh_local->set_name("MeshLocal");
	mesh_local->set_mesh(local_mesh);
	leaf->add_child(mesh_local);
	mesh_local->set_owner(leaf);
	MeshInstance3D *mesh_shared = memnew(MeshInstance3D);
	mesh_shared->set_name("MeshShared");
	mesh_shared->set_mesh(shared_mesh);
	leaf->add_child(mesh_shared);
	mesh_shared->set_owner(leaf);

	Ref<PackedScene> leaf_packed;
	leaf_packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(leaf_packed->pack(leaf)), static_cast<int64_t>(OK));
	memdelete(leaf);
	GDEX_ASSERT_EQ(static_cast<int64_t>(ResourceSaver::get_singleton()->save(leaf_packed, leaf_path)), static_cast<int64_t>(OK));
	Ref<PackedScene> leaf_loaded = ResourceLoader::get_singleton()->load(leaf_path, "PackedScene", ResourceLoader::CACHE_MODE_REPLACE);
	GDEX_ASSERT_TRUE(leaf_loaded.is_valid());

	Node3D *main_root = memnew(Node3D);
	main_root->set_name("Main");
	for (int i = 0; i < 2; ++i) {
		Node *inst = leaf_loaded->instantiate();
		GDEX_ASSERT_TRUE(inst != nullptr);
		inst->set_name(i == 0 ? "LeafA" : "LeafB");
		main_root->add_child(inst);
		inst->set_owner(main_root);
	}
	Ref<PackedScene> main_packed;
	main_packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(main_packed->pack(main_root)), static_cast<int64_t>(OK));
	memdelete(main_root);
	GDEX_ASSERT_EQ(static_cast<int64_t>(ResourceSaver::get_singleton()->save(main_packed, main_path)), static_cast<int64_t>(OK));
	Ref<PackedScene> main_loaded = ResourceLoader::get_singleton()->load(main_path, "PackedScene", ResourceLoader::CACHE_MODE_REPLACE);
	GDEX_ASSERT_TRUE(main_loaded.is_valid());

	Node *native_root = main_loaded->instantiate();
	GDEX_ASSERT_TRUE(native_root != nullptr);
	MeshInstance3D *native_shared = Object::cast_to<MeshInstance3D>(native_root->get_node_or_null(NodePath("LeafA/MeshShared")));
	GDEX_ASSERT_TRUE(native_shared != nullptr);
	Ref<BoxMesh> expected_shared = native_shared->get_mesh();
	GDEX_ASSERT_TRUE(expected_shared.is_valid());
	memdelete(native_root);

	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	GDEX_ASSERT_TRUE(slicer->start_instantiate_only(main_loaded));
	int ticks = 0;
	while (!slicer->tick(1) && ticks < 200) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	Node *root = slicer->take_root();
	GDEX_ASSERT_TRUE(root != nullptr);
	uint64_t root_id = root->get_instance_id();
	ctx.add_teardown([root_id]() {
		Node *n = Object::cast_to<Node>(ObjectDB::get_instance(root_id));
		if (n != nullptr) {
			memdelete(n);
		}
	});

	MeshInstance3D *local_a = Object::cast_to<MeshInstance3D>(root->get_node_or_null(NodePath("LeafA/MeshLocal")));
	MeshInstance3D *local_b = Object::cast_to<MeshInstance3D>(root->get_node_or_null(NodePath("LeafB/MeshLocal")));
	MeshInstance3D *shared_a = Object::cast_to<MeshInstance3D>(root->get_node_or_null(NodePath("LeafA/MeshShared")));
	MeshInstance3D *shared_b = Object::cast_to<MeshInstance3D>(root->get_node_or_null(NodePath("LeafB/MeshShared")));
	GDEX_ASSERT_TRUE(local_a != nullptr && local_b != nullptr && shared_a != nullptr && shared_b != nullptr);

	Ref<BoxMesh> local_mesh_a = local_a->get_mesh();
	Ref<BoxMesh> local_mesh_b = local_b->get_mesh();
	GDEX_ASSERT_TRUE(local_mesh_a.is_valid() && local_mesh_b.is_valid());
	GDEX_EXPECT_TRUE(local_mesh_a.ptr() != local_mesh.ptr());
	GDEX_EXPECT_TRUE(local_mesh_b.ptr() != local_mesh.ptr());
	GDEX_EXPECT_TRUE(local_mesh_a.ptr() != local_mesh_b.ptr());
	Ref<StandardMaterial3D> mat_a = local_mesh_a->get_material();
	Ref<StandardMaterial3D> mat_b = local_mesh_b->get_material();
	GDEX_ASSERT_TRUE(mat_a.is_valid() && mat_b.is_valid());
	GDEX_EXPECT_TRUE(mat_a.ptr() != local_mat.ptr());
	GDEX_EXPECT_TRUE(mat_b.ptr() != local_mat.ptr());
	GDEX_EXPECT_TRUE(mat_a.ptr() != mat_b.ptr());
	mat_a->set_albedo(Color(1.0f, 0.0f, 0.0f, 1.0f));
	GDEX_EXPECT_TRUE(mat_b->get_albedo().is_equal_approx(Color(0.25f, 0.35f, 0.45f, 1.0f)));

	// A non-local mesh with no local descendants is cached across instanced
	// sub-scene frames and stays the same shared resource native instantiate uses.
	GDEX_EXPECT_TRUE(shared_a->get_mesh().ptr() == expected_shared.ptr());
	GDEX_EXPECT_TRUE(shared_b->get_mesh().ptr() == expected_shared.ptr());
}

GDEX_TEST_T(scene_slicer, multi_level_editable_children_overrides, gdextest::TAG_UNIT) {
	const String leaf_path = "user://gdextest_slicer_leaf.tscn";
	const String mid_path = "user://gdextest_slicer_mid.tscn";
	ctx.add_teardown([leaf_path, mid_path]() {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		for (const String &p : { leaf_path, mid_path }) {
			String abs_path = ps != nullptr ? ps->globalize_path(p) : p;
			if (FileAccess::file_exists(abs_path)) {
				DirAccess::remove_absolute(abs_path);
			}
		}
	});

	// Level 1: leaf.tscn
	Node3D *leaf_root = memnew(Node3D);
	leaf_root->set_name("LeafRoot");
	Node3D *leaf_child = memnew(Node3D);
	leaf_child->set_name("LeafChild");
	leaf_child->set_position(Vector3(1.0f, 2.0f, 3.0f));
	leaf_root->add_child(leaf_child);
	leaf_child->set_owner(leaf_root);

	Ref<PackedScene> leaf_pack;
	leaf_pack.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(leaf_pack->pack(leaf_root)), static_cast<int64_t>(OK));
	memdelete(leaf_root);
	GDEX_ASSERT_EQ(static_cast<int64_t>(ResourceSaver::get_singleton()->save(leaf_pack, leaf_path)), static_cast<int64_t>(OK));

	Ref<PackedScene> leaf_loaded = ResourceLoader::get_singleton()->load(leaf_path, "PackedScene", ResourceLoader::CACHE_MODE_REPLACE);
	GDEX_ASSERT_TRUE(leaf_loaded.is_valid());

	// Level 2: mid.tscn instantiates leaf.tscn with editable_instance and overrides LeafChild + persists signal.
	Node3D *mid_root = memnew(Node3D);
	mid_root->set_name("MidRoot");
	Node3D *mid_child = memnew(Node3D);
	mid_child->set_name("MidChild");
	mid_root->add_child(mid_child);
	mid_child->set_owner(mid_root);

	Node *leaf_inst = leaf_loaded->instantiate();
	GDEX_ASSERT_TRUE(leaf_inst != nullptr);
	leaf_inst->set_name("LeafInst");
	mid_root->add_child(leaf_inst);
	leaf_inst->set_owner(mid_root);
	mid_root->set_editable_instance(leaf_inst, true);

	Node3D *mid_leaf_child = Object::cast_to<Node3D>(leaf_inst->get_node_or_null(NodePath("LeafChild")));
	GDEX_ASSERT_TRUE(mid_leaf_child != nullptr);
	mid_leaf_child->set_position(Vector3(10.0f, 20.0f, 30.0f));
	mid_root->connect("renamed", Callable(mid_leaf_child, "hide"), Object::CONNECT_PERSIST);

	Ref<PackedScene> mid_pack;
	mid_pack.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(mid_pack->pack(mid_root)), static_cast<int64_t>(OK));
	memdelete(mid_root);
	GDEX_ASSERT_EQ(static_cast<int64_t>(ResourceSaver::get_singleton()->save(mid_pack, mid_path)), static_cast<int64_t>(OK));

	Ref<PackedScene> mid_loaded = ResourceLoader::get_singleton()->load(mid_path, "PackedScene", ResourceLoader::CACHE_MODE_REPLACE);
	GDEX_ASSERT_TRUE(mid_loaded.is_valid());

	// Level 3: top_packed instantiates mid.tscn with editable_instance and overrides LeafInst/LeafChild + adds TopAdded.
	Node3D *top_root = memnew(Node3D);
	top_root->set_name("TopRoot");
	Node *mid_inst = mid_loaded->instantiate();
	GDEX_ASSERT_TRUE(mid_inst != nullptr);
	mid_inst->set_name("MidInst");
	top_root->add_child(mid_inst);
	mid_inst->set_owner(top_root);
	top_root->set_editable_instance(mid_inst, true);

	Node *top_leaf_inst = mid_inst->get_node_or_null(NodePath("LeafInst"));
	GDEX_ASSERT_TRUE(top_leaf_inst != nullptr);
	Node3D *top_leaf_child = Object::cast_to<Node3D>(top_leaf_inst->get_node_or_null(NodePath("LeafChild")));
	GDEX_ASSERT_TRUE(top_leaf_child != nullptr);
	top_leaf_child->set_position(Vector3(100.0f, 200.0f, 300.0f));
	top_leaf_child->set_scale(Vector3(2.0f, 2.0f, 2.0f));

	Node3D *top_added = memnew(Node3D);
	top_added->set_name("TopAdded");
	top_leaf_inst->add_child(top_added);
	top_added->set_owner(top_root);

	Ref<PackedScene> top_packed;
	top_packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(top_packed->pack(top_root)), static_cast<int64_t>(OK));
	memdelete(top_root);

	// Native reference instance.
	Node *ref_root = top_packed->instantiate();
	GDEX_ASSERT_TRUE(ref_root != nullptr);
	uint64_t ref_id = ref_root->get_instance_id();
	ctx.add_teardown([ref_id]() {
		Node *n = Object::cast_to<Node>(ObjectDB::get_instance(ref_id));
		if (n != nullptr) {
			memdelete(n);
		}
	});

	// Sliced instance.
	Ref<DSSceneSlicer> slicer;
	slicer.instantiate();
	GDEX_ASSERT_TRUE(slicer->start_instantiate_only(top_packed));
	int ticks = 0;
	while (!slicer->tick(1) && ticks < 200) {
		ticks++;
	}
	GDEX_EXPECT_TRUE(slicer->is_done());
	Node *sliced_root = slicer->take_root();
	GDEX_ASSERT_TRUE(sliced_root != nullptr);
	uint64_t sliced_id = sliced_root->get_instance_id();
	ctx.add_teardown([sliced_id]() {
		Node *n = Object::cast_to<Node>(ObjectDB::get_instance(sliced_id));
		if (n != nullptr) {
			memdelete(n);
		}
	});

	Node3D *ref_leaf_child = Object::cast_to<Node3D>(ref_root->get_node_or_null(NodePath("MidInst/LeafInst/LeafChild")));
	Node3D *sliced_leaf_child = Object::cast_to<Node3D>(sliced_root->get_node_or_null(NodePath("MidInst/LeafInst/LeafChild")));
	GDEX_ASSERT_TRUE(ref_leaf_child != nullptr);
	GDEX_ASSERT_TRUE(sliced_leaf_child != nullptr);

	GDEX_EXPECT_TRUE(sliced_leaf_child->get_position().is_equal_approx(ref_leaf_child->get_position()));
	GDEX_EXPECT_TRUE(sliced_leaf_child->get_position().is_equal_approx(Vector3(100.0f, 200.0f, 300.0f)));
	GDEX_EXPECT_TRUE(sliced_leaf_child->get_scale().is_equal_approx(ref_leaf_child->get_scale()));
	GDEX_EXPECT_TRUE(sliced_leaf_child->get_scale().is_equal_approx(Vector3(2.0f, 2.0f, 2.0f)));

	GDEX_EXPECT_TRUE(ref_root->get_node_or_null(NodePath("MidInst/LeafInst/TopAdded")) != nullptr);
	GDEX_EXPECT_TRUE(sliced_root->get_node_or_null(NodePath("MidInst/LeafInst/TopAdded")) != nullptr);

	Node *ref_mid_inst = ref_root->get_node_or_null(NodePath("MidInst"));
	Node *sliced_mid_inst = sliced_root->get_node_or_null(NodePath("MidInst"));
	GDEX_ASSERT_TRUE(ref_mid_inst != nullptr);
	GDEX_ASSERT_TRUE(sliced_mid_inst != nullptr);
	GDEX_EXPECT_TRUE(ref_mid_inst->is_connected("renamed", Callable(ref_leaf_child, "hide")));
	GDEX_EXPECT_TRUE(sliced_mid_inst->is_connected("renamed", Callable(sliced_leaf_child, "hide")));
	GDEX_EXPECT_TRUE(sliced_leaf_child->is_visible());
	sliced_mid_inst->emit_signal("renamed");
	GDEX_EXPECT_FALSE(sliced_leaf_child->is_visible());
}

GDEX_TEST_T(scene_slicer, remaps_array_mesh_surface_local_to_scene_material, gdextest::TAG_UNIT) {
	Ref<StandardMaterial3D> local_mat;
	local_mat.instantiate();
	local_mat->set_local_to_scene(true);
	local_mat->set_albedo(Color(0.3f, 0.6f, 0.9f, 1.0f));

	Ref<BoxMesh> box;
	box.instantiate();
	Ref<ArrayMesh> am;
	am.instantiate();
	am->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, box->get_mesh_arrays());
	am->surface_set_material(0, local_mat);

	Node3D *src = memnew(Node3D);
	src->set_name("ArrayMeshLocalRoot");
	MeshInstance3D *mi = memnew(MeshInstance3D);
	mi->set_name("Mesh");
	mi->set_mesh(am);
	src->add_child(mi);
	mi->set_owner(src);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(src)), static_cast<int64_t>(OK));
	memdelete(src);

	auto instantiate_sliced = [&ctx, &packed]() -> Node * {
		Ref<DSSceneSlicer> slicer;
		slicer.instantiate();
		if (!slicer->start_instantiate_only(packed)) {
			return nullptr;
		}
		int ticks = 0;
		while (!slicer->tick(1) && ticks < 100) {
			ticks++;
		}
		if (!slicer->is_done()) {
			return nullptr;
		}
		Node *root = slicer->take_root();
		if (root != nullptr) {
			uint64_t root_id = root->get_instance_id();
			ctx.add_teardown([root_id]() {
				Node *n = Object::cast_to<Node>(ObjectDB::get_instance(root_id));
				if (n != nullptr) {
					memdelete(n);
				}
			});
		}
		return root;
	};

	Node *inst1 = instantiate_sliced();
	Node *inst2 = instantiate_sliced();
	GDEX_ASSERT_TRUE(inst1 != nullptr);
	GDEX_ASSERT_TRUE(inst2 != nullptr);

	MeshInstance3D *m1 = Object::cast_to<MeshInstance3D>(inst1->get_node_or_null(NodePath("Mesh")));
	MeshInstance3D *m2 = Object::cast_to<MeshInstance3D>(inst2->get_node_or_null(NodePath("Mesh")));
	GDEX_ASSERT_TRUE(m1 != nullptr);
	GDEX_ASSERT_TRUE(m2 != nullptr);
	Ref<ArrayMesh> am1 = m1->get_mesh();
	Ref<ArrayMesh> am2 = m2->get_mesh();
	GDEX_ASSERT_TRUE(am1.is_valid());
	GDEX_ASSERT_TRUE(am2.is_valid());
	GDEX_EXPECT_TRUE(am1.ptr() != am2.ptr());
	Ref<Material> mat1 = am1->surface_get_material(0);
	Ref<Material> mat2 = am2->surface_get_material(0);
	GDEX_ASSERT_TRUE(mat1.is_valid());
	GDEX_ASSERT_TRUE(mat2.is_valid());
	GDEX_EXPECT_TRUE(mat1.ptr() != mat2.ptr());
	GDEX_EXPECT_TRUE(mat1.ptr() != local_mat.ptr());
}

} // namespace
