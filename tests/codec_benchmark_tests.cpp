// DSContext codec benchmark probe suite.
//
// Drives the bound start/poll/cancel_codec_benchmark API through the Engine
// singleton (dynamic Object::call dispatch, same discipline as
// context_lifecycle_tests.cpp) with direct C++ access only for DEBUG/DEV-only
// test seams. CPU legs must complete on every host; GPU legs are asserted done
// only when their per-codec GPU path is enabled, and skipped otherwise.

#include "gdextest/assert.h"
#include "gdextest/engine.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "core/ds_request.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <string>

namespace {

const char *BENCH_TARGET_DIR = "res://.godot/dsgd";

godot::Object *require_singleton(gdextest::TestContext &ctx, const char *p_name) {
	godot::Engine *engine = godot::Engine::get_singleton();
	godot::Object *obj = engine != nullptr ? engine->get_singleton(godot::StringName(p_name)) : nullptr;
	if (obj == nullptr) {
		GDEX_SKIP("DSContext singleton absent: real extension not loaded in this fixture.");
	}
	(void)ctx;
	return obj;
}

bool ensure_initialized(godot::Object *p_ds) {
	if (static_cast<bool>(p_ds->call(godot::StringName("is_initialized")))) {
		return true;
	}
	return static_cast<bool>(p_ds->call(godot::StringName("initialize_ds")));
}

bool call_bool(godot::Object *p_ds, const char *p_method) {
	return static_cast<bool>(p_ds->call(godot::StringName(p_method)));
}

bool gpu_enabled_for(godot::Object *p_ds, godot::DSRequest::CompressionFormat p_format) {
	return static_cast<bool>(p_ds->call(godot::StringName("is_gpu_decompression_enabled_for"),
			static_cast<int64_t>(p_format)));
}

struct GpuExpectations {
	bool gdeflate = false;
	bool zstd = false;
	bool raw = false;
};

GpuExpectations expected_gpu(godot::Object *p_ds) {
	GpuExpectations out;
	if (!call_bool(p_ds, "is_d3d12_backend")) {
		return out;
	}
	out.gdeflate = gpu_enabled_for(p_ds, godot::DSRequest::COMPRESSION_GDEFLATE);
	out.zstd = gpu_enabled_for(p_ds, godot::DSRequest::COMPRESSION_ZSTD);
	out.raw = call_bool(p_ds, "is_gpu_decompression_enabled") || out.zstd;
	return out;
}

bool expected_gpu_for_codec(const GpuExpectations &p_expected, const godot::String &p_codec) {
	if (p_codec == godot::String("none")) {
		return p_expected.raw;
	}
	if (p_codec == godot::String("gdeflate")) {
		return p_expected.gdeflate;
	}
	if (p_codec == godot::String("zstd")) {
		return p_expected.zstd;
	}
	return false;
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
		// Polls are asynchronous state-machine steps; allow worker/completion
		// threads time to advance between calls without spamming tight loops.
		godot::OS::get_singleton()->delay_msec(1);
	}
	return snapshot;
}

void remove_benchmark_tree_abs(const godot::String &p_abs) {
	if (!godot::DirAccess::dir_exists_absolute(p_abs)) {
		godot::DirAccess::remove_absolute(p_abs);
		return;
	}
	godot::Ref<godot::DirAccess> dir = godot::DirAccess::open(p_abs);
	if (dir.is_valid()) {
		godot::PackedStringArray files = dir->get_files();
		for (int i = 0; i < files.size(); i++) {
			godot::DirAccess::remove_absolute(p_abs.path_join(files[i]));
		}
		godot::PackedStringArray dirs = dir->get_directories();
		for (int i = 0; i < dirs.size(); i++) {
			remove_benchmark_tree_abs(p_abs.path_join(dirs[i]));
		}
	}
	godot::DirAccess::remove_absolute(p_abs);
}

void remove_benchmark_tree_res(const godot::String &p_res_path) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const godot::String abs = ps != nullptr ? ps->globalize_path(p_res_path) : p_res_path;
	remove_benchmark_tree_abs(abs);
}

godot::Dictionary find_leg(const godot::Dictionary &p_snapshot, const char *p_codec, const char *p_route) {
	const godot::Array legs = p_snapshot.get("legs", godot::Array());
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		if (godot::String(leg.get("codec", godot::String())) == godot::String(p_codec) &&
				godot::String(leg.get("route", godot::String())) == godot::String(p_route)) {
			return leg;
		}
	}
	return godot::Dictionary();
}

godot::Dictionary base_options(int p_payload_mb, int p_iterations, bool p_clean_fixtures = true) {
	godot::Dictionary options;
	options["target_dir"] = BENCH_TARGET_DIR;
	options["payload_mb"] = static_cast<int64_t>(p_payload_mb);
	options["iterations"] = static_cast<int64_t>(p_iterations);
	options["include_fallback"] = false;
	options["clean_fixtures"] = p_clean_fixtures;
	return options;
}

