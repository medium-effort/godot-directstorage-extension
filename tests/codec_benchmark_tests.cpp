// DSContext codec benchmark probe suite.
//
// Drives the bound start/poll/cancel_codec_benchmark API through the Engine
// singleton (dynamic Object::call dispatch, same discipline as
// context_lifecycle_tests.cpp) so this TU stays free of ds_context.cpp link
// dependencies. The SoftwareFallback host path must complete the RAM legs;
// GPU legs are asserted done only on a live D3D12 backend and skipped
// otherwise, never silently green.

#include "gdextest/assert.h"
#include "gdextest/engine.h"
#include "gdextest/registry.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>

namespace {

godot::Object *require_singleton(gdextest::TestContext &ctx, const char *p_name) {
	godot::Engine *engine = godot::Engine::get_singleton();
	godot::Object *obj = engine != nullptr ? engine->get_singleton(godot::StringName(p_name)) : nullptr;
	if (obj == nullptr) {
		GDEX_SKIP("DSContext singleton absent: real extension not loaded in this fixture.");
	}
	(void)ctx;
	return obj;
}

godot::Dictionary poll_until_terminal(godot::Object *p_ds, int64_t p_job_id, int p_max_polls) {
	godot::Dictionary snapshot;
	for (int i = 0; i < p_max_polls; i++) {
		snapshot = static_cast<godot::Dictionary>(
			p_ds->call(godot::StringName("poll_codec_benchmark"), p_job_id));
		const godot::String status = godot::String(snapshot.get("status", "unknown"));
		if (status == "done" || status == "cancelled" || status == "unknown") {
			break;
		}
	}
	return snapshot;
}

} // namespace

