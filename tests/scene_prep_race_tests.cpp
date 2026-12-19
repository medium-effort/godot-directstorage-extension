// Native red-prefix probe for scene-prep reaper ownership.
//
// The DEBUG/DEV seam in DSPreloader gates two reapers immediately after they
// snapshot finished jobs, before either waits, publishes or deletes. At the
// unfixed HEAD both snapshots contain the same pointers; the duplicate-claim
// counter is the failing assertion. The seam suppresses the second delete so
// the red leg records a clean failure instead of crashing the harness.
// No finding id is written into this file.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "integration/ds_preloader.h"

#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace {

thread_local bool g_reap_gate_armed = false;

struct ReapGate {
	std::mutex mutex;
	std::condition_variable cv;
	int arrivals = 0;
	bool open = false;

	void arrive_and_wait() {
		std::unique_lock<std::mutex> lock(mutex);
		++arrivals;
		cv.notify_all();
		cv.wait_for(lock, std::chrono::seconds(5), [this]() { return open || arrivals >= 2; });
		open = true;
		cv.notify_all();
	}
};

} // namespace

namespace godot {

// Friend of DSPreloader declared in ds_preloader.h. Reads the private statics
// under their own mutex for setup and postconditions, and clears test state.
struct ScenePrepRaceTest {
	static int done_jobs() {
		std::lock_guard<std::mutex> lock(DSPreloader::scene_prep_mutex);
		int count = 0;
		for (size_t i = 0; i < DSPreloader::scene_prep_jobs.size(); ++i) {
			DSPreloader::ScenePrepJob *job = DSPreloader::scene_prep_jobs[i];
			if (job->done.load() && job->task_id != -1) {
				++count;
			}
		}
		return count;
	}

	static int job_count() {
		std::lock_guard<std::mutex> lock(DSPreloader::scene_prep_mutex);
		return static_cast<int>(DSPreloader::scene_prep_jobs.size());
	}

	static std::vector<int64_t> collect_tags() {
		std::vector<int64_t> out;
		Array entries = DSPreloader::take_completed_scene_preps();
		for (int i = 0; i < entries.size(); ++i) {
			Dictionary entry = entries[i];
			out.push_back(static_cast<int64_t>(entry["scene_tag"]));
		}
		return out;
	}

	static void clear_all() {
		DSPreloader::_debug_set_reap_snapshot_hook_for_testing({});
		std::lock_guard<std::mutex> claim_lock(DSPreloader::s_reap_claim_mutex);
		DSPreloader::s_reap_claimed_jobs.clear();
		DSPreloader::s_reap_double_claim_count.store(0);
		DSPreloader::s_reap_wait_count.store(0);
		std::lock_guard<std::mutex> prep_lock(DSPreloader::scene_prep_mutex);
		DSPreloader::completed_scene_preps.clear();
	}
};

} // namespace godot