godot::Array all_codecs() {
	godot::Array codecs;
	codecs.push_back("none");
	codecs.push_back("gdeflate");
	codecs.push_back("zstd");
	return codecs;
}

godot::Array single_codec(const char *p_codec) {
	godot::Array codecs;
	codecs.push_back(p_codec);
	return codecs;
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
godot::DSContext *require_native_context(gdextest::TestContext &ctx) {
	godot::DSContext *native = godot::DSContext::get_singleton();
	if (native == nullptr) {
		GDEX_SKIP("DSContext native singleton absent.");
	}
	(void)ctx;
	return native;
}
#endif

} // namespace

GDEX_TEST_T(codec_benchmark, start_poll_completes_and_cleans_up, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));
	const bool is_d3d12 = call_bool(ds, "is_d3d12_backend");
	const GpuExpectations expected = expected_gpu(ds);

	godot::Dictionary options = base_options(2, 1);
	options["codecs"] = all_codecs();

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 8000);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp = snapshot.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<bool>(fp.get("include_vram_upload", !is_d3d12)) == is_d3d12);

	const godot::Array legs = snapshot.get("legs", godot::Array());
	GDEX_ASSERT_EQ(static_cast<int64_t>(legs.size()), int64_t(6));
	int64_t cpu_done = 0;
	int64_t gpu_done = 0;
	int64_t gpu_skipped = 0;
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		const godot::String codec = godot::String(leg.get("codec", godot::String()));
		const godot::String route = godot::String(leg.get("route", godot::String()));
		const godot::String status = godot::String(leg.get("status", godot::String()));
		if (route == godot::String("cpu")) {
			GDEX_EXPECT_TRUE(status == godot::String("done"));
			if (status == godot::String("done")) {
				cpu_done++;
			}
			const double median_ms = static_cast<double>(leg.get("median_ms", 0.0));
			const double io_median_ms = static_cast<double>(leg.get("io_median_ms", 0.0));
			const double upload_ms = static_cast<double>(leg.get("upload_ms", 0.0));
			GDEX_EXPECT_TRUE(median_ms > 0.0);
			GDEX_EXPECT_TRUE(static_cast<double>(leg.get("throughput_mibps", 0.0)) > 0.0);
			if (is_d3d12) {
				GDEX_EXPECT_TRUE(upload_ms > 0.0);
				GDEX_EXPECT_TRUE(io_median_ms > 0.0);
				GDEX_EXPECT_TRUE(median_ms >= io_median_ms);
			} else {
				GDEX_EXPECT_TRUE(upload_ms == 0.0);
				GDEX_EXPECT_TRUE(io_median_ms == median_ms);
			}
		} else if (route == godot::String("gpu")) {
			if (expected_gpu_for_codec(expected, codec)) {
				GDEX_EXPECT_TRUE(status == godot::String("done"));
				if (status == godot::String("done")) {
					gpu_done++;
				}
			} else {
				GDEX_EXPECT_TRUE(status == godot::String("skipped"));
				GDEX_EXPECT_TRUE(static_cast<int64_t>(leg.get("iterations_done", int64_t(0))) == 0);
				GDEX_EXPECT_FALSE(godot::String(leg.get("error", godot::String())).is_empty());
				if (status == godot::String("skipped")) {
					gpu_skipped++;
				}
			}
		}
	}
	GDEX_EXPECT_EQ(cpu_done, int64_t(3));
	GDEX_EXPECT_EQ(gpu_skipped + gpu_done, int64_t(3));
	GDEX_EXPECT_EQ(gpu_done, static_cast<int64_t>(expected.raw) + static_cast<int64_t>(expected.gdeflate) + static_cast<int64_t>(expected.zstd));
	// Temp fixtures are removed before the terminal snapshot is reported.
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("temp_dir", godot::String())).is_empty());
	const godot::Dictionary recommendations = snapshot.get("recommendations", godot::Dictionary());
	GDEX_EXPECT_TRUE(recommendations.has("gdeflate"));
	const godot::Dictionary gd_rec = recommendations.get("gdeflate", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<double>(gd_rec.get("margin_pct", 0.0)) == 15.0);
	GDEX_EXPECT_FALSE(godot::String(gd_rec.get("cpu_tradeoff_note", godot::String())).is_empty());

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, second_start_refused_and_cancel_cleans_up, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));

	godot::Dictionary options = base_options(2, 3);
	options["include_fallback"] = true;
	options["codecs"] = single_codec("gdeflate");

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options)), int64_t(0));

	ds->call(godot::StringName("cancel_codec_benchmark"), job_id);
	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 10);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("cancelled"));
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("temp_dir", godot::String())).is_empty());

	// After cancellation a fresh job can start and complete.
	const int64_t job2 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job2 > 0);
	ds->call(godot::StringName("cancel_codec_benchmark"), job2);
	GDEX_EXPECT_TRUE(godot::String(poll_until_terminal(ds, job2, 10).get("status", godot::String())) == godot::String("cancelled"));

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, thorough_payload_sub_batches_under_queue_cap, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));
	const bool is_d3d12 = call_bool(ds, "is_d3d12_backend");
	const bool zstd_gpu_expected = is_d3d12 && gpu_enabled_for(ds, godot::DSRequest::COMPRESSION_ZSTD);

	// Force the minimum queue capacity so the 64 MiB Thorough Zstd payload
	// (64 frames x 4 chunks = 256 requests) cannot fit one batch slot
	// (ceiling 62 at capacity 128) and must sub-batch. Slot admission reads
	// the live capacity, so lowering needs no re-init; restore in teardown.
	const int64_t prior_capacity = static_cast<int64_t>(ds->call(godot::StringName("get_queue_capacity")));
	ctx.add_teardown([ds, prior_capacity]() {
		ds->call(godot::StringName("set_queue_capacity"), prior_capacity);
	});
	ds->call(godot::StringName("set_queue_capacity"), int64_t(128));

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	godot::DSContext *native = require_native_context(ctx);
	native->_debug_reset_codec_benchmark_upload_rid_counts_for_testing();
