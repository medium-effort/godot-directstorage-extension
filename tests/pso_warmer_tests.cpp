// Unit tests for DSPsoWarmer.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "integration/ds_pso_warmer.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/box_mesh.hpp>
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/display_server.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/environment.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/gpu_particles3d.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/multiplayer_spawner.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/orm_material3d.hpp>
#include <godot_cpp/classes/packed_scene.hpp>
#include <godot_cpp/classes/particle_process_material.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/resource_saver.hpp>
#include <godot_cpp/classes/scene_tree.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/classes/voxel_gi.hpp>
#include <godot_cpp/classes/window.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>

namespace {

using namespace godot;

int s_warmer_finished_calls = 0;

void on_warmer_finished() {
	s_warmer_finished_calls++;
}

Node *get_warmer_test_root() {
	SceneTree *tree = Object::cast_to<SceneTree>(Engine::get_singleton()->get_main_loop());
	if (!tree) {
		return nullptr;
	}
	return tree->get_root();
}

Node *create_warmer_parent(gdextest::TestContext &ctx, const char *p_name) {
	Node *tree_root = get_warmer_test_root();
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

GDEX_TEST_T(pso_warmer, scan_deduplicates_material_permutations, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<BoxMesh> box;
	box.instantiate();

	Ref<StandardMaterial3D> mat_a1;
	mat_a1.instantiate();
	mat_a1->set_albedo(Color(1.0f, 0.2f, 0.2f, 1.0f));

	Ref<StandardMaterial3D> mat_a2;
	mat_a2.instantiate();
	mat_a2->set_albedo(Color(0.2f, 1.0f, 0.2f, 1.0f));

	Ref<StandardMaterial3D> mat_b;
	mat_b.instantiate();
	mat_b->set_feature(BaseMaterial3D::FEATURE_EMISSION, true);

	Node3D *root_node = memnew(Node3D);
	root_node->set_name("ScanRoot");

	for (int i = 0; i < 6; ++i) {
		MeshInstance3D *mi = memnew(MeshInstance3D);
		mi->set_name(vformat("M_%d", i));
		mi->set_mesh(box);
		if (i < 3) {
			mi->set_material_override(mat_a1);
		} else if (i < 5) {
			mi->set_material_override(mat_a2);
		} else {
			mi->set_material_override(mat_b);
		}
		root_node->add_child(mi);
		mi->set_owner(root_node);
	}

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	s_warmer_finished_calls = 0;
	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	warmer->connect("finished", callable_mp_static(&on_warmer_finished));

	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer->tick(0));
	GDEX_EXPECT_TRUE(warmer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_phase()), static_cast<int64_t>(DSPsoWarmer::PHASE_DONE));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(2));
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_warmer_finished_calls), static_cast<int64_t>(1));

	// Subsequent ticks must not re-emit finished.
	GDEX_EXPECT_TRUE(warmer->tick(4000));
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_warmer_finished_calls), static_cast<int64_t>(1));
}

GDEX_TEST_T(pso_warmer, scan_invalid_inputs_return_false, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();

	TypedArray<PackedScene> empty_scenes;
	GDEX_EXPECT_FALSE(warmer->start(nullptr, empty_scenes, true));

	Node3D *off_tree = memnew(Node3D);
	GDEX_EXPECT_FALSE(warmer->start(off_tree, empty_scenes, true));
	memdelete(off_tree);

	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_phase()), static_cast<int64_t>(DSPsoWarmer::PHASE_IDLE));
}

GDEX_TEST_T(pso_warmer, headless_start_completes_cleanly, gdextest::TAG_UNIT) {
	DisplayServer *ds = DisplayServer::get_singleton();
	if (ds == nullptr || ds->get_name() != String("headless")) {
		GDEX_SKIP("Requires headless display server");
	}

	Node *parent = create_warmer_parent(ctx, "WarmerHeadlessParent");
	GDEX_ASSERT_TRUE(parent != nullptr);

	Ref<BoxMesh> box;
	box.instantiate();
	Node3D *root_node = memnew(Node3D);
	MeshInstance3D *mi = memnew(MeshInstance3D);
	mi->set_mesh(box);
	root_node->add_child(mi);
	mi->set_owner(root_node);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	s_warmer_finished_calls = 0;
	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	warmer->connect("finished", callable_mp_static(&on_warmer_finished));

	GDEX_ASSERT_TRUE(warmer->start(parent, scenes, true));
	GDEX_EXPECT_TRUE(warmer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_phase()), static_cast<int64_t>(DSPsoWarmer::PHASE_DONE));
	GDEX_EXPECT_EQ(static_cast<int64_t>(s_warmer_finished_calls), static_cast<int64_t>(1));
}

