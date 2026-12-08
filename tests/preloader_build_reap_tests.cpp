// Closure for the offloaded-build reap path: every WorkerThreadPool task id
// posted by DSPreloader must reach wait_for_task_completion exactly once before
// its BuildJob is deleted. Debug-only seams expose the reaped ids; this suite
// adds no GDScript binding and needs no backend or archive.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "core/ds_cpu_budget.h"
#include "core/ds_request.h"
#include "formats/dstex_format.h"
#include "integration/ds_preloader.h"
#include "integration/ds_texture_cache.h"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/worker_thread_pool.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

namespace godot {

struct PreloaderBuildReapTest {
	static int64_t inject_terminal_cpu_entry(uint64_t p_tag, const DSPreloader::Payload &p_meta,
			const PackedByteArray &p_payload) {
		Ref<DSRequest> req;
		req.instantiate();
		req->set_status(DSRequest::STATUS_COMPLETED);
		req->get_destination_buffer_ref() = p_payload;
		DSPreloader::Tracked tracked;
		tracked.tag = p_tag;
		tracked.meta = p_meta;
		tracked.is_gpu = false;
		tracked.requests.push_back(req);
		return publish(tracked);
	}

	static int get_in_flight_builds() {
		std::lock_guard<std::mutex> lock(DSPreloader::state().mutex);
		return DSPreloader::state().in_flight_builds;
	}

private:
	static int64_t publish(DSPreloader::Tracked &p_tracked) {
		std::lock_guard<std::mutex> lock(DSPreloader::state().mutex);
		DSPreloader::State &s = DSPreloader::state();
		int64_t id = s.next_id++;
		if (s.next_id == 0) {
			s.next_id = 1;
		}
		s.pending[id] = p_tracked;
		return id;
	}
};

} // namespace godot

namespace {

constexpr int64_t kEntryBytes = 4096LL * 1536LL * 4LL; // 24 MiB

godot::DSTextureCache *make_reap_cache(::gdextest::TestContext &ctx) {
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	cache->set_enabled(true);
	cache->clear();
	ctx.add_teardown([cache]() {
		cache->clear();
		memdelete(cache);
	});
	return cache;
}

// Registered after the cache teardown so it runs first (LIFO), while the
// singleton is still alive.
void add_reap_teardown(::gdextest::TestContext &ctx) {
	ctx.add_teardown([]() {
		godot::DSPreloader::shutdown();
		godot::DSPreloader::_debug_clear_reaped_build_task_ids_for_testing();
	});
}

godot::DSPreloader::Payload make_reap_payload(const godot::String &p_path) {
	godot::DSPreloader::Payload meta;
	meta.engine_path = p_path;
	meta.payload_key = p_path;
	meta.width = 4096;
	meta.height = 1536;
	meta.mip_count = 1;
	meta.pixel_format = godot::DSTex::godot_format_to_rd_format(godot::Image::FORMAT_RGBA8);
	meta.is_v2 = true;
	meta.original_size = static_cast<uint64_t>(kEntryBytes);
	meta.mip_uncompressed_sizes.push_back(static_cast<int32_t>(kEntryBytes));
	return meta;
}

void noop_native_task(void *) {}

void warm_worker_pool() {
	godot::WorkerThreadPool *pool = godot::WorkerThreadPool::get_singleton();
	if (pool == nullptr) {
		return;
	}
	const int64_t warm = pool->add_native_task(&noop_native_task, nullptr, false, "reap warmup");
	if (warm != static_cast<int64_t>(godot::WorkerThreadPool::INVALID_TASK_ID)) {
		pool->wait_for_task_completion(warm);
	}
}

bool drain_reap(godot::DSTextureCache *p_cache, uint64_t p_tag, int p_timeout_ms) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(p_timeout_ms);
	while (p_cache->get_unbuilt_prewarm_count(p_tag) > 0 && std::chrono::steady_clock::now() < deadline) {
		p_cache->poll_completed(p_tag, 32, 8000, false);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return p_cache->get_unbuilt_prewarm_count(p_tag) == 0;
}

} // namespace