#else
	godot::DSContext *native = nullptr;
	(void)native;
#endif

	godot::Dictionary options = base_options(64, 1);
	options["codecs"] = single_codec("zstd");

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 8000);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp = snapshot.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<bool>(fp.get("include_vram_upload", !is_d3d12)) == is_d3d12);

	const godot::Array legs = snapshot.get("legs", godot::Array());
	GDEX_ASSERT_EQ(static_cast<int64_t>(legs.size()), int64_t(2));
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		const godot::String route = godot::String(leg.get("route", godot::String()));
		const godot::String status = godot::String(leg.get("status", godot::String()));
		GDEX_EXPECT_TRUE(godot::String(leg.get("codec", godot::String())) == godot::String("zstd"));
		if (route == godot::String("cpu")) {
			GDEX_EXPECT_TRUE(status == godot::String("done"));
			GDEX_EXPECT_TRUE(godot::String(leg.get("error", godot::String())).is_empty());
			const double median_ms = static_cast<double>(leg.get("median_ms", 0.0));
			const double io_median_ms = static_cast<double>(leg.get("io_median_ms", 0.0));
			const double upload_ms = static_cast<double>(leg.get("upload_ms", 0.0));
			GDEX_EXPECT_TRUE(median_ms > 0.0);
			GDEX_EXPECT_TRUE(static_cast<double>(leg.get("throughput_mibps", 0.0)) > 0.0);
			if (is_d3d12) {
				GDEX_EXPECT_TRUE(upload_ms > 0.0);
				GDEX_EXPECT_TRUE(io_median_ms > 0.0);
				GDEX_EXPECT_TRUE(median_ms >= io_median_ms);
			} else {
				GDEX_EXPECT_TRUE(upload_ms == 0.0);
				GDEX_EXPECT_TRUE(io_median_ms == median_ms);
			}
		} else if (route == godot::String("gpu")) {
			if (zstd_gpu_expected) {
				GDEX_EXPECT_TRUE(status == godot::String("done"));
				GDEX_EXPECT_TRUE(godot::String(leg.get("error", godot::String())).is_empty());
			} else {
				GDEX_EXPECT_TRUE(status == godot::String("skipped"));
				GDEX_EXPECT_FALSE(godot::String(leg.get("error", godot::String())).is_empty());
			}
		}
	}
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("temp_dir", godot::String())).is_empty());

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	const int64_t created = native->_debug_codec_benchmark_upload_rids_created_for_testing();
	const int64_t freed = native->_debug_codec_benchmark_upload_rids_freed_for_testing();
	if (is_d3d12) {
		GDEX_EXPECT_EQ(created, int64_t(64));
	} else {
		GDEX_EXPECT_EQ(created, int64_t(0));
	}
	GDEX_EXPECT_EQ(freed, created);
#endif

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, include_vram_upload_false_reports_io_only, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));
	const bool is_d3d12 = call_bool(ds, "is_d3d12_backend");
	const GpuExpectations expected = expected_gpu(ds);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	godot::DSContext *native = require_native_context(ctx);
	native->_debug_reset_codec_benchmark_upload_rid_counts_for_testing();
#else
	godot::DSContext *native = nullptr;
	(void)native;
