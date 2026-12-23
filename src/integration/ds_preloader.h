// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_PRELOADER_H
#define DS_PRELOADER_H

// Async prewarm core.
//
// Fills the gap between DSContext's tag/stream-queue plumbing
// (stream_queue + prewarm_async/progress/cancel in ds_context.h/.cpp) and the
// texture cache: engine-path remap resolution, ResourceCache dedup, stream
// enqueue, and render-thread-gated completion -> texture -> store.
//
// Design constraints (do not relax):
// - Public API accepts ENGINE paths only (.png/.jpg/.webp). The
//   .import -> .godot/imported/*.dstex remap and the textures.dspkg
//   lookup are resolved INTERNALLY. There is intentionally no public
//   load-a-.dstex entry point.
// - Completed payloads keep their v2 D3D12 footprint metadata
//   (mip_offsets/sizes/uncompressed/row_pitch) from enqueue through to the
//   build step ("v2 footprint passthrough"); the build unpads rows via
//   DSTex::unpad_footprint_mip exactly like the sync loader CPU path.
// - Texture OBJECT construction is ImageTexture-only on the memory path
//   (worker-safe by construction, no RenderingDevice thread affinity):
//   build_texture() produces ImageTexture::create_from_image() on every
//   thread. The GPU path (prewarm_gpu_async, D3D12 only) allocates
//   destination textures on the render thread and wraps them as Texture2DRD
//   on completion; GPU entries are never built on worker threads.
//   as_image_texture sources take the ImageTexture path on both paths.
// - Each enqueued DSRequest Ref is held in the pending table until its status
//   is finished (COMPLETED/FAILED, including cancelled) and poll_completed()
//   has consumed it, so completion threads can never touch a freed request.
// - Tag accounting relies on DSContext: prewarm_async() issues a tag with an
//   EMPTY path list (total 0), then every stream enqueue bumps that tag's
//   total by exactly one, so total always equals tracked request count.
//   Requests are EXPECTED to be counted finished exactly once by the context
//   (flush_stream_async reject path / finalize_completed_reports_locked /
//   cancel_prewarm). This class never touches tag counters directly.
// - GDScript reachability: this class is deliberately NOT a registered
//   Godot class. The GDScript-visible entry points live on the
//   DSTextureCache singleton (prewarm_async / prewarm_gpu_async /
//   pump_gpu_prewarm / poll_completed) and delegate here; tag
//   progress/cancel stay on DSContext's existing bindings.

#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/templates/hash_map.hpp>
#include <godot_cpp/templates/vector.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include "../core/ds_request.h"
#include "../formats/dspkg_format.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace godot {

class Texture;
class Texture2D;
class RenderingDevice;
class DSContext;
class DSTextureCache;

class DSPreloader {
public:
	// Resolved prewarm payload for ONE engine texture path. Keeps every field
	// the completion build needs so v2 footprint metadata survives the
	// enqueue -> backend -> completion round-trip (passthrough).
	struct Payload {
		String engine_path; // public cache key A (what scenes load)
		String payload_key; // cache key B (.dstex res path or dspkg entry path)
		bool in_dspkg = false;
		String file_path; // physical file handed to DSRequest (dspkg or dstex)
		uint32_t width = 0;
		uint32_t height = 0;
		// NPOT display size (Phase 3 item 2). 0 = same as storage; the build
		// step applies RenderingServer::texture_set_size_override when set.
		uint32_t logical_width = 0;
		uint32_t logical_height = 0;
		uint32_t pixel_format = 0;
		bool is_srgb = false;
		uint32_t mip_count = 0;
		// 1 for standard 2D or a one-slice 2D_ARRAY; `layered` is the explicit
		// signal from the capability/texture_type. Mip tables are indexed by
		// layer * mip_count + mip and have that many entries.
		uint32_t array_layers = 1;
		bool layered = false;
		bool is_v2 = false;
		bool as_image_texture = false;
		// Payload codec as declared by the container (DSCompressionFormat).
		// Defaults to GDeflate, which is what every v1/v2 file carries.
		uint8_t compression_format = static_cast<uint8_t>(DSCompressionFormat::GDEFLATE);
		uint64_t data_offset = 0; // v1 single-request start
		uint64_t compressed_size = 0; // v1 single-request span
		uint64_t original_size = 0; // v1 single-request output
		PackedInt64Array mip_offsets; // v2 per-mip archive/file offsets
		PackedInt32Array mip_sizes; // v2 per-mip compressed sizes
		PackedInt32Array mip_uncompressed_sizes; // v2 per-mip footprint sizes
		PackedInt32Array mip_row_pitches; // v2 per-mip 256B pitches
		// Chunked v3 payloads: per-mip chunk counts plus the flat chunk table.
		// CPU prewarm expands one request per chunk; chunk tables are re-read
		// from the validated header parser, not cached in PayloadHeader.
		bool chunked = false;
		PackedInt32Array mip_chunk_counts;
		PackedInt64Array chunk_offsets;
		PackedInt32Array chunk_compressed_sizes;
		PackedInt32Array chunk_uncompressed_sizes;
		// Set when every GDeflate stream header this payload will enqueue was
		// already validated off-thread in collect_prewarm_payloads(). Requests
		// expanded from this payload get a C++-only validation record so the
		// Win32 backend can skip its own synchronous per-mip file probe.
		bool gdeflate_prevalidated = false;
		// Set when every Zstd frame this payload will enqueue was validated
		// off-thread by the bounded header/block walk. Win32Backend skips its
		// own synchronous frame walk when the request identity matches.
		bool zstd_prevalidated = false;
		// Set when resolved from a DSPkg archive whose header carries
		// DSPKG_FLAG_GDEFLATE_VALIDATED (pack-time stream header validation).
		bool archive_gdeflate_validated = false;
		// Set when resolved from a v5 DSPkg archive whose header carries
		// DSPKG_FLAG_ZSTD_VALIDATED (pack-time Zstd frame validation). Collect
		// stamps requests from it without a disk-side prevalidation walk.
		bool archive_zstd_validated = false;
	};