GDEX_TEST_T(pso_warmer, fingerprint_deterministic_and_non_empty, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();

	Viewport *vp = nullptr;
	if (SceneTree *tree = Object::cast_to<SceneTree>(Engine::get_singleton()->get_main_loop())) {
		vp = tree->get_root();
	}

	const String fp1 = warmer->compute_fingerprint(vp);
	const String fp2 = warmer->compute_fingerprint(vp);
	GDEX_EXPECT_FALSE(fp1.is_empty());
	GDEX_EXPECT_TRUE(fp1 == fp2);
}

GDEX_TEST_T(pso_warmer, cancel_resets_state_cleanly, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<BoxMesh> box;
	box.instantiate();
	Ref<StandardMaterial3D> mat;
	mat.instantiate();

	Node3D *root_node = memnew(Node3D);
	MeshInstance3D *mi = memnew(MeshInstance3D);
	mi->set_mesh(box);
	mi->set_material_override(mat);
	root_node->add_child(mi);
	mi->set_owner(root_node);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_phase()), static_cast<int64_t>(DSPsoWarmer::PHASE_SCANNING));

	warmer->cancel();
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_phase()), static_cast<int64_t>(DSPsoWarmer::PHASE_IDLE));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(0));
	GDEX_EXPECT_FALSE(warmer->is_done());
	GDEX_EXPECT_FALSE(warmer->tick(4000));
}

GDEX_TEST_T(pso_warmer, scan_includes_gpu_particles_with_default_pass_material, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<BoxMesh> box;
	box.instantiate();

	Ref<ParticleProcessMaterial> pm1;
	pm1.instantiate();
	pm1->set_gravity(Vector3(0.0f, -2.0f, 0.0f));

	Ref<ParticleProcessMaterial> pm2;
	pm2.instantiate();
	pm2->set_gravity(Vector3(0.0f, -5.0f, 0.0f));

	Node3D *root_node = memnew(Node3D);
	root_node->set_name("ParticlesScanRoot");

	GPUParticles3D *gp1 = memnew(GPUParticles3D);
	gp1->set_name("GP1");
	gp1->set_draw_pass_mesh(0, box);
	gp1->set_process_material(pm1);
	root_node->add_child(gp1);
	gp1->set_owner(root_node);

	GPUParticles3D *gp2 = memnew(GPUParticles3D);
	gp2->set_name("GP2");
	gp2->set_draw_pass_mesh(0, box);
	gp2->set_process_material(pm2);
	root_node->add_child(gp2);
	gp2->set_owner(root_node);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer->tick(0));
	GDEX_EXPECT_TRUE(warmer->is_done());
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(2));
}