#endif

	godot::Dictionary options = base_options(2, 1);
	options["codecs"] = all_codecs();
	options["include_fallback"] = true;
	options["include_vram_upload"] = false;

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 8000);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp = snapshot.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_FALSE(static_cast<bool>(fp.get("include_vram_upload", true)));

	const godot::Array legs = snapshot.get("legs", godot::Array());
	int64_t cpu_done = 0;
	int64_t sf_done = 0;
	int64_t sf_skipped = 0;
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		const godot::String codec = godot::String(leg.get("codec", godot::String()));
		const godot::String route = godot::String(leg.get("route", godot::String()));
		const godot::String status = godot::String(leg.get("status", godot::String()));
		if (route == godot::String("cpu")) {
			GDEX_EXPECT_TRUE(status == godot::String("done"));
			if (status == godot::String("done")) {
				cpu_done++;
			}
			const double median_ms = static_cast<double>(leg.get("median_ms", 0.0));
			const double io_median_ms = static_cast<double>(leg.get("io_median_ms", 0.0));
			GDEX_EXPECT_TRUE(median_ms > 0.0);
			GDEX_EXPECT_TRUE(static_cast<double>(leg.get("upload_ms", 1.0)) == 0.0);
			GDEX_EXPECT_TRUE(io_median_ms == median_ms);
		} else if (route == godot::String("gpu")) {
			const bool should_run = expected_gpu_for_codec(expected, codec);
			GDEX_EXPECT_TRUE(status == (should_run ? godot::String("done") : godot::String("skipped")));
		} else if (route == godot::String("software_fallback")) {
			if (status == godot::String("done")) {
				sf_done++;
				const double median_ms = static_cast<double>(leg.get("median_ms", 0.0));
				const double io_median_ms = static_cast<double>(leg.get("io_median_ms", 0.0));
				GDEX_EXPECT_TRUE(median_ms > 0.0);
				GDEX_EXPECT_TRUE(static_cast<double>(leg.get("upload_ms", 1.0)) == 0.0);
				GDEX_EXPECT_TRUE(io_median_ms == median_ms);
			} else {
				sf_skipped++;
				GDEX_EXPECT_TRUE(status == godot::String("skipped"));
			}
		}
	}
	GDEX_EXPECT_EQ(cpu_done, int64_t(3));
	if (is_d3d12) {
		GDEX_EXPECT_EQ(sf_done, int64_t(2));
	} else {
		GDEX_EXPECT_EQ(sf_done, int64_t(0));
		GDEX_EXPECT_EQ(sf_skipped, int64_t(3));
	}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	GDEX_EXPECT_EQ(native->_debug_codec_benchmark_upload_rids_created_for_testing(), int64_t(0));
	GDEX_EXPECT_EQ(native->_debug_codec_benchmark_upload_rids_freed_for_testing(), int64_t(0));
#endif

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, include_vram_upload_true_degrades_or_uploads, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));
	const bool is_d3d12 = call_bool(ds, "is_d3d12_backend");
	const GpuExpectations expected = expected_gpu(ds);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	godot::DSContext *native = require_native_context(ctx);
	native->_debug_reset_codec_benchmark_upload_rid_counts_for_testing();
#else
	godot::DSContext *native = nullptr;
	(void)native;
#endif

	godot::Dictionary options = base_options(2, 1);
	options["codecs"] = all_codecs();
	options["include_fallback"] = true;
	options["include_vram_upload"] = true;

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 8000);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp = snapshot.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<bool>(fp.get("include_vram_upload", !is_d3d12)) == is_d3d12);

	const godot::Array legs = snapshot.get("legs", godot::Array());
	int64_t cpu_done = 0;
	int64_t sf_done = 0;
	int64_t sf_skipped = 0;
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		const godot::String codec = godot::String(leg.get("codec", godot::String()));
		const godot::String route = godot::String(leg.get("route", godot::String()));
		const godot::String status = godot::String(leg.get("status", godot::String()));
		if (route == godot::String("cpu")) {
			GDEX_EXPECT_TRUE(status == godot::String("done"));
			if (status == godot::String("done")) {
				cpu_done++;
			}
			const double median_ms = static_cast<double>(leg.get("median_ms", 0.0));
			const double io_median_ms = static_cast<double>(leg.get("io_median_ms", 0.0));
			const double upload_ms = static_cast<double>(leg.get("upload_ms", 0.0));
			if (is_d3d12) {
				GDEX_EXPECT_TRUE(upload_ms > 0.0);
				GDEX_EXPECT_TRUE(io_median_ms > 0.0);
				GDEX_EXPECT_TRUE(median_ms >= io_median_ms);
			} else {
				GDEX_EXPECT_TRUE(upload_ms == 0.0);
				GDEX_EXPECT_TRUE(io_median_ms == median_ms);
			}
			GDEX_EXPECT_TRUE(median_ms > 0.0);
		} else if (route == godot::String("gpu")) {
			const bool should_run = expected_gpu_for_codec(expected, codec);
			GDEX_EXPECT_TRUE(status == (should_run ? godot::String("done") : godot::String("skipped")));
		} else if (route == godot::String("software_fallback")) {
			if (status == godot::String("done")) {
				sf_done++;
				const double median_ms = static_cast<double>(leg.get("median_ms", 0.0));
				const double io_median_ms = static_cast<double>(leg.get("io_median_ms", 0.0));
				const double upload_ms = static_cast<double>(leg.get("upload_ms", 0.0));
				if (is_d3d12) {
					GDEX_EXPECT_TRUE(upload_ms > 0.0);
					GDEX_EXPECT_TRUE(io_median_ms > 0.0);
					GDEX_EXPECT_TRUE(median_ms >= io_median_ms);
				} else {
					GDEX_EXPECT_TRUE(upload_ms == 0.0);
					GDEX_EXPECT_TRUE(io_median_ms == median_ms);
				}
				GDEX_EXPECT_TRUE(median_ms > 0.0);
			} else {
				sf_skipped++;
				GDEX_EXPECT_TRUE(status == godot::String("skipped"));
			}
		}
	}
	GDEX_EXPECT_EQ(cpu_done, int64_t(3));
	if (is_d3d12) {
		GDEX_EXPECT_EQ(sf_done, int64_t(2));
	} else {
		GDEX_EXPECT_EQ(sf_done, int64_t(0));
		GDEX_EXPECT_EQ(sf_skipped, int64_t(3));
	}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	const int64_t created = native->_debug_codec_benchmark_upload_rids_created_for_testing();
	const int64_t freed = native->_debug_codec_benchmark_upload_rids_freed_for_testing();
	if (is_d3d12) {
		// 3 CPU legs x 2 frames = 6, plus 2 SF CPU legs (gdeflate/zstd) x 2 frames = 4.
		GDEX_EXPECT_EQ(created, int64_t(10));
	} else {
		GDEX_EXPECT_EQ(created, int64_t(0));
	}
	GDEX_EXPECT_EQ(freed, created);