	// Header cache entry for one .dstex file. Plain struct — no Dictionary,
	// Packed* containers — so cache hits serve with zero Variant/Godot-
	// container allocation. Fixed 16-slot mip tables
	// (DSTEX_MAX_MIP_COUNT); only [0, mip_count) are valid. Freshness key:
	// dstex res path + mtime + file_len + generation. Entries with
	// open_failed=true are failure entries (open failed or validation
	// rejected the file): repeat prewarms serve the failure with one stat
	// and zero opens. Missing-file failure entries store mtime 0, so a file
	// created after the miss carries a new mtime and re-opens — only
	// shutdown()/rescan_archive() (generation bump + clear) drops
	// same-mtime failure entries, mirroring the archive-miss contract.
	struct PayloadHeader {
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t logical_width = 0;
		uint32_t logical_height = 0;
		uint32_t pixel_format = 0;
		uint32_t mip_count = 0;
		uint32_t flags = 0;
		uint16_t version = 0;
		uint8_t compression_format = static_cast<uint8_t>(DSCompressionFormat::GDEFLATE);
		uint64_t original_size = 0;
		uint64_t compressed_size = 0;
		uint64_t mtime = 0; // FileAccess::get_modified_time at fill (0 = unstatable)
		uint64_t file_len = 0; // FileAccess::get_length at fill (0 = unknown/missing)
		uint64_t generation = 0; // header_cache_generation at publish
		bool open_failed = false; // true = failure entry, served without opening
		uint64_t capabilities = 0; // v3 capability word (0 for v1/v2)
		bool chunked = false; // capabilities carried DSTEX_CAP_CHUNKED
		int64_t mip_offsets[16] = {};
		int32_t mip_sizes[16] = {};
		int32_t mip_uncompressed_sizes[16] = {};
		int32_t mip_row_pitches[16] = {};
	};



	// Resolve + dedup + enqueue. Returns the DSContext stream tag, or 0 when
	// DSContext is unavailable. Never blocks: requests sit in stream_queue
	// until the batch manager drains them via flush_stream_async().
	// Paths are treated in priority order: when the resolved batch exceeds the
	// texture cache budget, only the admitted prefix is enqueued and the rest
	// are deferred to normal on-demand load (one summary warning per batch).
	static uint64_t prewarm_async(const PackedStringArray &p_paths);

	// Stage 1 scene-prewarm prep. The resolve + enqueue work runs in a native
	// WorkerThreadPool task owned here; DSStreamDriver reaps finished tasks
	// inside tick_stream() before the GPU pump so newly queued textures can be
	// pumped on the next frame. Stage 2 scene loading stays in GDScript.
	static int64_t queue_scene_prep(int64_t p_scene_tag, const PackedStringArray &p_paths,
			int p_chunk_size, bool p_prefer_gpu, int64_t p_max_chunk_bytes, bool p_paced_cpu,
			const String &p_scene_path = String());
	static PackedStringArray collect_scene_textures_native(const String &p_scene_path);
	static void clear_scene_deps_cache();

	// Resolved sequence plus the boot/stream split for a scene. Returns
	// {paths, boot_count, source}; empty when no scene path resolves.
	// Paths are filtered exactly like collect_scene_textures_native().
	static Dictionary get_scene_prewarm_boot_info(const String &p_scene_path);

	// Tier the last scene-dependency resolution actually used: "sequence",
	// "index", or "crawl". Empty before the first resolution in this process.
	// Published through DSTextureCache so a release A/B leg can report the tier
	// it ran without relying on stdout, which a release template discards.
	static String get_last_prewarm_source();