GDEX_TEST_T(pso_warmer, cache_is_scoped_per_scene_set, gdextest::TAG_UNIT) {
	const String cache_file = "user://ds_pso_test_scoped_cache.cfg";
	const String scene_a_path = "user://ds_pso_test_a.scn";
	const String scene_b_path = "user://ds_pso_test_b.scn";

	ctx.add_teardown([cache_file, scene_a_path, scene_b_path]() {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		for (const String &p : {cache_file, scene_a_path, scene_b_path}) {
			String abs_p = ps ? ps->globalize_path(p) : p;
			if (FileAccess::file_exists(abs_p)) {
				DirAccess::remove_absolute(abs_p);
			}
		}
	});

	auto make_saved_scene = [](const String &p_path) -> Ref<PackedScene> {
		Node3D *r = memnew(Node3D);
		r->set_name("Root");
		Ref<PackedScene> pk;
		pk.instantiate();
		pk->pack(r);
		memdelete(r);
		ResourceSaver::get_singleton()->save(pk, p_path);
		return ResourceLoader::get_singleton()->load(p_path, "", ResourceLoader::CACHE_MODE_IGNORE);
	};

	Ref<PackedScene> scene_a = make_saved_scene(scene_a_path);
	Ref<PackedScene> scene_b = make_saved_scene(scene_b_path);
	GDEX_ASSERT_TRUE(scene_a.is_valid() && !scene_a->get_path().is_empty());
	GDEX_ASSERT_TRUE(scene_b.is_valid() && !scene_b->get_path().is_empty());

	Node3D *mem_root = memnew(Node3D);
	Ref<PackedScene> scene_mem;
	scene_mem.instantiate();
	scene_mem->pack(mem_root);
	memdelete(mem_root);

	Viewport *vp = nullptr;
	if (SceneTree *tree = Object::cast_to<SceneTree>(Engine::get_singleton()->get_main_loop())) {
		vp = tree->get_root();
	}

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	warmer->set_cache_path(cache_file);
	warmer->clear_cache();

	TypedArray<PackedScene> arr_a;
	arr_a.push_back(scene_a);
	TypedArray<PackedScene> arr_b;
	arr_b.push_back(scene_b);
	TypedArray<PackedScene> arr_mem;
	arr_mem.push_back(scene_mem);

	warmer->_save_cache_for_scenes_for_testing(vp, arr_a);
	GDEX_EXPECT_TRUE(warmer->is_cache_warm(vp, arr_a));
	GDEX_EXPECT_FALSE(warmer->is_cache_warm(vp, arr_b));
	GDEX_EXPECT_FALSE(warmer->is_cache_warm(vp, arr_mem));
}

GDEX_TEST_T(pso_warmer, orm_and_standard_materials_produce_distinct_keys, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<BoxMesh> box;
	box.instantiate();

	Ref<StandardMaterial3D> std_mat;
	std_mat.instantiate();

	Ref<ORMMaterial3D> orm_mat;
	orm_mat.instantiate();

	Node3D *root_node = memnew(Node3D);
	root_node->set_name("MatClassRoot");

	MeshInstance3D *m1 = memnew(MeshInstance3D);
	m1->set_name("StdMesh");
	m1->set_mesh(box);
	m1->set_material_override(std_mat);
	root_node->add_child(m1);
	m1->set_owner(root_node);

	MeshInstance3D *m2 = memnew(MeshInstance3D);
	m2->set_name("OrmMesh");
	m2->set_mesh(box);
	m2->set_material_override(orm_mat);
	root_node->add_child(m2);
	m2->set_owner(root_node);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer->tick(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(2));
}

GDEX_TEST_T(pso_warmer, alpha_antialiasing_distinguishes_permutations, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<BoxMesh> box;
	box.instantiate();

	Ref<StandardMaterial3D> mat_off;
	mat_off.instantiate();
	mat_off->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA_SCISSOR);
	mat_off->set_alpha_antialiasing(BaseMaterial3D::ALPHA_ANTIALIASING_OFF);

	Ref<StandardMaterial3D> mat_a2c;
	mat_a2c.instantiate();
	mat_a2c->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA_SCISSOR);
	mat_a2c->set_alpha_antialiasing(BaseMaterial3D::ALPHA_ANTIALIASING_ALPHA_TO_COVERAGE);

	Node3D *root_node = memnew(Node3D);
	root_node->set_name("AlphaAARoot");

	MeshInstance3D *m1 = memnew(MeshInstance3D);
	m1->set_name("AAOff");
	m1->set_mesh(box);
	m1->set_material_override(mat_off);
	root_node->add_child(m1);
	m1->set_owner(root_node);

	MeshInstance3D *m2 = memnew(MeshInstance3D);
	m2->set_name("AAA2C");
	m2->set_mesh(box);
	m2->set_material_override(mat_a2c);
	root_node->add_child(m2);
	m2->set_owner(root_node);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer->tick(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(2));
}