#endif

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, fresh_fixture_start_returns_under_frame_budget, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));
	if (!call_bool(ds, "is_d3d12_backend")) {
		ds->call(godot::StringName("shutdown_ds"));
		GDEX_SKIP("D3D12 required for the fresh-fixture settle timing probe.");
	}
	const godot::String target("res://.godot/dsgd_test_fresh_start");
	remove_benchmark_tree_res(target);
	ctx.add_teardown([target]() { remove_benchmark_tree_res(target); });

	godot::Dictionary options = base_options(1, 1, false);
	options["target_dir"] = target;
	options["codecs"] = single_codec("none");

	const int64_t t0 = godot::Time::get_singleton()->get_ticks_msec();
	const int64_t job1 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	const int64_t elapsed1 = godot::Time::get_singleton()->get_ticks_msec() - t0;
	GDEX_ASSERT_TRUE(job1 > 0);
	GDEX_FAIL_UNLESS(elapsed1 < 1500,
			std::string("fresh-fixture start blocked for ") + std::to_string(elapsed1) + " ms");
	const godot::Dictionary snap1 = poll_until_terminal(ds, job1, 7000);
	GDEX_EXPECT_TRUE(godot::String(snap1.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp1 = snap1.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<double>(fp1.get("fixture_settle_ms", 0.0)) >= 2000.0);

	const int64_t t1 = godot::Time::get_singleton()->get_ticks_msec();
	const int64_t job2 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	const int64_t elapsed2 = godot::Time::get_singleton()->get_ticks_msec() - t1;
	GDEX_ASSERT_TRUE(job2 > 0);
	GDEX_FAIL_UNLESS(elapsed2 < 1500,
			std::string("reused-fixture start blocked for ") + std::to_string(elapsed2) + " ms");
	const godot::Dictionary snap2 = poll_until_terminal(ds, job2, 8000);
	GDEX_EXPECT_TRUE(godot::String(snap2.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp2 = snap2.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<bool>(fp2.get("fixtures_reused", false)));
	GDEX_EXPECT_TRUE(static_cast<double>(fp2.get("fixture_settle_ms", 1.0)) == 0.0);

	ds->call(godot::StringName("shutdown_ds"));
	remove_benchmark_tree_res(target);
}

GDEX_TEST_T(codec_benchmark, poll_first_call_does_not_finish_multi_subbatch_iteration, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));

	const int64_t prior_capacity = static_cast<int64_t>(ds->call(godot::StringName("get_queue_capacity")));
	ctx.add_teardown([ds, prior_capacity]() {
		ds->call(godot::StringName("set_queue_capacity"), prior_capacity);
	});
	ds->call(godot::StringName("set_queue_capacity"), int64_t(128));

	godot::Dictionary options = base_options(64, 1, false);
	options["codecs"] = single_codec("zstd");
	options["include_vram_upload"] = false;
	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	const godot::Dictionary first = static_cast<godot::Dictionary>(
			ds->call(godot::StringName("poll_codec_benchmark"), job_id));
	GDEX_EXPECT_TRUE(godot::String(first.get("status", godot::String())) == godot::String("running"));
	const godot::Dictionary first_leg = find_leg(first, "zstd", "cpu");
	GDEX_EXPECT_FALSE(first_leg.is_empty());
	if (!first_leg.is_empty()) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(first_leg.get("iterations_done", int64_t(-1))), int64_t(0));
		const godot::Array first_times = first_leg.get("times_ms", godot::Array());
		GDEX_EXPECT_EQ(static_cast<int64_t>(first_times.size()), int64_t(0));
	}

	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 10000);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary leg = find_leg(snapshot, "zstd", "cpu");
	GDEX_ASSERT_FALSE(leg.is_empty());
	GDEX_EXPECT_TRUE(godot::String(leg.get("status", godot::String())) == godot::String("done"));
	GDEX_EXPECT_EQ(static_cast<int64_t>(leg.get("iterations_done", int64_t(0))), int64_t(1));
	const godot::Array times = leg.get("times_ms", godot::Array());
	GDEX_EXPECT_EQ(static_cast<int64_t>(times.size()), int64_t(1));
	GDEX_EXPECT_TRUE(static_cast<double>(leg.get("median_ms", 0.0)) > 0.0);
	GDEX_EXPECT_TRUE(static_cast<double>(leg.get("throughput_mibps", 0.0)) > 0.0);

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, start_refused_while_staged_request_pending, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	godot::DSContext *native = godot::DSContext::get_singleton();
	GDEX_ASSERT_TRUE(native != nullptr);
	GDEX_ASSERT_TRUE(ensure_initialized(ds));

	const godot::String target("user://dsgd_bench_staged_test");
	const godot::String staged_file("user://dsgd_bench_staged_test.bin");
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const godot::String staged_abs = ps != nullptr ? ps->globalize_path(staged_file) : staged_file;
	const godot::String target_abs = ps != nullptr ? ps->globalize_path(target) : target;
	remove_benchmark_tree_abs(target_abs);
	godot::DirAccess::remove_absolute(staged_abs);
	ctx.add_teardown([native, target_abs, staged_abs]() {
		native->shutdown_ds();
		remove_benchmark_tree_abs(target_abs);
		godot::DirAccess::remove_absolute(staged_abs);
	});

	{
		godot::Ref<godot::FileAccess> file = godot::FileAccess::open(staged_file, godot::FileAccess::WRITE);
		GDEX_ASSERT_TRUE(file.is_valid());
		godot::PackedByteArray bytes;
		bytes.resize(4096);
		for (int i = 0; i < bytes.size(); i++) {
			bytes[i] = static_cast<uint8_t>(i & 0xFF);
		}
		file->store_buffer(bytes);
		file->close();
	}
	godot::Ref<godot::DSRequest> req;
	req.instantiate();
	req->set_file_path(staged_abs);
	req->set_offset(0);
	req->set_size(4096);
	req->set_uncompressed_size(4096);
	req->set_compression_format(godot::DSRequest::COMPRESSION_NONE);
	req->set_destination_type(godot::DSRequest::DESTINATION_MEMORY);
	req->set_destination_buffer(godot::PackedByteArray());
	req->set_priority(godot::DSRequest::PRIORITY_NORMAL);
	GDEX_ASSERT_TRUE(native->enqueue_request(req));
	GDEX_EXPECT_EQ(static_cast<int64_t>(native->get_pending_request_count()), int64_t(1));

	godot::Dictionary options = base_options(1, 1, true);
	options["target_dir"] = target;
	options["codecs"] = single_codec("none");
	const int64_t job_id = native->start_codec_benchmark(options);
	if (job_id > 0) {
		native->cancel_codec_benchmark(job_id);
		native->poll_codec_benchmark(job_id);
	}
	GDEX_EXPECT_EQ(job_id, int64_t(0));
}