	// Opt-in first-frame load capture. The loader records texture paths while
	// the capture is active; the result is a derived prewarm boot manifest input.
	static void begin_prewarm_capture(int p_frames);
	static void advance_prewarm_capture_frame();
	static void record_prewarm_capture_path(const String &p_path);
	static bool is_prewarm_capture_active();
	static Dictionary take_prewarm_capture_result();
	static void reap_scene_prep_tasks();
	static Array take_completed_scene_preps();
	static void cancel_scene_prep(int64_t p_scene_tag);

	// Paced CPU/RAM prewarm: resolves payloads and queues them in state().cpu_queue
	// instead of dumping all requests into DSContext at once. DSRuntime pumps
	// items via pump_cpu_prewarm() using an adaptive AIMD window when
	// background_pacing is active. Paths are treated in priority order at queue
	// time: payloads beyond the current cache budget are deferred to on-demand
	// load with one summary warning (store_texture() remains authoritative if
	// the cache changes before the queued items are pumped).
	static uint64_t prewarm_cpu_paced_async(const PackedStringArray &p_paths);
	static void pump_cpu_prewarm(int p_max_items, int64_t p_max_bytes);
	static int get_queued_cpu_prewarm_count(uint64_t p_tag = 0);
	static int get_in_flight_cpu_prewarm_count(uint64_t p_tag = 0);
	static int64_t get_in_flight_cpu_prewarm_bytes(uint64_t p_tag = 0);

	// GPU prewarm: same resolve/dedup/tag contract as prewarm_async, but
	// GPU-eligible payloads (is_gpu_prewarm_eligible, D3D12 + GPU
	// decompression active) are allocated as RenderingDevice textures on
	// the render thread (one call_on_render_thread per chunk of
	// p_chunk_size) and filled by DirectStorage DMA straight into VRAM.
	// Ineligible payloads take the memory path under the SAME tag. When the
	// GPU path is unavailable (or on integrated/UMA GPUs when
	// auto_tune_for_integrated_gpu is enabled), everything automatically
	// degrades to the memory path, eliminating loading-screen hitches and
	// making the call safe anywhere prewarm_async is (including headless CI).
	// Completion wraps Texture2DRD on the main/render thread only; worker
	// poll_completed() calls skip GPU entries and leave them pending.
	// Textures are sliced into render-thread callbacks bounded by
	// p_chunk_size items, the request cap, and p_max_chunk_bytes (when > 0,
	// otherwise kGpuPrewarmBytesPerCallback = 16 MiB). Whole textures are
	// never split. Paths are treated in priority order: when the resolved batch
	// exceeds the texture cache budget, only the admitted prefix is queued and
	// the rest are deferred to normal on-demand load (one summary warning per
	// batch). Returns the DSContext stream tag, or 0 when DSContext is unavailable.
	static uint64_t prewarm_gpu_async(const PackedStringArray &p_paths, int p_chunk_size = 16, bool p_prefer_gpu = true, int64_t p_max_chunk_bytes = 0);

	// True for payloads the GPU path accepts: v2 footprint metadata,
	// worker-safe exclusion (as_image_texture == false), and a format the GPU
	// path uploads - an sRGB-pairable color format, a linear-only block format
	// that carries 3D material data (BC4/BC5), or BC6H (HDR lightmap atlases and
	// DDS-authored 2D textures). Other uncompressed and float data formats
	// (R8/RG8/RGB8, the R16 family, floats) and single-slice 2D_ARRAY stay on
	// the memory path. Chunked payloads are eligible: they upload through
	// per-chunk row-range requests in GDeflate, NONE raw row slices, or Zstd
	// when the live backend reports a GPU-capable Zstd tier (GPU fallback or
	// GPU optimized). Non-multiple-of-4 payloads are eligible; the GPU wrap
	// reports their padded storage size (GODOT_QUIRKS.md Q79), so
	// as_image_texture is the documented way to get authoring dimensions.
	static bool is_gpu_prewarm_eligible(const Payload &p_payload);

	// True when a GPU prewarm can actually run: initialized D3D12 backend
	// with GPU decompression enabled and a live RenderingDevice.
	static bool is_gpu_prewarm_available();

	// Diagnostic: number of prewarm payloads skipped because the active backend
	// cannot service their codec in prewarm (Zstd on a Win32 backend without a
	// GPU-capable Zstd tier). They still load on demand through the loader.
	static int64_t get_skipped_unsupported_codec_count();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	static void _debug_reset_skipped_unsupported_codec_count_for_testing();
#endif