GDEX_TEST_T(pso_warmer, scans_packed_scene_properties_and_spawnable_scenes, gdextest::TAG_UNIT) {
	Ref<BoxMesh> box;
	box.instantiate();

	// Scene A stored directly as a PackedScene property/metadata on a node.
	Ref<StandardMaterial3D> mat_prop;
	mat_prop.instantiate();
	mat_prop->set_shading_mode(BaseMaterial3D::SHADING_MODE_UNSHADED);
	Node3D *prop_root = memnew(Node3D);
	prop_root->set_name("PropSceneRoot");
	MeshInstance3D *prop_mi = memnew(MeshInstance3D);
	prop_mi->set_name("PropMesh");
	prop_mi->set_mesh(box);
	prop_mi->set_material_override(mat_prop);
	prop_root->add_child(prop_mi);
	prop_mi->set_owner(prop_root);
	Ref<PackedScene> prop_scene;
	prop_scene.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(prop_scene->pack(prop_root)), static_cast<int64_t>(OK));
	memdelete(prop_root);

	// Scene B saved under user:// and referenced by MultiplayerSpawner._spawnable_scenes.
	Ref<StandardMaterial3D> mat_spawn;
	mat_spawn.instantiate();
	mat_spawn->set_blend_mode(BaseMaterial3D::BLEND_MODE_ADD);
	Node3D *spawn_root = memnew(Node3D);
	spawn_root->set_name("SpawnSceneRoot");
	MeshInstance3D *spawn_mi = memnew(MeshInstance3D);
	spawn_mi->set_name("SpawnMesh");
	spawn_mi->set_mesh(box);
	spawn_mi->set_material_override(mat_spawn);
	spawn_root->add_child(spawn_mi);
	spawn_mi->set_owner(spawn_root);
	Ref<PackedScene> spawn_scene;
	spawn_scene.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(spawn_scene->pack(spawn_root)), static_cast<int64_t>(OK));
	memdelete(spawn_root);

	const String spawn_path = "user://gdextest_pso_spawnable_tmp.scn";
	GDEX_ASSERT_EQ(static_cast<int64_t>(ResourceSaver::get_singleton()->save(spawn_scene, spawn_path)), static_cast<int64_t>(OK));
	ctx.add_teardown([spawn_path]() {
		ProjectSettings *ps = ProjectSettings::get_singleton();
		String abs_path = ps != nullptr ? ps->globalize_path(spawn_path) : spawn_path;
		if (FileAccess::file_exists(abs_path)) {
			DirAccess::remove_absolute(abs_path);
		}
	});

	Node3D *main_root = memnew(Node3D);
	main_root->set_name("SpawnerMainRoot");
	main_root->set_meta("extra_scene", prop_scene);

	MultiplayerSpawner *spawner = memnew(MultiplayerSpawner);
	spawner->set_name("Spawner");
	PackedStringArray spawn_list;
	spawn_list.push_back(spawn_path);
	spawner->set("_spawnable_scenes", spawn_list);
	main_root->add_child(spawner);
	spawner->set_owner(main_root);

	Ref<PackedScene> main_packed;
	main_packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(main_packed->pack(main_root)), static_cast<int64_t>(OK));
	memdelete(main_root);

	TypedArray<PackedScene> scenes;
	scenes.push_back(main_packed);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer->tick(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(2));

	// With scan_spawnable_scenes = false, only the PackedScene property is scanned.
	Ref<DSPsoWarmer> warmer_no_spawn;
	warmer_no_spawn.instantiate();
	warmer_no_spawn->set_scan_spawnable_scenes(false);
	GDEX_ASSERT_TRUE(warmer_no_spawn->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer_no_spawn->tick(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer_no_spawn->get_permutation_count()), static_cast<int64_t>(1));
}

GDEX_TEST_T(pso_warmer, environment_override_changes_fingerprint, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<Environment> env;
	env.instantiate();
	env->set_ssao_enabled(false);
	env->set_sdfgi_enabled(false);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	const String fp_none = warmer->compute_fingerprint(nullptr);

	warmer->set_environment_override(env);
	const String fp_base = warmer->compute_fingerprint(nullptr);
	GDEX_EXPECT_TRUE(fp_none != fp_base);

	env->set_ssao_enabled(true);
	const String fp_ssao = warmer->compute_fingerprint(nullptr);
	GDEX_EXPECT_TRUE(fp_base != fp_ssao);

	env->set_sdfgi_enabled(true);
	const String fp_sdfgi = warmer->compute_fingerprint(nullptr);
	GDEX_EXPECT_TRUE(fp_ssao != fp_sdfgi);
}