GDEX_TEST_T(codec_benchmark, poll_executes_at_most_one_iteration_per_call, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));

	godot::Dictionary options = base_options(2, 2);
	options["codecs"] = all_codecs();
	options["include_vram_upload"] = false;

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);

	godot::Dictionary snapshot;
	int polls = 0;
	int64_t previous_total = 0;
	bool at_most_one_per_poll = true;
	for (int i = 0; i < 8000; i++) {
		snapshot = static_cast<godot::Dictionary>(
			ds->call(godot::StringName("poll_codec_benchmark"), job_id));
		polls++;
		int64_t total = 0;
		const godot::Array polled_legs = snapshot.get("legs", godot::Array());
		for (int l = 0; l < polled_legs.size(); l++) {
			const godot::Dictionary polled_leg = polled_legs[l];
			total += static_cast<int64_t>(polled_leg.get("iterations_done", int64_t(0)));
		}
		if (total - previous_total > 1) {
			at_most_one_per_poll = false;
		}
		previous_total = total;
		const godot::String status = godot::String(snapshot.get("status", godot::String("unknown")));
		if (status == "done" || status == "cancelled" || status == "unknown") {
			break;
		}
		godot::OS::get_singleton()->delay_msec(1);
	}
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));
	GDEX_EXPECT_TRUE(at_most_one_per_poll);

	const godot::Array legs = snapshot.get("legs", godot::Array());
	int64_t timed_iterations = 0;
	int64_t runnable_legs = 0;
	for (int i = 0; i < legs.size(); i++) {
		const godot::Dictionary leg = legs[i];
		const godot::String status = godot::String(leg.get("status", godot::String()));
		if (status == godot::String("skipped")) {
			GDEX_EXPECT_EQ(static_cast<int64_t>(leg.get("iterations_done", int64_t(-1))), int64_t(0));
			const godot::Array skipped_times = leg.get("times_ms", godot::Array());
			GDEX_EXPECT_EQ(static_cast<int64_t>(skipped_times.size()), int64_t(0));
			continue;
		}
		runnable_legs++;
		GDEX_EXPECT_TRUE(status == godot::String("done"));
		const int64_t done = static_cast<int64_t>(leg.get("iterations_done", int64_t(0)));
		GDEX_EXPECT_EQ(done, int64_t(2));
		const godot::Array times = leg.get("times_ms", godot::Array());
		GDEX_EXPECT_EQ(static_cast<int64_t>(times.size()), done);
		for (int t = 0; t < times.size(); t++) {
			GDEX_EXPECT_TRUE(static_cast<double>(times[t]) > 0.0);
		}
		timed_iterations += done;
	}
	GDEX_EXPECT_TRUE(runnable_legs > 0);
	GDEX_EXPECT_TRUE(timed_iterations <= static_cast<int64_t>(polls));
	GDEX_EXPECT_EQ(timed_iterations, runnable_legs * 2);

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, disabled_gpu_zstd_skips_gpu_leg, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));
	const bool is_d3d12 = call_bool(ds, "is_d3d12_backend");
	const bool zstd_gpu_enabled = gpu_enabled_for(ds, godot::DSRequest::COMPRESSION_ZSTD);
	if (!is_d3d12 || !zstd_gpu_enabled) {
		ds->call(godot::StringName("shutdown_ds"));
		GDEX_SKIP("Requires a live D3D12 host with an enabled Zstd GPU path to exercise the per-codec skip.");
	}

	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	ctx.add_teardown([ps, gate_key, had_gate, prev_gate]() {
		if (ps != nullptr) {
			if (had_gate) {
				ps->set_setting(gate_key, prev_gate);
			} else {
				ps->clear(gate_key);
			}
		}
	});
	ps->set_setting(gate_key, false);

	godot::Dictionary options = base_options(2, 1);
	options["codecs"] = single_codec("zstd");
	options["include_vram_upload"] = false;

	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job_id > 0);
	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 8000);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));

	const godot::Dictionary gpu_leg = find_leg(snapshot, "zstd", "gpu");
	GDEX_EXPECT_FALSE(gpu_leg.is_empty());
	const godot::String gpu_status = godot::String(gpu_leg.get("status", godot::String()));
	const godot::String gpu_error = godot::String(gpu_leg.get("error", godot::String()));
	GDEX_EXPECT_TRUE(gpu_status == godot::String("skipped"));
	GDEX_EXPECT_TRUE(gpu_error.contains("Zstd"));
	GDEX_EXPECT_TRUE(gpu_error.contains("disabled") || gpu_error.contains("unavailable"));

	const godot::Dictionary cpu_leg = find_leg(snapshot, "zstd", "cpu");
	GDEX_EXPECT_FALSE(cpu_leg.is_empty());
	GDEX_EXPECT_TRUE(godot::String(cpu_leg.get("status", godot::String())) == godot::String("done"));
	GDEX_EXPECT_TRUE(static_cast<double>(cpu_leg.get("median_ms", 0.0)) > 0.0);

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, requires_explicit_target_dir_and_rejects_res_outside_editor, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));

	godot::Dictionary missing;
	missing["payload_mb"] = int64_t(1);
	missing["iterations"] = int64_t(1);
	missing["codecs"] = single_codec("none");
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), missing)), int64_t(0));

	godot::Dictionary empty = base_options(1, 1);
	empty["target_dir"] = "   ";
	empty["codecs"] = single_codec("none");
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), empty)), int64_t(0));

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	godot::DSContext *native = require_native_context(ctx);
	ctx.add_teardown([native]() {
		native->_debug_set_codec_benchmark_editor_host_override_for_testing(-1);
	});
	native->_debug_set_codec_benchmark_editor_host_override_for_testing(0);

	godot::Dictionary options = base_options(1, 1);
	options["target_dir"] = "res://.godot/dsgd";
	options["codecs"] = single_codec("none");
	const int64_t rejected = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_EXPECT_EQ(rejected, int64_t(0));
	if (rejected > 0) {
		ds->call(godot::StringName("cancel_codec_benchmark"), rejected);
	}

	// Explicit writable paths remain usable outside the editor.
	godot::String explicit_dir = "user://dsgd_codec_bench_explicit";
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const godot::String abs_explicit = ps != nullptr ? ps->globalize_path(explicit_dir) : explicit_dir;
	const godot::String abs_fixtures_root = abs_explicit.path_join("bench_fixtures");
	const godot::String abs_fixture_dir = abs_fixtures_root.path_join("v2");
	ctx.add_teardown([abs_fixture_dir, abs_fixtures_root, abs_explicit]() {
		godot::DirAccess::remove_absolute(abs_fixture_dir);
		godot::DirAccess::remove_absolute(abs_fixtures_root);
		godot::DirAccess::remove_absolute(abs_explicit);
	});
	godot::Dictionary explicit_options = base_options(1, 1);
	explicit_options["target_dir"] = explicit_dir;
	explicit_options["codecs"] = single_codec("none");
	const int64_t job_id = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), explicit_options));
	GDEX_ASSERT_TRUE(job_id > 0);
	const godot::Dictionary snapshot = poll_until_terminal(ds, job_id, 8000);
	GDEX_EXPECT_TRUE(godot::String(snapshot.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp = snapshot.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(godot::String(fp.get("target_dir", godot::String())) == explicit_dir);
#else
	(void)ctx;
	GDEX_SKIP("Codec benchmark editor-host seam is compiled out of release builds.");
#endif

	ds->call(godot::StringName("shutdown_ds"));
}

GDEX_TEST_T(codec_benchmark, reuses_persistent_fixtures_and_cleans_on_request, TAG_INTEGRATION) {
	godot::Object *ds = require_singleton(ctx, "DSContext");
	GDEX_ASSERT_TRUE(ensure_initialized(ds));

	const godot::String probe_dir = "res://.godot/dsgd/test_reuse_probe/";
	const godot::String fixture_dir = probe_dir.path_join("bench_fixtures").path_join("v2");
	const godot::String gdeflate_path = fixture_dir.path_join("fixture_gdeflate.dstex");
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	const godot::String abs_fixtures_root = ps != nullptr
			? ps->globalize_path(probe_dir).path_join("bench_fixtures")
			: probe_dir.path_join("bench_fixtures");
	const godot::String abs_fixture_dir = abs_fixtures_root.path_join("v2");
	remove_benchmark_tree_res(probe_dir);
	ctx.add_teardown([probe_dir]() {
		remove_benchmark_tree_res(probe_dir);
	});

	godot::Dictionary options = base_options(2, 1, false);
	options["target_dir"] = probe_dir;
	godot::Array codecs;
	codecs.push_back("none");
	codecs.push_back("gdeflate");
	options["codecs"] = codecs;

	// Run 1: creates persistent fixtures and leaves them in place.
	const int64_t job1 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job1 > 0);
	const godot::Dictionary snap1 = poll_until_terminal(ds, job1, 8000);
	GDEX_EXPECT_TRUE(godot::String(snap1.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp1 = snap1.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(godot::String(fp1.get("target_dir", godot::String())) == godot::String("res://.godot/dsgd/test_reuse_probe"));
	GDEX_EXPECT_FALSE(static_cast<bool>(fp1.get("fixtures_reused", true)));
	GDEX_EXPECT_TRUE(godot::FileAccess::file_exists(gdeflate_path));

	// Run 2: reuses existing fixtures without rewriting or settling.
	const int64_t job2 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job2 > 0);
	const godot::Dictionary snap2 = poll_until_terminal(ds, job2, 8000);
	GDEX_EXPECT_TRUE(godot::String(snap2.get("status", godot::String())) == godot::String("done"));
	const godot::Dictionary fp2 = snap2.get("fingerprint", godot::Dictionary());
	GDEX_EXPECT_TRUE(static_cast<bool>(fp2.get("fixtures_reused", false)));
	GDEX_EXPECT_TRUE(static_cast<double>(fp2.get("fixture_settle_ms", 1.0)) == 0.0);

	// Run 3: include_fallback=true skips Raw SF CPU honestly; clean_fixtures=true deletes all files + dir.
	options["include_fallback"] = true;
	options["clean_fixtures"] = true;
	const int64_t job3 = static_cast<int64_t>(ds->call(godot::StringName("start_codec_benchmark"), options));
	GDEX_ASSERT_TRUE(job3 > 0);
	const godot::Dictionary snap3 = poll_until_terminal(ds, job3, 8000);
	GDEX_EXPECT_TRUE(godot::String(snap3.get("status", godot::String())) == godot::String("done"));
	const godot::Array legs3 = snap3.get("legs", godot::Array());
	bool saw_raw_sf_skipped = false;
	const bool is_d3d12 = call_bool(ds, "is_d3d12_backend");
	for (int i = 0; i < legs3.size(); i++) {
		const godot::Dictionary leg = legs3[i];
		if (godot::String(leg.get("codec", godot::String())) == godot::String("none") &&
				godot::String(leg.get("route", godot::String())) == godot::String("software_fallback")) {
			saw_raw_sf_skipped = godot::String(leg.get("status", godot::String())) == godot::String("skipped");
			const godot::String err = godot::String(leg.get("error", godot::String()));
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