	// Main-thread pump: posts at most one pending GPU chunk to the render
	// thread per call; no-op while idle, in flight, or GPU-unavailable.
	// Called once per frame by the batch manager; also kicked once from
	// prewarm_gpu_async so the first chunk starts without a manager tick.
	static void pump_gpu_prewarm();

	// Build textures for terminal requests and store them.
	// p_tag == 0 consumes pending entries for ALL tags, otherwise only the
	// given tag. Returns the number of textures stored into DSTextureCache
	// (engine ResourceCache residency happens on the first ResourceLoader
	// consumption; prewarm stores stay out of it until then, #0424).
	// Intended to be called from the main thread each frame while a prewarm
	// is in flight (the batch manager calls it from its per-frame hook).
	// When p_max_items > 0, at most p_max_items textures are processed in this call.
	// When p_max_usec > 0, processing yields as soon as elapsed microseconds exceed the budget.
	// Defaults to a 4000 us slice so a caller that passes nothing cannot build a
	// 64 MiB texture inline (~20-27 ms measured).
	// p_max_usec == 0 removes the *time* bound only: the pass still builds at most one
	// 64 MiB pre-estimated slice of CPU entries and hands the rest to WorkerThreadPool.
	// p_essential_path names the single texture the caller is about to consume; only that
	// entry may exceed the slice cap, because deferring it would return a miss and pay for
	// a duplicate synchronous load. C++-only (this class has no bindings).
	static int poll_completed(uint64_t p_tag = 0, int p_max_items = 0, uint32_t p_max_usec = 4000,
			const String &p_essential_path = String(), bool p_gpu_only = false);

	// Diagnostic: number of tracked textures with at least one
	// unfinished request. p_tag == 0 counts all tags.
	static int get_pending_prewarm_count(uint64_t p_tag = 0);

	// Diagnostic: number of tracked textures still residing in the preloader's
	// pending state awaiting poll_completed(). p_tag == 0 counts all tags.
	static int get_unbuilt_prewarm_count(uint64_t p_tag = 0);
	static int get_unbuilt_cpu_prewarm_count(uint64_t p_tag = 0);
	static int get_unbuilt_gpu_prewarm_count(uint64_t p_tag = 0);
	// Diagnostic + pacing input: distinct GPU chunks still in flight, counting
	// one per gpu_chunk_id across the pending map. A chunk counts while its
	// requests are non-terminal or while it is in the render-thread alloc gap;
	// terminal requests stop counting as soon as hardware finishes, even if the
	// wrapper is awaiting poll_completed(). Backlog in gpu_chunks and gpu_failed
	// entries are excluded. p_tag == 0 counts all tags.
	static int get_in_flight_gpu_chunk_count(uint64_t p_tag = 0);
	static bool has_gpu_requests_in_flight(uint64_t p_tag = 0);
	static void set_background_pacing(bool p_enabled);
	static bool is_background_pacing();

	// Release all held Refs + the archive handle. Called from
	// ~DSTextureCache (module teardown) so no Ref outlives Godot.
	static void shutdown();

	// Invalidate the cached archive-path resolution (positive or negative)
	// and bump the archive generation. Called internally by shutdown() and
	// must also be called by whatever code successfully (re)creates or
	// re-imports textures.dspkg, otherwise a cached miss keeps serving
	// false-fast until the next shutdown. C++-internal only: this class is
	// deliberately not a registered Godot class, so neither knob reaches
	// GDScript.
	static void rescan_archive();
	static uint64_t get_archive_generation();

	// True for engine authoring extensions this preloader accepts.
	static bool is_engine_source_path(const String &p_path);

	// Check if a texture path (engine path or payload key) is currently in-flight in the prewarm stream.
	static bool is_texture_pending(const String &p_path);

	// True when this texture path (engine path or payload key) was submitted to a
	// prewarm batch during the current session. Used to count duplicate disk reads
	// when the loader later falls through its cache/pending fast path.
	static bool was_texture_prewarmed(const String &p_path);

	// Await completion of a pending texture in-flight in the prewarm stream (e.g. from ResourceLoader worker threads).
	// On render thread, pumps completions immediately to avoid deadlocks. On worker threads, waits on condition variable.
	static Ref<Texture> await_pending_texture(const String &p_path, uint32_t p_timeout_ms = 3000);