GDEX_TEST_T(codec_benchmark, start_poll_completes_and_cleans_up, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	if (!static_cast<bool>(ds->call(godot::StringName("is_initialized")))) {
		GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
	}
	const bool is_d3d12 = static_cast<bool>(ds->call(godot::StringName("is_d3d12_backend")));

	godot::Dictionary options;
	options["target_dir"] = "res://.godot/dsgd";
	options["payload_mb"] = int64_t(2);
	options["iterations"] = int64_t(1);
	options["include_fallback"] = false;
	options["clean_fixtures"] = true;
	godot::Array codecs;
	codecs.push_back("none");
	codecs.push_back("gdeflate");
	codecs.push_back("zstd");
	options["codecs"] = codecs;

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 120);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", String())) == godot::String("done"));

	const godot::Array legs = snapshot.get("legs", godot::Array());
	GDEX_ASSERT_EQ(static_cast<int64_t>(legs.size()), int64_t(6));
	int64_t ram_done = 0;
	int64_t gpu_done = 0;
	int64_t gpu_skipped = 0;
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		const godot::String route = godot::String(leg.get("route", String()));
		const godot::String status = godot::String(leg.get("status", String()));
		if (route == "ram" && status == "done") {
			ram_done++;
			GDEX_EXPECT_TRUE(static_cast<double>(leg.get("median_ms", 0.0)) > 0.0);
			GDEX_EXPECT_TRUE(static_cast<double>(leg.get("throughput_mibps", 0.0)) > 0.0);
		}
		if (route == "gpu" && status == "done") {
			gpu_done++;
		}
		if (route == "gpu" && status == "skipped") {
			gpu_skipped++;
		}
	}
	// All three fixture codecs must produce real RAM numbers on any backend
	// (the test build is an editor/debug target, so the Zstd fixture keeps
	// its requested codec; a fixture stored as another codec skips honestly
	// and would fail this count rather than pass silently).
	GDEX_EXPECT_EQ(ram_done, int64_t(3));
	if (is_d3d12) {
		GDEX_EXPECT_EQ(gpu_done, int64_t(3));
	} else {
		GDEX_EXPECT_EQ(gpu_skipped, int64_t(3));
	}
	// Temp fixtures are removed before the terminal snapshot is reported.
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("temp_dir", String())).is_empty());
	GDEX_EXPECT_TRUE(static_cast<godot::Dictionary>(snapshot.get("recommendations", godot::Dictionary())).has("gdeflate"));

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, second_start_refused_and_cancel_cleans_up, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	if (!static_cast<bool>(ds->call(godot::StringName("is_initialized")))) {
		GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
	}

	godot::Dictionary options;
	options["target_dir"] = "res://.godot/dsgd";
	options["payload_mb"] = int64_t(2);
	options["iterations"] = int64_t(3);
	options["include_fallback"] = true;
	options["clean_fixtures"] = true;
	godot::Array codecs;
	codecs.push_back("gdeflate");
	options["codecs"] = codecs;

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options)), int64_t(0));

	ds->call(godot::StringName("cancel_codec_benchmark"), job_id);
	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 10);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", String())) == godot::String("cancelled"));
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("temp_dir", String())).is_empty());

	// After cancellation a fresh job can start and complete.
	const int64_t job2 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job2 > 0);
	ds->call(godot::StringName("cancel_codec_benchmark"), job2);
	GDEX_EXPECT_TRUE(godot::String(poll_until_terminal(ds, job2, 10).get("status", String())) == godot::String("cancelled"));

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, thorough_payload_sub_batches_under_queue_cap, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	if (!static_cast<bool>(ds->call(godot::StringName("is_initialized")))) {
		GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
	}
	const bool is_d3d12 = static_cast<bool>(ds->call(godot::StringName("is_d3d12_backend")));

	// Force the minimum queue capacity so the 64 MiB Thorough Zstd payload
	// (64 frames x 4 chunks = 256 requests) cannot fit one batch slot
	// (ceiling 62 at capacity 128) and must sub-batch. Slot admission reads
	// the live capacity, so lowering needs no re-init; restore in teardown.
	const int64_t prior_capacity = static_cast<int64_t>(ds->call(godot::StringName("get_queue_capacity")));
	ctx.add_teardown([ds, prior_capacity]() {
		ds->call(godot::StringName("set_queue_capacity"), prior_capacity);
	});
	ds->call(godot::StringName("set_queue_capacity"), int64_t(128));

	godot::Dictionary options;
	options["target_dir"] = "res://.godot/dsgd";
	options["payload_mb"] = int64_t(64);
	options["iterations"] = int64_t(1);
	options["include_fallback"] = false;
	options["clean_fixtures"] = true;
	godot::Array codecs;
	codecs.push_back("zstd");
	options["codecs"] = codecs;

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 120);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", String())) == godot::String("done"));

	const godot::Array legs = snapshot.get("legs", godot::Array());
	GDEX_ASSERT_EQ(static_cast<int64_t>(legs.size()), int64_t(2));
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		const godot::String route = godot::String(leg.get("route", String()));
		const godot::String status = godot::String(leg.get("status", String()));
		GDEX_EXPECT_TRUE(godot::String(leg.get("codec", String())) == godot::String("zstd"));
		if (route == "ram") {
			GDEX_EXPECT_TRUE(status == godot::String("done"));
			GDEX_EXPECT_TRUE(godot::String(leg.get("error", String())).is_empty());
			GDEX_EXPECT_TRUE(static_cast<double>(leg.get("median_ms", 0.0)) > 0.0);
			GDEX_EXPECT_TRUE(static_cast<double>(leg.get("throughput_mibps", 0.0)) > 0.0);
		} else if (route == "gpu") {
			if (is_d3d12) {
				GDEX_EXPECT_TRUE(status == godot::String("done"));
				GDEX_EXPECT_TRUE(godot::String(leg.get("error", String())).is_empty());
			} else {
				GDEX_EXPECT_TRUE(status == godot::String("skipped"));
			}
		}
	}
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("temp_dir", String())).is_empty());

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, reuses_persistent_fixtures_and_cleans_on_request, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	if (!static_cast<bool>(ds->call(godot::StringName("is_initialized")))) {
		GDEX_ASSERT_TRUE(static_cast<bool>(ds->call(godot::StringName("initialize_ds"))));
	}

	const godot::String probe_dir = "res://.godot/dsgd/test_reuse_probe/";
	const godot::String fixture_dir = "res://.godot/dsgd/test_reuse_probe/bench_fixtures/v2";
	const godot::String gdeflate_path = fixture_dir.path_join("fixture_gdeflate.dstex");
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const godot::String abs_probe_dir = ps != nullptr ? ps->globalize_path("res://.godot/dsgd/test_reuse_probe") : godot::String("res://.godot/dsgd/test_reuse_probe");
	const godot::String abs_fixtures_root = abs_probe_dir.path_join("bench_fixtures");
	const godot::String abs_fixture_dir = abs_fixtures_root.path_join("v2");
	ctx.add_teardown([abs_fixture_dir, abs_fixtures_root, abs_probe_dir]() {
		godot::DirAccess::remove_absolute(abs_fixture_dir);
		godot::DirAccess::remove_absolute(abs_fixtures_root);
		godot::DirAccess::remove_absolute(abs_probe_dir);
	});

	godot::Dictionary options;
	options["target_dir"] = probe_dir;
	options["payload_mb"] = int64_t(2);
	options["iterations"] = int64_t(1);
	options["include_fallback"] = false;
	godot::Array codecs;
	codecs.push_back("none");
	codecs.push_back("gdeflate");
	options["codecs"] = codecs;

	// Run 1: creates persistent fixtures and leaves them in place.
	const int64_t job1 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job1 > 0);
	const godot::Dictionary snap1 = poll_until_terminal(ds, job1, 120);
	GDEX_EXPECT_TRUE(godot::String(snap1.get("status", String())) == godot::String("done"));
	const godot::Dictionary fp1 = snap1.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(godot::String(fp1.get("target_dir", String())) == godot::String("res://.godot/dsgd/test_reuse_probe"));
	GDEX_EXPECT_FALSE(static_cast<bool>(fp1.get("fixtures_reused", true)));
	GDEX_EXPECT_TRUE(godot::FileAccess::file_exists(gdeflate_path));

	// Run 2: reuses existing fixtures without rewriting or settling.
	const int64_t job2 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job2 > 0);
	const godot::Dictionary snap2 = poll_until_terminal(ds, job2, 120);
	GDEX_EXPECT_TRUE(godot::String(snap2.get("status", String())) == godot::String("done"));
	const godot::Dictionary fp2 = snap2.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<bool>(fp2.get("fixtures_reused", false)));
	GDEX_EXPECT_TRUE(static_cast<double>(fp2.get("fixture_settle_ms", 1.0)) == 0.0);

	// Run 3: include_fallback=true skips Raw SF CPU honestly; clean_fixtures=true deletes all files + dir.
	options["include_fallback"] = true;
	options["clean_fixtures"] = true;
	const int64_t job3 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job3 > 0);
	const godot::Dictionary snap3 = poll_until_terminal(ds, job3, 120);
	GDEX_EXPECT_TRUE(godot::String(snap3.get("status", String())) == godot::String("done"));
	const godot::Array legs3 = snap3.get("legs", godot::Array());
	bool saw_raw_sf_skipped = false;
	const bool is_d3d12 = static_cast<bool>(ds->call(godot::StringName("is_d3d12_backend")));
	for (int i = 0; i < legs3.size(); i++) {
		const godot::Dictionary leg = legs3[i];
		if (godot::String(leg.get("codec", String())) == godot::String("none") &&
				godot::String(leg.get("route", String())) == godot::String("software_fallback")) {
			saw_raw_sf_skipped = godot::String(leg.get("status", String())) == godot::String("skipped");
			const godot::String err = godot::String(leg.get("error", String()));
			GDEX_EXPECT_FALSE(err.is_empty());
			if (is_d3d12) {
				GDEX_EXPECT_TRUE(err.contains("OS page-cache"));
			}
		}
	}
	GDEX_EXPECT_TRUE(saw_raw_sf_skipped);
	GDEX_EXPECT_FALSE(godot::FileAccess::file_exists(gdeflate_path));
	GDEX_EXPECT_FALSE(godot::DirAccess::dir_exists_absolute(abs_fixture_dir));

	ds->call(godot::StringName("shutdown_ds"));
}