GDEX_TEST_T(scene_prep_race, single_reaper_claims_each_job_once, TAG_UNIT) {
	(void)ctx;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	constexpr int job_count = 6;
	const int64_t first_tag = 1000;

	ctx.add_teardown([]() { godot::ScenePrepRaceTest::clear_all(); });

	ReapGate gate;
	std::vector<int64_t> first_reaper;
	std::vector<int64_t> second_reaper;
	godot::DSPreloader::_debug_set_reap_snapshot_hook_for_testing([&gate]() {
		if (g_reap_gate_armed) {
			gate.arrive_and_wait();
		}
	});

	godot::PackedStringArray empty_paths;
	for (int i = 0; i < job_count; ++i) {
		godot::DSPreloader::queue_scene_prep(first_tag + i, empty_paths, 16, false, 0, false);
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (godot::ScenePrepRaceTest::done_jobs() < job_count &&
			std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	GDEX_EXPECT_EQ(godot::ScenePrepRaceTest::done_jobs(), job_count);

	auto reap = [&gate](std::vector<int64_t> &r_out) {
		g_reap_gate_armed = true;
		r_out = godot::ScenePrepRaceTest::collect_tags();
	};
	std::thread first(reap, std::ref(first_reaper));
	std::thread second(reap, std::ref(second_reaper));
	first.join();
	second.join();

	// The failing assertion at the unfixed HEAD: both reapers selected the
	// same six job pointers, so the duplicate-claim counter is six.
	GDEX_EXPECT_EQ(godot::DSPreloader::_debug_get_reap_double_claim_count_for_testing(), 0);

	std::vector<int64_t> all = first_reaper;
	all.insert(all.end(), second_reaper.begin(), second_reaper.end());
	std::sort(all.begin(), all.end());
	GDEX_EXPECT_EQ(static_cast<int64_t>(all.size()), static_cast<int64_t>(job_count));
	for (int i = 0; i < job_count && i < static_cast<int>(all.size()); ++i) {
		GDEX_EXPECT_EQ(all[static_cast<size_t>(i)], first_tag + i);
	}
	GDEX_EXPECT_EQ(godot::ScenePrepRaceTest::job_count(), 0);
	GDEX_EXPECT_EQ(godot::DSPreloader::_debug_get_reap_wait_count_for_testing(), job_count);
#else
	GDEX_SKIP("DEBUG/DEV reaper ownership seam is not compiled in this build.");
#endif
}

GDEX_TEST_T(scene_prep_race, scene_prep_warns_once_when_over_cache_cap, TAG_UNIT) {
	(void)ctx;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Force the cap so the guard is testable even when another suite has
	// deleted the DSTextureCache singleton.
	godot::DSPreloader::_debug_set_scene_prep_cache_cap_override_for_testing(2);
	godot::DSPreloader::_debug_reset_scene_prep_cap_warning_count_for_testing();
	ctx.add_teardown([]() {
		godot::DSPreloader::_debug_clear_scene_prep_cache_cap_override_for_testing();
		godot::DSPreloader::_debug_reset_scene_prep_cap_warning_count_for_testing();
	});

	// One path over the configured cap must warn exactly once. Use synthetic
	// paths so the guard is exercised without device I/O; the prep task skips
	// them as unresolvable after the warning.
	godot::PackedStringArray over_cap;
	for (int i = 0; i < 3; ++i) {
		over_cap.push_back(godot::String("res://__dgwk_missing_") +
				godot::String::num_int64(i) + godot::String(".png"));
	}
	godot::DSPreloader::queue_scene_prep(9001, over_cap, 16, false, 0, false);

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	bool completed = false;
	while (std::chrono::steady_clock::now() < deadline) {
		godot::Array entries = godot::DSPreloader::take_completed_scene_preps();
		for (int i = 0; i < entries.size(); ++i) {
			godot::Dictionary entry = entries[i];
			if (static_cast<int64_t>(entry["scene_tag"]) == 9001) {
				completed = true;
			}
		}
		if (completed) {
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	GDEX_EXPECT_TRUE(completed);
	GDEX_EXPECT_EQ(godot::DSPreloader::_debug_get_scene_prep_cap_warning_count_for_testing(), 1);

	// A job under the cap must not add another warning.
	godot::PackedStringArray under_cap;
	under_cap.push_back("res://__dgwk_missing_under_cap.png");
	godot::DSPreloader::queue_scene_prep(9002, under_cap, 16, false, 0, false);

	const auto under_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	bool under_completed = false;
	while (std::chrono::steady_clock::now() < under_deadline) {
		godot::Array entries = godot::DSPreloader::take_completed_scene_preps();
		for (int i = 0; i < entries.size(); ++i) {
			godot::Dictionary entry = entries[i];
			if (static_cast<int64_t>(entry["scene_tag"]) == 9002) {
				under_completed = true;
			}
		}
		if (under_completed) {
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	GDEX_EXPECT_TRUE(under_completed);
	GDEX_EXPECT_EQ(godot::DSPreloader::_debug_get_scene_prep_cap_warning_count_for_testing(), 1);
#else
	GDEX_SKIP("DEBUG/DEV scene-prep cap warning seam is not compiled in this build.");
#endif
}

GDEX_TEST_T(scene_prep_race, task_id_is_published_before_a_reaper_can_claim, TAG_UNIT) {
	(void)ctx;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	ctx.add_teardown([]() {
		godot::DSPreloader::_debug_set_scene_prep_publish_hook_for_testing({});
		godot::ScenePrepRaceTest::clear_all();
	});

	// Control leg: with no hook installed, a same-shape job reaps with exactly
	// one wait and no duplicate claim. This passes at every revision.
	godot::ScenePrepRaceTest::clear_all();
	godot::PackedStringArray empty_paths;
	const int64_t control_tag = 7001;
	godot::DSPreloader::queue_scene_prep(control_tag, empty_paths, 16, false, 0, false);

	std::vector<int64_t> control_tags;
	bool control_done = false;
	const auto control_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < control_deadline) {
		control_tags = godot::ScenePrepRaceTest::collect_tags();
		if (std::find(control_tags.begin(), control_tags.end(), control_tag) != control_tags.end()) {
			control_done = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	GDEX_EXPECT_TRUE(control_done);
	GDEX_EXPECT_EQ(godot::DSPreloader::_debug_get_reap_wait_count_for_testing(), 1);
	GDEX_EXPECT_EQ(godot::DSPreloader::_debug_get_reap_double_claim_count_for_testing(), 0);

	// Publication leg: the hook observes the job at the instant it becomes
	// visible to reapers. At the unfixed tree the caller stores task_id only
	// after this point, so a reaper can see a done job with the -1 sentinel.
	// The callback only reads fields; it runs under scene_prep_mutex.
	std::atomic<bool> saw_published_id{ false };
	std::atomic<int> hook_hits{ 0 };
	godot::DSPreloader::_debug_set_scene_prep_publish_hook_for_testing(
			[&saw_published_id, &hook_hits](bool published) {
				saw_published_id.store(published);
				hook_hits.fetch_add(1);
			});
	godot::DSPreloader::queue_scene_prep(7002, empty_paths, 16, false, 0, false);
	godot::DSPreloader::_debug_set_scene_prep_publish_hook_for_testing({});

	// Failing assertion at the unfixed tree: task_id is still -1 at publication.
	GDEX_EXPECT_EQ(hook_hits.load(), 1);
	GDEX_EXPECT_TRUE(saw_published_id.load());

	// The forced observation must not orphan the job: it still reaps with a wait.
	const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (godot::ScenePrepRaceTest::job_count() > 0 &&
			std::chrono::steady_clock::now() < drain_deadline) {
		godot::DSPreloader::take_completed_scene_preps();
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	GDEX_EXPECT_EQ(godot::ScenePrepRaceTest::job_count(), 0);
	GDEX_EXPECT_EQ(godot::DSPreloader::_debug_get_reap_wait_count_for_testing(), 2);
#else
	GDEX_SKIP("DEBUG/DEV scene-prep publication seam is not compiled in this build.");
#endif
}