	// Check if a request has reached a terminal state (completed or retired from failure/cancellation).
	// Bounded fallback timeout (default 5.0s) protects against GPU hangs / TDR.
	static bool is_terminal(const Ref<DSRequest> &p_request, uint64_t p_timeout_usec = 5000000ULL);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only: hands the native suite the tracked GPU prewarm's destination RID
	// and its parent request, so the in-flight window can be asserted directly.
	// Never bound in _bind_methods(): the GDScript surface is unchanged.
	static RID _get_gpu_prewarm_rid_for_testing(uint64_t p_tag);
	static Ref<DSRequest> _get_gpu_prewarm_request_for_testing(uint64_t p_tag);
	// Test-only: the GPU upload fan-out the tag accounting depends on (#0247).
	// A chunked payload must report one unit per staged request, because the
	// context counts a request when it finalizes.
	static int64_t _count_gpu_requests_for_testing(const Payload &p_payload);
	// Test-only: runs the render-thread chunk planner over synthetic per-item
	// request counts and payload byte estimates, returning one entry per planned
	// callback chunk with "items", "requests" and "bytes". Pins the slicing
	// contract without a device or a queue: whole textures are never split, a
	// chunk closes before it would exceed either cap, and one oversized texture
	// rides alone instead of wedging the queue behind it.
	// Never bound in _bind_methods(): the GDScript surface is unchanged.
	static Array _debug_plan_gpu_chunk_slices_for_testing(const PackedInt32Array &p_item_requests,
			const PackedInt64Array &p_item_bytes, int p_item_cap, int p_request_cap, int64_t p_byte_cap);
	// Test-only dispatch split for one poll_completed() call: CPU entries built
	// on the calling thread vs posted to WorkerThreadPool. Never bound.
	static void _reset_poll_dispatch_counters_for_testing();
	static int _get_last_poll_inline_builds_for_testing();
	static int _get_last_poll_offloads_for_testing();
	// Test-only: task ids removed from build_jobs by the reap loop or the
	// shutdown sweep, so a suite can check each id was waited. Never bound.
	static PackedInt64Array _debug_take_reaped_build_task_ids_for_testing();
	static void _debug_clear_reaped_build_task_ids_for_testing();
	static void _debug_record_reaped_build_task_for_testing(int64_t p_task_id);
	// Test-only reaper ownership seam. The hook runs after reap_scene_prep_tasks()
	// snapshots finished jobs and before any wait or delete, outside
	// scene_prep_mutex. The counters expose duplicate selection and the number of
	// task waits. Never bound in _bind_methods(): no new GDScript API.
	static void _debug_set_reap_snapshot_hook_for_testing(const std::function<void()> &p_hook);
	// Test-only publication seam: called at the instant a job becomes visible
	// to reapers, while scene_prep_mutex is held. Reports whether task_id was
	// already published, so the test needs no access to the private job type.
	// Never bound in _bind_methods().
	static void _debug_set_scene_prep_publish_hook_for_testing(const std::function<void(bool)> &p_hook);
	static int _debug_get_reap_double_claim_count_for_testing();
	static int _debug_get_reap_wait_count_for_testing();
	// Test-only: number of scene-prep cache-cap warnings emitted, so a suite
	// can assert the guard fires once per over-cap job. Never bound.
	static int _debug_get_scene_prep_cap_warning_count_for_testing();
	static void _debug_reset_scene_prep_cap_warning_count_for_testing();
	// Test-only: count of disk-side prevalidate_zstd_payload() calls, so a
	// suite can assert FallbackBackend CPU prewarm skips block-header walks.
	static uint64_t _debug_get_zstd_prevalidate_call_count_for_testing();
	static void _debug_reset_zstd_prevalidate_call_count_for_testing();
	// Test-only: assembled natural layer bytes from the chunked layered path.
	static Array _debug_build_chunked_layers_for_testing(const Payload &p_meta,
			const Vector<Ref<DSRequest>> &p_requests);
	// Test-only: force the cap the warning guard compares against, so the test
	// does not depend on a live DSTextureCache singleton (other suites delete
	// it). A negative value restores the singleton lookup. Never bound.
	static void _debug_set_scene_prep_cache_cap_override_for_testing(int p_cap);
	static void _debug_clear_scene_prep_cache_cap_override_for_testing();
#endif

	friend struct PreloaderUnpackTest;
	friend struct PrewarmBudgetTest;
	friend struct PreloaderBuildReapTest;
	friend struct ScenePrepRaceTest;
	friend struct StreamDriverTickTest;

private:
	struct Tracked {
		uint64_t tag = 0;
		Payload meta;
		Vector<Ref<DSRequest>> requests;
		// GPU-path fields: destination texture allocated on the render
		// thread. is_gpu entries skip the memory build; completion wraps
		// gpu_tex_rid as Texture2DRD. gpu_failed drops the entry (sync
		// load remains available) and orphans the RID for render-thread
		// release when one was allocated.
		RID gpu_tex_rid;
		bool is_gpu = false;
		bool gpu_failed = false;
		// Monotonic id of the GpuChunk this GPU entry belongs to. One chunk can
		// hold several textures, so the in-flight window counts chunks, not
		// Tracked entries (see get_in_flight_gpu_chunk_count()).
		uint64_t gpu_chunk_id = 0;
		// Set when pump_gpu_prewarm() moves the owning chunk into
		// gpu_posted_chunks, and cleared by attach_uploads() once its requests
		// are staged. It marks ONLY the render-thread alloc gap; a chunk with
		// attached requests stays in flight through its requests' terminal
		// status instead. Clearing at attach is load-bearing: leaving it set
		// until poll_completed() erases the entry keeps the driver's window full
		// across over-budget frames where completion polling is deferred, so no
		// further chunk can ever be pumped.
		bool gpu_chunk_posted = false;
		// Set while this CPU entry is awaiting paced submission in cpu_queue.
		bool cpu_queued = false;
		// Set while this CPU entry is being built by an offloaded worker task.
		// The entry stays in `pending` (so the unbuilt counts stay honest) but
		// the tag scan and every poll skip it, so it cannot be taken twice.
		bool build_in_flight = false;
	};