GDEX_TEST_T(pso_warmer, minimal_voxel_gi_does_not_crash_scan, gdextest::TAG_UNIT) {
	(void)ctx;

	Ref<BoxMesh> box;
	box.instantiate();
	Ref<StandardMaterial3D> mat;
	mat.instantiate();

	Node3D *root_node = memnew(Node3D);
	root_node->set_name("VoxelGIRoot");

	VoxelGI *vgi = memnew(VoxelGI);
	vgi->set_name("VoxelGI");
	root_node->add_child(vgi);
	vgi->set_owner(root_node);

	MeshInstance3D *mi = memnew(MeshInstance3D);
	mi->set_name("Mesh");
	mi->set_mesh(box);
	mi->set_material_override(mat);
	root_node->add_child(mi);
	mi->set_owner(root_node);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer->tick(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(1));
}

GDEX_TEST_T(pso_warmer, array_mesh_preserves_uv2_in_surface_scan, gdextest::TAG_UNIT) {
	(void)ctx;

	auto make_quad_mesh = [](bool p_include_uv2) {
		Array arrays;
		arrays.resize(Mesh::ARRAY_MAX);

		PackedVector3Array verts;
		verts.push_back(Vector3(0.0f, 0.0f, 0.0f));
		verts.push_back(Vector3(1.0f, 0.0f, 0.0f));
		verts.push_back(Vector3(0.0f, 1.0f, 0.0f));
		arrays[Mesh::ARRAY_VERTEX] = verts;

		PackedVector3Array normals;
		normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
		normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
		normals.push_back(Vector3(0.0f, 0.0f, 1.0f));
		arrays[Mesh::ARRAY_NORMAL] = normals;

		PackedVector2Array uvs;
		uvs.push_back(Vector2(0.0f, 0.0f));
		uvs.push_back(Vector2(1.0f, 0.0f));
		uvs.push_back(Vector2(0.0f, 1.0f));
		arrays[Mesh::ARRAY_TEX_UV] = uvs;

		if (p_include_uv2) {
			arrays[Mesh::ARRAY_TEX_UV2] = uvs;
		}

		Ref<ArrayMesh> mesh;
		mesh.instantiate();
		mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
		return mesh;
	};

	Ref<ArrayMesh> mesh_uv1 = make_quad_mesh(false);
	Ref<ArrayMesh> mesh_uv2 = make_quad_mesh(true);
	GDEX_ASSERT_EQ(static_cast<uint64_t>(mesh_uv1->surface_get_format(0)) & Mesh::ARRAY_FORMAT_TEX_UV2, 0ULL);
	GDEX_ASSERT_NE(static_cast<uint64_t>(mesh_uv2->surface_get_format(0)) & Mesh::ARRAY_FORMAT_TEX_UV2, 0ULL);

	Ref<StandardMaterial3D> shared_mat;
	shared_mat.instantiate();

	Node3D *root_node = memnew(Node3D);
	root_node->set_name("Uv2ScanRoot");

	MeshInstance3D *mi_uv1 = memnew(MeshInstance3D);
	mi_uv1->set_name("MeshUv1");
	mi_uv1->set_mesh(mesh_uv1);
	mi_uv1->set_material_override(shared_mat);
	root_node->add_child(mi_uv1);
	mi_uv1->set_owner(root_node);

	MeshInstance3D *mi_uv2 = memnew(MeshInstance3D);
	mi_uv2->set_name("MeshUv2");
	mi_uv2->set_mesh(mesh_uv2);
	mi_uv2->set_material_override(shared_mat);
	root_node->add_child(mi_uv2);
	mi_uv2->set_owner(root_node);

	Ref<PackedScene> packed;
	packed.instantiate();
	GDEX_ASSERT_EQ(static_cast<int64_t>(packed->pack(root_node)), static_cast<int64_t>(OK));
	memdelete(root_node);

	TypedArray<PackedScene> scenes;
	scenes.push_back(packed);

	Ref<DSPsoWarmer> warmer;
	warmer.instantiate();
	GDEX_ASSERT_TRUE(warmer->start_scan_only(scenes));
	GDEX_EXPECT_TRUE(warmer->tick(0));
	GDEX_EXPECT_EQ(static_cast<int64_t>(warmer->get_permutation_count()), static_cast<int64_t>(2));
}

} // namespace