// Control leg: validate the oracle before it is used to judge the defect.
GDEX_TEST_T(preloader_build_reap, wait_oracle_distinguishes_retired_from_outstanding, TAG_UNIT) {
	godot::WorkerThreadPool *pool = godot::WorkerThreadPool::get_singleton();
	GDEX_ASSERT_NOT_NULL(pool);
	const int64_t t1 = pool->add_native_task(&noop_native_task, nullptr, false, "reap oracle t1");
	const int64_t t2 = pool->add_native_task(&noop_native_task, nullptr, false, "reap oracle t2");
	GDEX_ASSERT_NE(t1, static_cast<int64_t>(godot::WorkerThreadPool::INVALID_TASK_ID));
	GDEX_ASSERT_NE(t2, static_cast<int64_t>(godot::WorkerThreadPool::INVALID_TASK_ID));

	GDEX_EXPECT_EQ(static_cast<int64_t>(pool->wait_for_task_completion(t1)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(pool->wait_for_task_completion(t1)), static_cast<int64_t>(godot::ERR_INVALID_PARAMETER));
	GDEX_EXPECT_EQ(static_cast<int64_t>(pool->wait_for_task_completion(t2)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(static_cast<int64_t>(pool->wait_for_task_completion(t2)), static_cast<int64_t>(godot::ERR_INVALID_PARAMETER));
}

// Closure leg. At HEAD the reap loop deletes each BuildJob without waiting its
// engine task, so the second wait below returns OK instead of ERR_INVALID_PARAMETER.
GDEX_TEST_T(preloader_build_reap, reaped_build_tasks_are_waited, TAG_UNIT) {
	godot::DSTextureCache *cache = make_reap_cache(ctx);
	add_reap_teardown(ctx);
	godot::DSPreloader::_debug_clear_reaped_build_task_ids_for_testing();
	godot::WorkerThreadPool *pool = godot::WorkerThreadPool::get_singleton();
	GDEX_ASSERT_NOT_NULL(pool);

	const uint64_t tag = 0x7FFF0B01ULL;
	const int budget = std::max(2, godot::ds_get_max_cpu_threads());
	const int entries = budget;
	godot::PackedByteArray data;
	data.resize(kEntryBytes);
	for (int i = 0; i < entries; ++i) {
		const godot::String path = godot::String("user://gdextest_reap_") + godot::String::num_int64(i) + ".png";
		godot::PreloaderBuildReapTest::inject_terminal_cpu_entry(tag, make_reap_payload(path), data);
	}
	GDEX_ASSERT_EQ(cache->get_unbuilt_prewarm_count(tag), entries);
	warm_worker_pool();

	cache->poll_completed(tag, entries + 2, 8000, false);
	GDEX_EXPECT_GE(godot::DSPreloader::_get_last_poll_offloads_for_testing(), 1);
	GDEX_EXPECT_TRUE(drain_reap(cache, tag, 5000));
	cache->poll_completed(tag, 0, 0, false);

	const godot::PackedInt64Array ids = godot::DSPreloader::_debug_take_reaped_build_task_ids_for_testing();
	GDEX_EXPECT_GE(ids.size(), static_cast<int64_t>(1));
	for (int i = 0; i < ids.size(); ++i) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(pool->wait_for_task_completion(ids[i])), static_cast<int64_t>(godot::ERR_INVALID_PARAMETER));
	}
	GDEX_EXPECT_EQ(godot::PreloaderBuildReapTest::get_in_flight_builds(), 0);
}

// Guard leg: the active shutdown drain already waits ids still in build_jobs.
// This passes before the fix and must keep passing after it.
GDEX_TEST_T(preloader_build_reap, shutdown_sweep_leaves_no_outstanding_build_task, TAG_UNIT) {
	godot::DSTextureCache *cache = make_reap_cache(ctx);
	add_reap_teardown(ctx);
	godot::DSPreloader::_debug_clear_reaped_build_task_ids_for_testing();
	godot::WorkerThreadPool *pool = godot::WorkerThreadPool::get_singleton();
	GDEX_ASSERT_NOT_NULL(pool);

	const uint64_t tag = 0x7FFF0B02ULL;
	const int budget = std::max(2, godot::ds_get_max_cpu_threads());
	godot::PackedByteArray data;
	data.resize(kEntryBytes);
	for (int i = 0; i < budget; ++i) {
		const godot::String path = godot::String("user://gdextest_shutdown_reap_") + godot::String::num_int64(i) + ".png";
		godot::PreloaderBuildReapTest::inject_terminal_cpu_entry(tag, make_reap_payload(path), data);
	}
	GDEX_ASSERT_EQ(cache->get_unbuilt_prewarm_count(tag), budget);
	warm_worker_pool();

	cache->poll_completed(tag, budget + 2, 8000, false);
	GDEX_EXPECT_GE(godot::DSPreloader::_get_last_poll_offloads_for_testing(), 1);
	godot::DSPreloader::shutdown();

	const godot::PackedInt64Array ids = godot::DSPreloader::_debug_take_reaped_build_task_ids_for_testing();
	GDEX_EXPECT_GE(ids.size(), static_cast<int64_t>(1));
	for (int i = 0; i < ids.size(); ++i) {
		GDEX_EXPECT_EQ(static_cast<int64_t>(pool->wait_for_task_completion(ids[i])), static_cast<int64_t>(godot::ERR_INVALID_PARAMETER));
	}
}