	// One CPU build handed to WorkerThreadPool because it did not fit the
	// calling thread's slice. Owned by State::build_jobs until a poll or
	// shutdown reaps the finished task. The entry keeps the request Refs alive
	// while the worker builds, so a completion thread can never free them
	// mid-build.
	struct BuildJob {
		int64_t id = 0;
		Tracked entry;
		uint64_t generation = 0;
		uint64_t job_bytes = 0;
		std::atomic<bool> done{false};
		// Claimed under State::mutex before the engine wait is issued, so the
		// reap loop and the shutdown sweep cannot wait the same id twice.
		bool task_waited = false;
	};

	struct ScenePrepJob {
		int64_t scene_tag = 0;
		PackedStringArray paths;
		String scene_path;
		int chunk_size = 16;
		bool prefer_gpu = true;
		int64_t max_chunk_bytes = 0;
		bool paced_cpu = false;
		bool cancelled = false; // guarded by scene_prep_mutex
		uint64_t tex_tag = 0;
		PackedStringArray tail_paths;
		int64_t task_id = -1;
		std::atomic<bool> done{false};
	};

	struct CompletedScenePrep {
		int64_t scene_tag = 0;
		uint64_t tex_tag = 0;
		PackedStringArray tail_paths;
	};

	static std::mutex scene_prep_mutex;
	static std::vector<ScenePrepJob *> scene_prep_jobs;
	static std::vector<CompletedScenePrep> completed_scene_preps;
	static void scene_prep_entry(void *p_userdata);
	static void warn_if_scene_prep_exceeds_cache_cap(const String &p_scene_path, const PackedStringArray &p_paths);

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Guarded by s_reap_claim_mutex, never by scene_prep_mutex. The claim set
	// lets a test detect two reapers selecting the same job pointer.
	static std::mutex s_reap_claim_mutex;
	static std::function<void()> s_reap_snapshot_hook;
	// Guarded by scene_prep_mutex, not by s_reap_claim_mutex. Lets a test
	// observe task_id at the exact publication point.
	static std::function<void(bool)> s_scene_prep_publish_hook;
	static std::unordered_set<ScenePrepJob *> s_reap_claimed_jobs;
	static std::atomic<int> s_reap_double_claim_count;
	static std::atomic<int> s_reap_wait_count;
	static std::atomic<int> s_scene_prep_cap_warning_count;
	static std::atomic<int> s_scene_prep_cache_cap_override;
#endif

	// One GPU chunk: pending-table ids + payloads, allocated + enqueued +
	// flush-attempted inside a single render-thread callback so backend
	// destination queries run inline (zero cross-thread rendezvous).
	struct GpuChunkItem {
		int64_t pending_id = 0;
		Payload meta;
	};
	struct GpuChunk {
		uint64_t tag = 0;
		uint64_t chunk_id = 0;
		std::vector<GpuChunkItem> items;
	};

	struct CpuQueueItem {
		int64_t pending_id = 0;
		uint64_t tag = 0;
		Payload meta;
	};

	struct State {
		std::mutex mutex;
		std::condition_variable pending_cv;
		// Offloaded CPU builds: WorkerThreadPool task id -> owned job.
		// in_flight_builds is the drain counter; never call
		// WorkerThreadPool::is_task_completed() after wait_for_task_completion()
		// (the id is retired and the call errors with "Invalid Task ID").
		std::unordered_map<int64_t, BuildJob *> build_jobs;
		int in_flight_builds = 0;
		uint64_t in_flight_build_bytes = 0;
		std::atomic<bool> background_pacing{false};
		// Incremented by shutdown(); a job captured an older generation must not
		// store into the cache of the next session (teardown of one test's cache
		// must not poison the next test's offloaded builds).
		uint64_t shutdown_generation = 0;
		std::unordered_map<int64_t, Tracked> pending;
		HashMap<String, int> pending_paths;
		int64_t next_id = 1;
		uint64_t next_gpu_chunk_id = 1;
		std::mutex archive_mutex;
		String archive_path;
		Ref<DSPkg> archive;
		// Cached result of the last archive-path resolution, served under
		// archive_mutex. Caches BOTH outcomes: a found path (saves the
		// 1-probe res:// hit per path while the archive stays open) and
		// the empty miss (false-fast: zero FileAccess::file_exists probes
		// on repeat unresolvable-path prewarms). Invalidated by
		// rescan_archive() / shutdown() via resolved_archive_probed=false
		// + generation bump. Keyed by the configured archive_name so a
		// runtime rename re-probes instead of serving the old archive.
		String resolved_archive_path;
		String resolved_archive_filename;
		bool resolved_archive_probed = false;
		uint64_t archive_generation = 0;
		// Enqueue fast-path header cache (positive entries + failure
		// entries): dstex res path -> PayloadHeader, served with zero
		// FileAccess::open on mtime match. Positive hits skip the open
		// entirely (1 stat); failure hits skip the re-open. Guarded by
		// State::mutex (already present): first-publisher-wins per
		// generation. Invalidated by invalidate_header_cache() via
		// generation bump + clear (called from shutdown()/rescan_archive()).
		HashMap<String, PayloadHeader> header_cache;
		uint64_t header_cache_generation = 0;

		// GPU prewarm chunk queue: pending chunks awaiting one
		// render-thread callback each (background mode caps posted chunks
		// to 1; loading-screen mode pipelines up to 8). gpu_posted_chunks
		// holds chunks posted to the render thread. gpu_orphans holds
		// destination RIDs whose requests failed, released on the render
		// thread (free_rid is render-thread-only).
		std::deque<GpuChunk> gpu_chunks;
		std::deque<GpuChunk> gpu_posted_chunks;
		std::vector<RID> gpu_orphans;
		bool gpu_orphan_free_posted = false;
		std::deque<CpuQueueItem> cpu_queue;
		int64_t skipped_unsupported_codec_count = 0;
	};

	static State &state();
	static void note_skipped_unsupported_codec(int p_count);

	static bool resolve_payload(const String &p_engine_path, Payload &r_out);
	static String resolve_archive_path();
	static bool fill_from_dspkg(const String &p_engine_path, Payload &r_out);
	static bool fill_from_import_remap(const String &p_engine_path, Payload &r_out);
	static bool fill_from_dstex_file(const String &p_engine_path, const String &p_dstex_path, Payload &r_out);
	static bool validate_payload(const Payload &p_payload);
	// Off-thread GDeflate tile-stream header validation for one resolved
	// payload. Reuses the caller's FileAccess handle (one open per archive)
	// and stamps p_payload.gdeflate_prevalidated only when every stream that
	// expand_requests() will emit was checked at its exact offset/size.
	static bool prevalidate_gdeflate_payload(const Payload &p_payload, Ref<FileAccess> &p_file);
	// Off-thread Zstd single-frame validation for one resolved payload. Uses
	// the bounded frame/block-header walk on the caller's FileAccess handle and
	// covers every stream expand_requests() / build_gpu_upload_requests() will
	// emit, so stamped requests skip the Win32 backend's synchronous walk.
	static bool prevalidate_zstd_payload(const Payload &p_payload, Ref<FileAccess> &p_file);
	// Shared Zstd prewarm gate (backend, D3D12, GPU decompression, tier >= 2,
	// use_gpu_zstd_decompression). Private static so PreloaderUnpackTest can
	// assert the same predicate loader fallback uses without a live Win32 queue.
	static bool prewarm_should_skip_unsupported_codec(const Payload &p_payload, const DSContext *p_ctx);



	// C++-internal header-cache plumbing (no ClassDB bindings by design —
	// this class is deliberately not a registered Godot class).
	static void invalidate_header_cache();
	// Tri-state lookup: returns true on a generation+mtime match for EITHER
	// a positive entry (r_out.open_failed=false, build from it) or a
	// failure entry (r_out.open_failed=true, fail without opening).
	// Returns false on miss (no entry, stale generation, or mtime drift).
	static bool try_get_cached_header(const String &p_dstex_path, PayloadHeader &r_out);
	static void publish_header_cache(const String &p_dstex_path, const PayloadHeader &p_header);
	// Downgrades a positive header-cache entry to a failure entry in place.
	// Used when the fixed header parses but the payload builder rejects the
	// file (chunk table corrupt/truncated): the observed mtime/file_len are
	// preserved so the failure stays keyed to this exact file revision, and
	// repeats fail with one stat and zero opens until the file's mtime moves
	// or invalidate_header_cache()/rescan_archive() bump the generation.
	// Re-publishing a failure entry would be ignored (publish_header_cache is
	// first-publisher-wins for an unchanged generation+mtime+file_len), so
	// this mutates the one field under the same mutex. A missing entry is not
	// an error: the caller already failed closed, and the next attempt
	// re-reads the header and fails again.
	static void mark_header_failed(const String &p_dstex_path);
	// Single-open single-bulk miss path: one FileAccess::open + ONE
	// get_buffer(header + largest possible mip table, 16 V2 entries) with
	// the entries parsed from that same buffer via memcpy — no second I/O,
	// no Dictionary/Packed* churn until Payload construction. Validates
	// magic/version/1..16 mips/bounds exactly as DSTex::read_header does
	// today. On failure returns false with r_out carrying the failure
	// entry (mtime/file_len observed, open_failed=true) for the caller to
	// publish, so repeats skip the re-open.
	static bool read_header_uncached(const String &p_dstex_path, PayloadHeader &r_out);
	// Batch warm helper: best-effort fill of positive + failure entries
	// for known dstex paths in one pass (one stat + at most one open per
	// uncached path, duplicates skipped). C++-internal only; deliberately
	// NOT wired into prewarm_async(), whose package hits must stay
	// zero-stat — prefetching every engine path upfront would add a stat
	// per package-served texture. Intended for callers (tests, scene
	// collectors) that already hold dstex paths.
	static void prefetch_headers(const PackedStringArray &p_dstex_paths);
	// Shared hit/miss Payload construction so both paths stay identical.
	// Returns false when a chunked header's variable-length chunk table is
	// rejected by the validated parser (DSTex::read_header). A chunked file
	// whose table cannot be read is NOT a valid unchunked file: the v3 mip
	// table stores the first chunk offset and the summed chunk sizes, so a
	// downgraded payload would pass validate_payload() and stage concatenated
	// GDeflate streams as one whole-mip request. r_out is reset to a default
	// Payload on failure so no caller can observe a half-built payload.
	static bool payload_from_header(const String &p_engine_path, const String &p_dstex_path, const PayloadHeader &p_header, Payload &r_out);

	// One DSRequest per independently-decompressed unit: exactly one for v1
	// (single continuous stream), one per mip for v2 (individually
	// compressed footprints). Mirrors _load_texture_payload's split.
	static bool expand_requests(const Payload &p_payload, uint64_t p_tag, Vector<Ref<DSRequest>> &r_out);

	static Ref<Texture> build_texture(const Payload &p_meta, const std::vector<PackedByteArray> &p_buffers);
	static Ref<Texture> build_chunked_texture(const Payload &p_meta, const Vector<Ref<DSRequest>> &p_requests);

	// GPU chunk pipeline (all render-thread-affine RD work happens in
	// process_gpu_chunk_on_render_thread; pump/attach/orphan helpers run
	// on the calling thread under State::mutex).
	// Shared resolve+dedup core for prewarm_async/prewarm_gpu_async:
	// boot-warmer index load, cache/engine dedup, payload resolve +
	// validate. Fills r_payloads, r_skipped_cached, r_skipped_unresolvable.
	// Callers pass r_payloads through
	// truncate_prewarm_payloads_for_cache_budget() before enqueueing so the
	// budgeted priority prefix is marked prewarmed.
	static void collect_prewarm_payloads(const PackedStringArray &p_paths, std::vector<Payload> &r_payloads, int &r_skipped_cached, int &r_skipped_unresolvable);
	static void process_gpu_chunk_on_render_thread();
	static void free_gpu_orphans_on_render_thread();
	static void queue_gpu_orphan_rid(const RID &p_rid);
	static bool main_or_render_thread();
	static void alloc_gpu_item_on_render_thread(RenderingDevice *p_rd, DSContext *p_ctx, uint64_t p_tag, const GpuChunkItem &p_item);
	static void mark_gpu_item_failed(int64_t p_pending_id);
	static void complete_gpu_entry(const Tracked &p_entry, DSTextureCache *p_cache, int &r_stored);
	// CPU completion body shared by the inline slice and the offloaded task.
	// r_stored is true only when the cache accepted the texture; r_entry_bytes
	// is the slice byte charge (charged whenever a texture was built).
	static void complete_cpu_entry(const Tracked &p_entry, DSTextureCache *p_cache, int &r_stored, uint64_t &r_entry_bytes);
	// pending_paths decrement + pending_cv notify; caller holds State::mutex.
	static void unblock_pending_paths_locked(const Tracked &p_entry);
	// WorkerThreadPool native task: builds and stores one CPU entry, then
	// retires it from `pending`. Safe on any pool thread (ImageTexture path).
	static void run_offloaded_cpu_build(void *p_user);
	// Caller holds State::mutex. Returns false when no pool is available, in
	// which case the caller builds inline (progress beats a strict bound).
	static bool offload_cpu_build_locked(int64_t p_id);
	static void pump_gpu_orphans();
};

} // namespace godot

#endif // DS_PRELOADER_H
