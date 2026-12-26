// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_resource_format_loader.h"
#include "ds_preloader.h"
#include "ds_texture_cache.h"
#include "ds_texture_owner.h"
#include "ds_texture_pipeline_common.h"
#include "../compression/gdeflate_decompressor.h"
#include "../compression/zstd_codec.h"
#include "../core/ds_context.h"
#include "../core/ds_log.h"
#include "../core/ds_request.h"
#include "../core/ds_request_budget.h"
#include "core/ds_settings.h"
#include "../formats/dspkg_format.h"
#include "../formats/dstex_format.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/texture2d_array.hpp>
#include <godot_cpp/classes/texture2d_array_rd.hpp>
#include <godot_cpp/classes/texture2drd.hpp>
#include <godot_cpp/classes/thread.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/variant/vector2i.hpp>

#include <atomic>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace godot {

namespace {

// Unauthorized-archive log dedup state. Native, trivially destructible types only:
// a godot::String here would destruct at DLL unload, after Godot's allocator is
// gone (GODOT_QUIRKS.md Section 6). Mirrors DSPkg's own dedup state.
dsgd_texture_pipeline::UnauthorizedReportDedup s_loader_unauth_dedup;

// Bounded wait for a threaded ResourceLoader worker that hits a texture already
// in-flight in DSPreloader. Finite so a stalled prewarm cannot pin a worker
// indefinitely; on timeout the worker falls through to the duplicate CPU decode
// rather than blocking the load forever. The main/render-thread path uses 0.
static constexpr uint32_t kThreadedLoaderAwaitPendingMs = 1000;

// Chunked loader batches use tags in a dedicated high-bit range so
// cancel_requests_with_tag() cannot collide with prewarm tags (which start at
// 1 and count upward in DSContext). Non-zero is mandatory: FallbackBackend
// ignores tag 0 in its cancellation guard.
std::atomic<uint64_t> s_loader_load_tag{ 1ULL << 63 };

uint64_t alloc_loader_load_tag() {
	uint64_t tag = s_loader_load_tag.fetch_add(1, std::memory_order_relaxed);
	if (tag == 0 || (tag & (1ULL << 63)) == 0) {
		tag = 1ULL << 63;
		s_loader_load_tag.store(tag + 1, std::memory_order_relaxed);
	}
	return tag;
}

void log_gpu_load_fallback(const String &p_cache_key, const String &p_failure_reason) {
	Engine *engine = Engine::get_singleton();
	const bool is_editor = engine != nullptr && engine->is_editor_hint();
	if (is_editor && p_failure_reason.contains("synchronous batch submission is in progress")) {
		UtilityFunctions::print("[DirectStorage] Editor preview loaded ", p_cache_key,
				" via CPU fallback (another GPU batch was in progress; harmless during import).");
		return;
	}
	const char *scope = is_editor ? "[editor]" : "[runtime]";
	UtilityFunctions::push_warning("DSResourceFormatLoader ", scope, ": GPU texture load failed for ",
			p_cache_key, " (", p_failure_reason, "); falling back to CPU decompression.");
}

// Loader-local archive-path cache. Has its own guard and generation and
// shares no state with the preloader, so the sync and async queues stay
// separate. Caches BOTH outcomes of the configured archive probe
// (project path + executable-directory join + globalized path): a hit
// serves the found path, a miss serves empty with zero
// FileAccess::file_exists probes (false-fast). The answer is keyed by
// dsgd_extension/archive_name: that setting can change at runtime, so a
// resolution made under the old name must never be served after a rename.
// A newly created archive is picked up on the next loader teardown
// (destructor invalidates + bumps generation); the positive open-handle
// cache in _get_or_open_archive is untouched.

struct LoaderArchiveResolution {
	std::mutex mutex;
	String resolved_path;
	String archive_filename;
	bool probed = false;
	uint64_t generation = 0;
};

LoaderArchiveResolution &loader_archive_resolution() {
	static LoaderArchiveResolution s;
	return s;
}

// Which codecs the loader may hand to the DirectStorage GPU path.
//
// GDeflate and uncompressed payloads have always been eligible. Zstd requires
// the shared Win32 Zstd gate (D3D12, GPU decompression enabled, tier 2 GPU
// fallback or 3 GPU optimized, and dsgd_extension/use_gpu_zstd_decompression
// enabled). Setting that key false forces libzstd CPU decode; CPU fallback
// tier 1 and absent tier 0 always decode with libzstd on the CPU.
bool loader_gpu_codec_allowed(int p_compression_format, const DSContext *p_ctx) {
	const bool built_in = p_compression_format == static_cast<int>(DSCompressionFormat::NONE) ||
			p_compression_format == static_cast<int>(DSCompressionFormat::GDEFLATE);
	if (built_in) {
		return true;
	}
	if (p_compression_format != static_cast<int>(DSCompressionFormat::ZSTD)) {
		return false;
	}
	return p_ctx != nullptr && p_ctx->get_active_backend_name() == "Win32DirectStorage" &&
			p_ctx->is_zstd_request_path_allowed();
}

// Codec-scoped GPU route gate. GDeflate uses its canonical per-codec enable
// state. Zstd only needs the global GPU route to be active here because its
// dedicated gate is evaluated by loader_gpu_codec_allowed and records the
// legacy zstd_gpu_unavailable fallback reason when closed. Uncompressed
// uploads keep the legacy GDeflate gate (widened when Zstd GPU is enabled).
bool loader_gpu_path_active(int p_compression_format, const DSContext *p_ctx) {
	if (p_ctx == nullptr) {
		return false;
	}
	const bool gdeflate_enabled = p_ctx->is_gpu_decompression_enabled_for(DSRequest::COMPRESSION_GDEFLATE);
	const bool zstd_enabled = p_ctx->is_gpu_decompression_enabled_for(DSRequest::COMPRESSION_ZSTD);
	if (p_compression_format == static_cast<int>(DSCompressionFormat::GDEFLATE)) {
		return gdeflate_enabled;
	}
	if (p_compression_format == static_cast<int>(DSCompressionFormat::ZSTD)) {
		return gdeflate_enabled || zstd_enabled;
	}
	return p_ctx->is_gpu_decompression_enabled() || zstd_enabled;
}

bool loader_codec_route_is_explicit_cpu(int p_compression_format, const DSContext *p_ctx) {
	return p_ctx != nullptr && p_ctx->get_codec_route(p_compression_format) == DSContext::CODEC_ROUTE_CPU;
}

// True only for the tier-aware default that sends a Tier-2 Zstd payload to the
// DirectStorage CPU-worker path while the codec GPU route is otherwise usable.
bool loader_codec_route_is_default_zstd_tier2(int p_compression_format, const DSContext *p_ctx) {
	if (p_ctx == nullptr || p_compression_format != static_cast<int>(DSCompressionFormat::ZSTD)) {
		return false;
	}
	if (p_ctx->get_codec_route(p_compression_format) != DSContext::CODEC_ROUTE_DEFAULT) {
		return false;
	}
	return p_ctx->is_gpu_route_available_for(DSRequest::COMPRESSION_ZSTD) &&
			p_ctx->get_compression_support_tier(DSRequest::COMPRESSION_ZSTD) < 3;
}

// Bounded wait for loader-submitted memory requests. D3D12 uses a kernel fence
// wait; FallbackBackend drains with a bounded polling loop.
bool wait_for_async_requests_bounded(DSContext *p_context, const Vector<Ref<DSRequest>> &p_requests) {
	if (!p_context) {
		return false;
	}
	if (p_context->is_d3d12_backend()) {
		if (!p_context->wait_for_completion(5000)) {
			return false;
		}
		p_context->collect_completed_results();
		for (int i = 0; i < p_requests.size(); ++i) {
			if (p_requests[i].is_valid() && p_requests[i]->get_status() == DSRequest::STATUS_FAILED) {
				return false;
			}
		}
		return true;
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline) {
		p_context->collect_completed_results();
		bool all_complete = true;
		for (int i = 0; i < p_requests.size(); ++i) {
			if (p_requests[i].is_valid() && p_requests[i]->get_status() != DSRequest::STATUS_COMPLETED && p_requests[i]->get_status() != DSRequest::STATUS_FAILED) {
				all_complete = false;
				break;
			}
		}
		if (all_complete) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return false;
}

bool submit_loader_memory_wave(DSContext *p_context, const Vector<Ref<DSRequest>> &p_requests,
		uint64_t p_tag, bool p_use_sub_threads, const String &p_cache_key, const char *p_label) {
	if (p_context == nullptr) {
		return false;
	}
	if (p_requests.size() == 0) {
		return true;
	}
	if (p_use_sub_threads) {
		const Error err = p_context->flush_batch_async();
		if (err != OK) {
			p_context->cancel_requests_with_tag(p_tag);
			UtilityFunctions::push_warning("DSResourceFormatLoader: Asynchronous ", p_label,
					" DirectStorage submission failed (", static_cast<int64_t>(err), ") for ",
					p_cache_key, "; using CPU decompression fallback.");
			return false;
		}
		if (!wait_for_async_requests_bounded(p_context, p_requests)) {
			p_context->cancel_requests_with_tag(p_tag);
			UtilityFunctions::push_warning("DSResourceFormatLoader: Asynchronous ", p_label,
					" DirectStorage memory load did not complete for ", p_cache_key,
					"; using CPU decompression fallback.");
			return false;
		}
	} else {
		p_context->flush_batch();
	}
	for (int i = 0; i < p_requests.size(); ++i) {
		if (p_requests[i].is_null() ||
				p_requests[i]->get_status() != DSRequest::STATUS_COMPLETED) {
			p_context->cancel_requests_with_tag(p_tag);
			UtilityFunctions::push_warning("DSResourceFormatLoader: ", p_label,
					" DirectStorage memory load did not complete for ", p_cache_key,
					"; using CPU decompression fallback.");
			return false;
		}
	}
	return true;
}

} // namespace

void DSResourceFormatLoader::_bind_methods() {
}

DSResourceFormatLoader::DSResourceFormatLoader() {
}

DSResourceFormatLoader::~DSResourceFormatLoader() {
	std::lock_guard<std::mutex> lock(archive_mutex);
	cached_dspkg.unref();
	cached_archive_path = String();
	cached_archive_size = 0;
	cached_archive_write_time = 0;
	// Rescan-on-shutdown: drop the cached triple-probe resolution so a
	// textures.dspkg created/imported during this session resolves fresh
	// after teardown/reload. Lock order (archive_mutex -> resolution
	// mutex) is the only nesting site; no inversion possible.
	LoaderArchiveResolution &res = loader_archive_resolution();
	std::lock_guard<std::mutex> res_lock(res.mutex);
	res.resolved_path = String();
	res.archive_filename = String();
	res.probed = false;
	res.generation++;
}

PackedStringArray DSResourceFormatLoader::_get_recognized_extensions() const {
	PackedStringArray ext;
	ext.append("dstex");
	ext.append("dspkg");
	return ext;
}

bool DSResourceFormatLoader::_recognize_path(const String &p_path, const StringName &p_type) const {
	if (!_handles_type(p_type)) {
		return false;
	}

	String ext = p_path.get_extension().to_lower();
	if (ext == "dstex" || ext == "dspkg") {
		return true;
	}

	// Physical source images belong to the importer; only virtual archive entries
	// should be recognized for their source extensions.
	return !FileAccess::file_exists(p_path) && _exists(p_path);
}

// Pure query predicate. Godot calls this while scanning every registered loader
// for type compatibility, and _recognize_path() above calls it too, so an
// unsupported type is a normal "false" and must stay silent: logging here means
// one red engine error per probe, including probes the user never initiated.
// Types outside the set below (Texture3D, Texture2DArray, TextureLayered,
// Cubemap, TextureCube) fall through to the silent rejection; there is no
// _load() diagnostic to keep in their place because _load() receives no type
// hint and is never dispatched for a type this predicate rejected.
bool DSResourceFormatLoader::_handles_type(const StringName &p_type) const {
	const String type_str = p_type;
	if (type_str.is_empty() || type_str == "Texture2D" || type_str == "CompressedTexture2D" ||
			type_str == "TextureLayered" || type_str == "Texture2DArray" ||
			type_str == "CompressedTexture2DArray" ||
			type_str == "Resource" || type_str == "Texture" || type_str == "RefCounted" || type_str == "Object") {
		return true;
	}
	return false;
}

String DSResourceFormatLoader::_get_resource_type(const String &p_path) const {
	String ext = p_path.get_extension().to_lower();
	if (ext == "dstex") {
		if (FileAccess::file_exists(p_path)) {
			Ref<DSTex> dstex;
			dstex.instantiate();
			const Dictionary header = dstex.is_valid() ? dstex->read_header(p_path) : Dictionary();
			if (!header.is_empty() &&
					(static_cast<int>(header.get("depth_or_layers", 1)) > 1 ||
							static_cast<int>(header.get("texture_type", 0)) == DSTEX_TEXTURE_TYPE_2D_ARRAY)) {
				return "Texture2DArray";
			}
			return "Texture2D";
		}
		// Exported builds exclude loose .dstex files and keep the payload only
		// in textures.dspkg. Probe the archive so a layered entry still reports
		// Texture2DArray instead of silently claiming Texture2D.
		const String archive_path = _resolve_archive_path(_configured_archive_logical());
		if (!archive_path.is_empty()) {
			Ref<DSPkg> pkg = _get_or_open_archive(archive_path);
			if (pkg.is_valid()) {
				const Dictionary info = pkg->get_entry_info(p_path);
				if ((info.has("depth_or_layers") && static_cast<int>(info["depth_or_layers"]) > 1) ||
						(info.has("texture_type") && static_cast<int>(info["texture_type"]) == DSTEX_TEXTURE_TYPE_2D_ARRAY)) {
					return "Texture2DArray";
				}
			}
		}
		return "Texture2D";
	}
	if (ext == "dspkg") {
		return "Resource";
	}
	if (_is_texture_archive_entry(p_path)) {
		return "Texture2D";
	}
	return "";
}

String DSResourceFormatLoader::_configured_archive_logical() const {
	return String("res://") + dsgd_texture_pipeline::resolve_configured_archive_filename();
}

String DSResourceFormatLoader::_resolve_archive_path(const String &p_logical_path) const {
	if (dsgd_texture_pipeline::archive_resolution_blocked_by_editor()) {
		return String();
	}

	OS *os = OS::get_singleton();
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	const String archive_filename = dsgd_texture_pipeline::resolve_configured_archive_filename();
	const String canonical_logical = "res://" + archive_filename;

	if (FileAccess::file_exists(p_logical_path)) {
		if (project_settings && p_logical_path.begins_with("res://")) {
			String globalized_probe = project_settings->globalize_path(p_logical_path);
			if (!FileAccess::file_exists(globalized_probe)) {
				UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "CONFIGURATION ERROR: Archive '", p_logical_path,
						"' is embedded inside the Godot PCK pack! DirectStorage hardware DMA requires a standalone file on the physical disk. "
						"DirectStorage DMA is disabled; degrading to CPU decompression.");
			}
		}
		return p_logical_path;
	}

	if (p_logical_path != canonical_logical && p_logical_path != "res://textures.dspkg") {
		return String();
	}

	// Cached resolution: the candidate probe below used to run on EVERY
	// miss — per _load, _exists, _recognize_path and _get_resource_type
	// call. A cached miss returns empty with zero probes (false-fast);
	// a cached hit skips straight to the caller.
	{
		std::lock_guard<std::mutex> lock(loader_archive_resolution().mutex);
		LoaderArchiveResolution &res = loader_archive_resolution();
		if (res.probed && res.archive_filename == archive_filename) {
			return res.resolved_path;
		}
	}

	String found = dsgd_texture_pipeline::probe_physical_archive_candidates(archive_filename);

	{
		std::lock_guard<std::mutex> lock(loader_archive_resolution().mutex);
		LoaderArchiveResolution &res = loader_archive_resolution();
		if (!res.probed || res.archive_filename != archive_filename) {
			// First publisher wins within one archive_name generation; a
			// runtime rename starts a fresh probe with the new name.
			res.resolved_path = found;
			res.archive_filename = archive_filename;
			res.probed = true;
		} else {
			// Lost a probe race while unlocked: honor the winner.
			found = res.resolved_path;
		}
	}

	if (found.is_empty() &&
			static_cast<bool>(dsgd_settings::get_setting("bundle_dspkg", "export/bundle_dspkg", false))) {
		String exe_dir = os ? os->get_executable_path().get_base_dir() : String();
		String candidates_str = String("'res://") + archive_filename + String("', '") + exe_dir.path_join(archive_filename) +
				String("', '") + project_settings->globalize_path(canonical_logical) + String("'");
		if (archive_filename != "textures.dspkg") {
			candidates_str += String(", 'res://textures.dspkg', '") + exe_dir.path_join("textures.dspkg") +
					String("', '") + project_settings->globalize_path("res://textures.dspkg") + String("'");
		}
		UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "Archive '", archive_filename, "' not found. Searched candidates: ", candidates_str, ".");
	}

	return found;
}

DSResourceFormatLoader::ArchiveIdentity DSResourceFormatLoader::_probe_archive_identity(const String &p_path) const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (debug_archive_io_hook) {
		debug_archive_io_hook(ARCHIVE_IO_PROBE);
	}
#endif
	ArchiveIdentity identity;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null() || !file->is_open()) {
		return identity;
	}
	identity.size = static_cast<uint64_t>(file->get_length());
	file->close();
	identity.write_time = static_cast<uint64_t>(FileAccess::get_modified_time(p_path));
	identity.valid = true;
	return identity;
}

// True while the file the cached TOC was parsed from still looks the same.
// Godot exposes mtime in whole seconds, so size is the discriminating field
// for a replacement that lands inside one second; a same-size swap within the
// same second is not detected here.
bool DSResourceFormatLoader::_cached_archive_is_current(const String &p_path, uint64_t p_size, uint64_t p_write_time) const {
	const ArchiveIdentity identity = _probe_archive_identity(p_path);
	return identity.valid && identity.size == p_size && identity.write_time == p_write_time;
}

Ref<DSPkg> DSResourceFormatLoader::_get_or_open_archive(const String &p_archive_path) const {
	if (p_archive_path.is_empty()) {
		return Ref<DSPkg>();
	}

	// Snapshot the published triple under the lock and nothing else: a lookup on any
	// thread waits here, so no file I/O and no TOC parse may run inside this scope.
	// The Ref is copied under the lock so the object is owned before it is dropped.
	String cached_path;
	Ref<DSPkg> cached;
	uint64_t cached_size = 0;
	uint64_t cached_write_time = 0;
	{
		std::lock_guard<std::mutex> lock(archive_mutex);
		cached_path = cached_archive_path;
		cached = cached_dspkg;
		cached_size = cached_archive_size;
		cached_write_time = cached_archive_write_time;
	}

	if (cached_path == p_archive_path && cached.is_valid()) {
		// Freshness probe: kernel I/O, deliberately outside the lock. This per-call
		// check is what makes a replaced archive observable without a restart
		// (issue #0182); throttling it would serve the previous entry table.
		if (_cached_archive_is_current(p_archive_path, cached_size, cached_write_time)) {
			return cached;
		}
		// The archive changed on disk: the parse below replaces the cached entry
		// instead of serving the previous table.
		UtilityFunctions::print_verbose("DSResourceFormatLoader: Archive changed on disk; re-reading TOC for '" + p_archive_path + "'.");
	}

	// Miss or replacement: measure and parse with no lock held. DSPkg::open touches
	// only the instance it is called on, and its key state and unauthorized log are
	// internally guarded, so two callers may open the same archive concurrently.
	const ArchiveIdentity identity = _probe_archive_identity(p_archive_path);
	Ref<DSPkg> archive = _open_archive_instance(p_archive_path);
	if (archive.is_null()) {
		return Ref<DSPkg>();
	}

	{
		std::lock_guard<std::mutex> lock(archive_mutex);
		// A concurrent opener that parsed these same bytes may have published first.
		// Keep its instance so callers of one file identity share one TOC.
		if (cached_archive_path == p_archive_path && cached_dspkg.is_valid() &&
				cached_archive_size == identity.size && cached_archive_write_time == identity.write_time) {
			return cached_dspkg;
		}
		cached_archive_path = p_archive_path;
		cached_dspkg = archive;
		cached_archive_size = identity.size;
		cached_archive_write_time = identity.write_time;
		return cached_dspkg;
	}
}

Ref<DSPkg> DSResourceFormatLoader::_open_archive_instance(const String &p_archive_path) const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (debug_archive_io_hook) {
		debug_archive_io_hook(ARCHIVE_IO_OPEN);
	}
#endif
	return dsgd_texture_pipeline::open_archive_with_pairing(
			p_archive_path, s_loader_unauth_dedup, "DirectStorage", false);
}

bool DSResourceFormatLoader::_is_texture_archive_entry(const String &p_path) const {
	Ref<DSPkg> archive = _get_or_open_archive(_resolve_archive_path(_configured_archive_logical()));
	return archive.is_valid() && archive->has_texture(p_path);
}

bool DSResourceFormatLoader::_exists(const String &p_path) const {
	if (FileAccess::file_exists(p_path)) {
		return true;
	}
	return _is_texture_archive_entry(p_path);
}

// One deferred lazy initialization at a time, process-wide. The deferred call is
// drained by the main thread, which is the only thread that can both serve the
// device acquisition in single-threaded rendering and publish the backend.
static std::atomic<bool> s_loader_init_posted{false};

// Runs on the main thread at a MessageQueue flush inside Main::iteration().
static void ds_loader_initialize_context_on_main_thread() {
	s_loader_init_posted.store(false);
	DSContext *ctx = DSContext::get_singleton();
	if (ctx && !ctx->is_initialized()) {
		ctx->initialize_ds();
	}
}

bool DSResourceFormatLoader::_maybe_initialize_context(DSContext *p_ctx) const {
	if (!p_ctx || p_ctx->is_initialized()) {
		return false;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	// The main thread is the render thread in single-threaded rendering and can
	// wait one frame when rendering is threaded; the render thread fetches
	// inline. Only a background caller cannot serve an acquisition.
	const bool background_caller = !Thread::is_main_thread() && !(rs && rs->is_on_render_thread());
	if (!background_caller) {
		p_ctx->initialize_ds();
		return false;
	}
	Engine *engine = Engine::get_singleton();
	if (!engine || engine->get_main_loop() == nullptr) {
		// Nothing will drain a deferred call; keep this load on the CPU path.
		return true;
	}
	if (!s_loader_init_posted.exchange(true)) {
		UtilityFunctions::print_verbose(String(dsgd_log::EXTENSION_PREFIX) + "Loader deferred context initialization to the main thread; this load uses the CPU path.");
		callable_mp_static(ds_loader_initialize_context_on_main_thread).call_deferred();
	}
	return true;
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
bool DSResourceFormatLoader::_debug_loader_init_decision_for_testing() const {
	return _maybe_initialize_context(DSContext::get_singleton());
}

void DSResourceFormatLoader::_debug_run_pending_loader_init_for_testing() {
	if (!s_loader_init_posted.load()) {
		return;
	}
	ds_loader_initialize_context_on_main_thread();
}

RID DSResourceFormatLoader::_debug_last_failed_gpu_rid_for_testing() const {
	return debug_last_failed_gpu_rid;
}

bool DSResourceFormatLoader::_debug_last_failed_gpu_rid_was_in_flight_for_testing() const {
	return debug_last_failed_gpu_rid_in_flight;
}

void DSResourceFormatLoader::_debug_set_layered_capture_for_testing(bool p_enabled) const {
	std::lock_guard<std::mutex> lock(debug_layered_capture_mutex);
	debug_capture_layered_bytes = p_enabled;
	debug_last_layered_bytes.clear();
}

PackedByteArray DSResourceFormatLoader::_debug_layered_bytes_for_testing(int p_layer) const {
	std::lock_guard<std::mutex> lock(debug_layered_capture_mutex);
	if (p_layer < 0 || p_layer >= static_cast<int>(debug_last_layered_bytes.size())) {
		return PackedByteArray();
	}
	return debug_last_layered_bytes[static_cast<size_t>(p_layer)];
}

void DSResourceFormatLoader::_debug_set_archive_io_hook_for_testing(const std::function<void(int)> &p_hook) {
	debug_archive_io_hook = p_hook;
}

bool DSResourceFormatLoader::_debug_archive_mutex_is_free_for_testing() const {
	if (!archive_mutex.try_lock()) {
		return false;
	}
	archive_mutex.unlock();
	return true;
}
#endif

DSResourceFormatLoader::GpuSourceGate DSResourceFormatLoader::_check_gpu_source(const String &p_file_path, bool p_use_sub_threads) {
	GpuSourceGate gate;
	gate.use_sub_threads = p_use_sub_threads;

	ProjectSettings *ps = ProjectSettings::get_singleton();
	OS *os = OS::get_singleton();
	if (p_file_path.begins_with("res://")) {
		if (os && !os->has_feature("editor") && !static_cast<bool>(dsgd_settings::get_setting("bundle_dspkg", "export/bundle_dspkg", false))) {
			gate.is_physical_source = false;
		} else {
			String global_path = ps ? ps->globalize_path(p_file_path) : p_file_path;
			gate.is_physical_source = FileAccess::file_exists(global_path);
		}
	} else if (p_file_path.begins_with("user://")) {
		String global_path = ps ? ps->globalize_path(p_file_path) : p_file_path;
		gate.is_physical_source = FileAccess::file_exists(global_path);
	}

	return gate;
}

Variant DSResourceFormatLoader::_load_texture_payload(
		const String &p_file_path,
		uint64_t p_offset,
		uint64_t p_compressed_size,
		uint64_t p_original_size,
		uint32_t p_width,
		uint32_t p_height,
		uint32_t p_pixel_format,
		bool p_is_srgb,
		uint32_t p_mip_count,
		bool p_is_v2,
		const PackedInt64Array &p_mip_offsets,
		const PackedInt32Array &p_mip_sizes,
		const PackedInt32Array &p_mip_uncompressed_sizes,
		const PackedInt32Array &p_mip_row_pitches,
		const PackedInt32Array &p_mip_chunk_counts,
		const PackedInt64Array &p_chunk_offsets,
		const PackedInt32Array &p_chunk_compressed_sizes,
		const PackedInt32Array &p_chunk_uncompressed_sizes,
		bool p_chunked,
		const String &p_cache_key,
		const String &p_original_cache_key,
		int32_t p_cache_mode,
		bool p_use_sub_threads,
		int p_compression_format,
		bool p_as_image_texture,
		uint32_t p_logical_width,
		uint32_t p_logical_height,
		uint32_t p_array_layers,
		bool p_is_layered) const {
	(void)p_is_srgb;
	const bool prewarmed_at_entry = DSPreloader::was_texture_prewarmed(p_cache_key) ||
			(!p_original_cache_key.is_empty() && DSPreloader::was_texture_prewarmed(p_original_cache_key));
	const bool pending_at_entry = DSPreloader::is_texture_pending(p_cache_key) ||
			(!p_original_cache_key.is_empty() && DSPreloader::is_texture_pending(p_original_cache_key));
	if (DSContext *ds_ctx = DSContext::get_singleton()) {
		if (prewarmed_at_entry) {
			ds_ctx->note_loader_double_load();
		}
	}
	// An explicit 2D_ARRAY marker is authoritative even at one layer.
	if (p_is_layered || p_array_layers > 1) {
		return _load_layered_texture_payload(p_file_path, p_offset, p_compressed_size, p_original_size,
				p_width, p_height, p_pixel_format, p_array_layers, p_mip_count, p_is_v2,
				p_mip_offsets, p_mip_sizes, p_mip_uncompressed_sizes, p_mip_row_pitches,
				p_mip_chunk_counts, p_chunk_offsets, p_chunk_compressed_sizes, p_chunk_uncompressed_sizes,
				p_chunked, p_cache_key, p_original_cache_key, p_cache_mode, p_use_sub_threads,
				p_compression_format, p_as_image_texture, prewarmed_at_entry, pending_at_entry);
	}
	// The codec comes from the container header, never from the extension: a
	// writer that loses to its own compression stores NONE payloads, and those
	// must not be handed to DirectStorage as GDeflate.
	const bool is_gdeflate = p_compression_format == static_cast<int>(DSCompressionFormat::GDEFLATE);
	const bool is_zstd = p_compression_format == static_cast<int>(DSCompressionFormat::ZSTD);
	const bool is_none = p_compression_format == static_cast<int>(DSCompressionFormat::NONE);
	if (!ds_compression_format_is_valid(static_cast<uint8_t>(p_compression_format))) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Unsupported payload compression format ", p_compression_format, " for '", p_cache_key, "'.");
		return Variant();
	}
	if (p_width == 0 || p_height == 0 || p_mip_count == 0) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Invalid 2D texture dimensions or mip count for '", p_cache_key, "' (width=", p_width, ", height=", p_height, ", mips=", p_mip_count, ").");
		return Variant();
	}
	// NPOT display size (Phase 3 item 2): 0 means "same as storage". The
	// producers (v3 header, archive TLV) already validate logical <= storage,
	// but a hostile hand-edited file must not size-override past the texture.
	const uint32_t logical_width = p_logical_width == 0 ? p_width : p_logical_width;
	const uint32_t logical_height = p_logical_height == 0 ? p_height : p_logical_height;
	if (logical_width == 0 || logical_height == 0 || logical_width > p_width || logical_height > p_height) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Invalid logical texture dimensions for '", p_cache_key, "' (logical=", logical_width, "x", logical_height, ", storage=", p_width, "x", p_height, ").");
		return Variant();
	}
	const bool needs_size_override = (logical_width != p_width) || (logical_height != p_height);
	if (!dstex_sizes_are_sane(p_width, p_height, p_original_size, p_compressed_size)) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Payload exceeds sane texture bounds for '", p_cache_key, "' (FMT-01).");
		return Variant();
	}

	if (p_pixel_format >= RenderingDevice::DATA_FORMAT_MAX) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Unsupported texture data format ", p_pixel_format, " for '", p_cache_key, "'.");
		return Variant();
	}

	const int img_fmt = DSTex::rd_format_to_godot_format(p_pixel_format);
	if (img_fmt == Image::FORMAT_MAX || !DSTex::is_format_supported(img_fmt)) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Texture data format ", p_pixel_format, " cannot be represented as a supported 2D image for '", p_cache_key, "'.");
		return Variant();
	}

	if (p_compressed_size > UINT32_MAX || p_original_size > UINT32_MAX) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Payload size exceeds 32-bit limit (compressed=", p_compressed_size, ", original=", p_original_size, ")");
		return Variant();
	}

	DSContext *ds_ctx = DSContext::get_singleton();
	// A background caller must not initialize the context: the acquisition would
	// either stall for its full budget or publish the software fallback for the
	// whole process. Defer to the main thread and decode this load on the CPU.
	_maybe_initialize_context(ds_ctx);

	Ref<Texture2D> result_texture;
	// True once the GPU branch has handed its RID to the cache. Guards the
	// end-of-function store() so a GPU texture is never stored twice.
	bool ownership_transferred = false;

	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
	const bool gpu_codec_active = loader_gpu_path_active(p_compression_format, ds_ctx);
	const int codec_route_decision = ds_ctx ? ds_ctx->resolve_codec_route_for_payload(p_compression_format, true) : DSContext::CODEC_ROUTE_DEFAULT;
	const bool route_allows_gpu = codec_route_decision != DSContext::CODEC_ROUTE_CPU;

	// Thread-affinity gate for GPU DirectStorage decompression.
	// Direct GPU decompression requires the render thread because
	// RenderingDevice::get_driver_resource() and free_rid() assert
	// is_on_render_thread() and will fail or spam errors on workers.
	// Off-render-thread (main thread, ResourceLoader worker threads)
	// we fall back cleanly to memory destination + CPU GDeflate + ImageTexture.
	// Alignment: v2 textures carry 256-byte row-pitch / 512-byte placement
	// footprints; GPU path uploads the padded footprints directly while the
	// CPU fallback below unpads rows to natural image data via DSTex::get_mip_layout().
	// ResourceLoader sub-thread loads stay on the CPU path because GPU texture
	// resources are render-thread-affine.
	const GpuSourceGate source_gate = _check_gpu_source(p_file_path, p_use_sub_threads);
	const bool is_physical_source = source_gate.is_physical_source;

	// GPU RID ownership (#0126). A Texture2DRD is a non-owning wrapper, so the
	// device RID created below must leave this function with an owner: either
	// DSTextureCache (when store() accepts the texture) or a DSTextureOwner
	// attached to the texture (uncached modes, disabled cache, lost race).
	// Both outcomes are decided in the GPU branch right after that store()
	// call, so there is no pre-check to be invalidated by a cross-thread
	// set_enabled(false).

	bool can_attempt_gpu = false;
	const bool gpu_codec_ok = loader_gpu_codec_allowed(p_compression_format, ds_ctx);
	// Every outcome is recorded. The availability flags in
	// get_capability_report() cannot tell "GPU path configured" from "GPU path
	// taken", and a threaded load falls back with print_verbose only.
	auto note_fallback = [ds_ctx, &p_cache_key, &p_original_cache_key](DSContext::LoaderFallback p_reason) {
		if (ds_ctx == nullptr) {
			return;
		}
		// Show the path the caller asked for first; the hashed .godot/imported
		// payload path is only useful as secondary context (and may be empty for
		// direct loads, where it equals the original path).
		String display_path = p_cache_key;
		if (!p_original_cache_key.is_empty() && p_original_cache_key != p_cache_key) {
			display_path = p_original_cache_key + String("', payload '") + p_cache_key;
		}
		ds_ctx->note_loader_cpu_fallback(p_reason, display_path);
	};
	if (p_as_image_texture) {
		UtilityFunctions::print_verbose("DSResourceFormatLoader: Texture requested as ImageTexture for '" + p_cache_key + "'; bypassing GPU direct upload.");
		note_fallback(DSContext::LOADER_FALLBACK_IMAGE_TEXTURE_OPT_IN);
	} else if (!is_physical_source) {
		UtilityFunctions::print_verbose("DSResourceFormatLoader: Source file is embedded in PCK archive for '" + p_cache_key + "'; bypassing DirectStorage GPU upload.");
		note_fallback(DSContext::LOADER_FALLBACK_EMBEDDED_IN_PCK);
	} else if (!gpu_codec_active) {
		note_fallback(DSContext::LOADER_FALLBACK_GPU_DISABLED);
	} else if (ds_ctx && !ds_ctx->get_prefer_gpu()) {
		note_fallback(DSContext::LOADER_FALLBACK_PREFER_GPU_FALSE);
	} else if (loader_codec_route_is_explicit_cpu(p_compression_format, ds_ctx)) {
		note_fallback(DSContext::LOADER_FALLBACK_CODEC_ROUTE_CPU);
	} else if (loader_codec_route_is_default_zstd_tier2(p_compression_format, ds_ctx)) {
		note_fallback(DSContext::LOADER_FALLBACK_ZSTD_TIER2_CPU);
	} else if (!p_is_v2) {
		note_fallback(DSContext::LOADER_FALLBACK_LEGACY_V1);
	} else if (p_use_sub_threads) {
		note_fallback(DSContext::LOADER_FALLBACK_SUB_THREADS);
	} else if (!rs || !rs->is_on_render_thread()) {
		UtilityFunctions::print_verbose("DSResourceFormatLoader: GPU decompression unavailable off render thread for '" + p_cache_key + "' (thread affinity fallback); using CPU memory decompression.");
		// With the default thread model the main thread *is* the render thread, so
		// an off-render call from the main thread means the Separate model.
		note_fallback(Thread::is_main_thread() ? DSContext::LOADER_FALLBACK_SEPARATE_THREAD : DSContext::LOADER_FALLBACK_WORKER_THREAD);
	} else if (rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
		String driver_name = rs->get_current_rendering_driver_name();
		UtilityFunctions::print_verbose("DSResourceFormatLoader: GPU decompression requires D3D12 driver for '" + p_cache_key + "' (current: '" + driver_name + "'); using CPU memory decompression.");
		note_fallback(DSContext::LOADER_FALLBACK_NO_D3D12);
	} else if (!rd) {
		UtilityFunctions::print_verbose("DSResourceFormatLoader: GPU decompression unavailable (no RenderingDevice) for '" + p_cache_key + "'; using CPU memory decompression.");
		note_fallback(DSContext::LOADER_FALLBACK_NO_RENDERING_DEVICE);
	} else if (p_mip_count == 0) {
		UtilityFunctions::print_verbose("DSResourceFormatLoader: GPU decompression requires at least one mip for '" + p_cache_key + "'; using CPU memory decompression.");
		note_fallback(DSContext::LOADER_FALLBACK_NO_MIPS);
	} else if (!gpu_codec_ok) {
		note_fallback(is_zstd ? DSContext::LOADER_FALLBACK_ZSTD_GPU_UNAVAILABLE : DSContext::LOADER_FALLBACK_GPU_FAILED);
	} else {
		can_attempt_gpu = gpu_codec_active && route_allows_gpu;
	}

	if (can_attempt_gpu) {
		Ref<RDTextureFormat> rd_fmt = dsgd_texture_pipeline::build_gpu_destination_texture_format(
				p_width, p_height, p_pixel_format, p_mip_count);

		Ref<RDTextureView> rd_view;
		rd_view.instantiate();

		RID tex_rid = rd->texture_create(rd_fmt, rd_view, TypedArray<PackedByteArray>());
		if (tex_rid.is_valid()) {
			uint64_t native_format = rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, tex_rid, 0);
			if (native_format != 0) {
				// Sync _load path: explicit from_stream=false so the batch manager's
				// stream flush can never steal a sync request. One batch, one flush,
				// even when a chunked payload becomes several requests.
				dsgd_texture_pipeline::GpuUploadPlanInput plan_input;
				plan_input.file_path = &p_file_path;
				plan_input.debug_label = &p_cache_key;
				plan_input.width = p_width;
				plan_input.height = p_height;
				plan_input.pixel_format = p_pixel_format;
				plan_input.mip_count = p_mip_count;
				plan_input.compression_format = static_cast<uint8_t>(p_compression_format);
				plan_input.data_offset = p_offset;
				plan_input.compressed_size = p_compressed_size;
				plan_input.original_size = p_original_size;
				plan_input.chunked = p_chunked;
				plan_input.mip_offsets = &p_mip_offsets;
				plan_input.mip_sizes = &p_mip_sizes;
				plan_input.mip_uncompressed_sizes = &p_mip_uncompressed_sizes;
				plan_input.mip_row_pitches = &p_mip_row_pitches;
				plan_input.mip_chunk_counts = &p_mip_chunk_counts;
				plan_input.chunk_offsets = &p_chunk_offsets;
				plan_input.chunk_compressed_sizes = &p_chunk_compressed_sizes;
				plan_input.chunk_uncompressed_sizes = &p_chunk_uncompressed_sizes;
				if (is_gdeflate) {
					String preval_error;
					plan_input.gdeflate_prevalidated = dsgd_texture_pipeline::prevalidate_gdeflate_upload_streams(plan_input, preval_error);
				}
				if (is_zstd) {
					String preval_error;
					plan_input.zstd_prevalidated = dsgd_texture_pipeline::prevalidate_zstd_upload_streams(plan_input, preval_error);
				}

				Vector<Ref<DSRequest>> uploads;
				const bool chunk_layout_ok = dsgd_texture_pipeline::build_gpu_upload_requests(
						plan_input, tex_rid, native_format, uploads);

				const uint32_t queue_capacity = ds_ctx->get_queue_capacity();
				if (!chunk_layout_ok) {
					UtilityFunctions::push_warning("DSResourceFormatLoader: chunk table does not describe a contiguous mip for ", p_cache_key, "; using CPU decompression.");
					note_fallback(DSContext::LOADER_FALLBACK_CHUNK_LAYOUT);
					uploads.clear();
				} else if (uploads.size() > static_cast<int>(queue_capacity > 2 ? queue_capacity - 2 : 1)) {
					UtilityFunctions::push_warning("DSResourceFormatLoader: ", uploads.size(), " requests exceed the queue budget (", queue_capacity, " operations, at most ", (queue_capacity > 2 ? queue_capacity - 2 : 1), " requests) for ", p_cache_key, "; using CPU decompression (raise chunk_size_kb or queue_capacity).");
					note_fallback(DSContext::LOADER_FALLBACK_QUEUE_BUDGET);
					uploads.clear();
				}

				bool all_completed = uploads.size() > 0;
				for (int i = 0; i < uploads.size() && all_completed; ++i) {
					if (!ds_ctx->enqueue_request(uploads[i], false)) {
						all_completed = false;
					}
				}
				if (all_completed) {
					ds_ctx->flush_batch();
					for (int i = 0; i < uploads.size(); ++i) {
						if (uploads[i]->get_status() != DSRequest::STATUS_COMPLETED) {
							all_completed = false;
							break;
						}
					}
				} else if (uploads.size() > 0) {
					// Some requests may already be staged; drain them before the
					// RID can be freed by the CPU fallback below.
					ds_ctx->flush_batch();
				}
				if (all_completed) {
					Ref<Texture2DRD> tex_rd;
					tex_rd.instantiate();
					tex_rd->set_texture_rd_rid(tex_rid);
					if (needs_size_override) {
						// The device texture is the aligned storage footprint.
						// The override targets the RS wrapper (Texture2DRD
						// reports its own storage-member size; the engine
						// exposes no setter for it, so get_width() on this
						// path reports storage dims — CPU/ImageTexture loads
						// have full parity via set_size_override, which users
						// opt into with compatibility/as_image_texture).
						// Runs on the render thread here, so the wrap above
						// already executed and get_rid() is the wrapper.
						UtilityFunctions::print_verbose("DSResourceFormatLoader: NPOT payload on the GPU path reports padded storage dims (", p_width, "x", p_height, "); enable compatibility/as_image_texture for authoring dims.");
						RID wrapper_rid = tex_rd->get_rid();
						if (wrapper_rid.is_valid()) {
							rs->texture_set_size_override(wrapper_rid, static_cast<int32_t>(logical_width), static_cast<int32_t>(logical_height));
						}
					}
					// Adopt-or-own, decided exactly once and HERE: the cache
					// takes the RID when it accepts the texture; otherwise the
					// texture carries a DSTextureOwner that releases the RID
					// when its last Ref drops. Either way this function never
					// frees a live texture's device RID, and uncached loads
					// (CACHE_MODE_IGNORE, disabled cache) keep the GPU path
					// instead of paying CPU decompression.
					const String alias = (!p_original_cache_key.is_empty() && p_original_cache_key != p_cache_key) ? p_original_cache_key : String();
					// Re-fetch rather than trusting an earlier pointer: a
					// singleton replacement (shutdown-only window) must not
					// leave this store on a stale instance. The CPU path below
					// re-fetches for the same reason.
					DSTextureCache *store_cache = DSTextureCache::get_singleton();
					if (store_cache == nullptr || !store_cache->store(p_cache_key, tex_rd, p_cache_mode, alias, false, p_original_size)) {
						DSTextureOwner::attach(tex_rd, tex_rid);
					}
					result_texture = tex_rd;
					ownership_transferred = true;
					if (ds_ctx != nullptr) {
						ds_ctx->note_loader_gpu_load(p_cache_key, p_original_cache_key, p_cache_mode,
								prewarmed_at_entry, pending_at_entry, false);
					}
				} else {
					String failure_reason = uploads.size() == 0 ? String("no request was staged") : String();
					for (int i = 0; i < uploads.size() && failure_reason.is_empty(); ++i) {
						if (uploads[i].is_valid() && uploads[i]->get_status() == DSRequest::STATUS_FAILED) {
							failure_reason = uploads[i]->get_error_message();
						}
					}
					if (failure_reason.is_empty()) {
						for (int i = 0; i < uploads.size(); ++i) {
							if (uploads[i].is_valid()) {
								failure_reason = "request " + String::num_int64(i) + " in status " +
										String::num_int64(static_cast<int64_t>(uploads[i]->get_status()));
								break;
							}
						}
					}
					log_gpu_load_fallback(p_cache_key, failure_reason);
					note_fallback(DSContext::LOADER_FALLBACK_GPU_FAILED);
				}
			} else {
				UtilityFunctions::push_warning("DSResourceFormatLoader: Could not retrieve the native texture format for ", p_cache_key, "; falling back to CPU decompression.");
				note_fallback(DSContext::LOADER_FALLBACK_GPU_FAILED);
			}

			if (result_texture.is_null()) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
				debug_last_failed_gpu_rid = tex_rid;
				debug_last_failed_gpu_rid_in_flight = ds_ctx != nullptr && ds_ctx->is_resource_in_flight(tex_rid);
#endif
				// Never free a failed upload's device texture inline. Both hazardous
				// shapes of this branch - a synchronous flush that timed out (the slot
				// moved to zombie_slots, hardware still draining) and one that never
				// submitted (the slot still holds the staged requests) - leave the RID
				// owned by the backend. release_owned_rid() re-tests in-flight, frees
				// inline on the render thread when the answer is no, and otherwise
				// defers to the evict queue that drains once the fence retires - the
				// same discipline DSTextureOwner and the preloader's cancelled-prewarm
				// path already apply.
				DSTextureCache::release_owned_rid(tex_rid);
			}
		}
	}

	if (result_texture.is_null()) {
		uint32_t mip_count = p_mip_count;
		auto submit_memory_requests = [&](const Vector<Ref<DSRequest>> &p_requests) -> bool {
			if (p_requests.size() == 0) {
				return true;
			}
			if (p_use_sub_threads) {
				Error err = ds_ctx->flush_batch_async();
				if (err != OK) {
					return false;
				}
				return wait_for_async_requests_bounded(ds_ctx, p_requests);
			}
			ds_ctx->flush_batch();
			return true;
		};

		PackedByteArray natural_texture_data;
		if (p_is_v2 && p_chunked && p_mip_offsets.size() >= static_cast<int64_t>(mip_count) &&
				p_mip_sizes.size() >= static_cast<int64_t>(mip_count)) {
			std::vector<DSTexMipLayout> chunk_mip_layouts(mip_count);
			std::vector<int64_t> chunk_mip_natural_offsets(mip_count);
			uint64_t total_natural_size = 0;
			bool layouts_ok = true;
			{
				uint32_t layout_w = p_width;
				uint32_t layout_h = p_height;
				for (uint32_t i = 0; i < mip_count; ++i) {
					const DSTexMipLayout layout = DSTex::get_mip_layout(layout_w, layout_h, img_fmt);
					if (layout.row_pitch == 0 || layout.source_row_bytes == 0 || layout.source_size == 0 ||
							layout.row_count == 0 || layout.footprint_size == 0 ||
							layout.source_size > DSTEX_MAX_TOTAL_BYTES ||
							total_natural_size > DSTEX_MAX_TOTAL_BYTES - layout.source_size) {
						layouts_ok = false;
						break;
					}
					chunk_mip_layouts[i] = layout;
					chunk_mip_natural_offsets[i] = static_cast<int64_t>(total_natural_size);
					total_natural_size += layout.source_size;
					layout_w = std::max<uint32_t>(1, layout_w / 2);
					layout_h = std::max<uint32_t>(1, layout_h / 2);
				}
			}

			struct ChunkRequestPlan {
				uint32_t mip = 0;
				uint64_t offset = 0;
				uint32_t compressed_size = 0;
				uint32_t uncompressed_size = 0;
				uint64_t row_offset = 0;
			};
			std::vector<ChunkRequestPlan> chunk_plans;
			std::vector<int> mip_request_first(mip_count, -1);
			std::vector<int> mip_request_count(mip_count, 0);
			bool chunk_plan_ok = layouts_ok &&
					p_mip_uncompressed_sizes.size() >= static_cast<int64_t>(mip_count) &&
					p_mip_row_pitches.size() >= static_cast<int64_t>(mip_count) &&
					p_mip_chunk_counts.size() >= static_cast<int64_t>(mip_count) &&
					p_chunk_offsets.size() == p_chunk_compressed_sizes.size() &&
					p_chunk_offsets.size() == p_chunk_uncompressed_sizes.size();
			int64_t chunk_cursor = 0;
			if (chunk_plan_ok) {
				for (uint32_t i = 0; i < mip_count && chunk_plan_ok; ++i) {
					const DSTexMipLayout &layout = chunk_mip_layouts[i];
					const int32_t count = p_mip_chunk_counts[i];
					const int32_t expected_footprint = p_mip_uncompressed_sizes[i];
					const int32_t pitch = p_mip_row_pitches[i];
					if (count < 1 || count > static_cast<int32_t>(DSTEX_MAX_CHUNKS_PER_MIP) ||
							expected_footprint <= 0 ||
							static_cast<uint64_t>(expected_footprint) != layout.footprint_size ||
							pitch <= 0 || static_cast<uint32_t>(pitch) != layout.row_pitch) {
						chunk_plan_ok = false;
						break;
					}
					const int first = static_cast<int>(chunk_plans.size());
					if (count == 1) {
						if (p_mip_offsets[i] < 0 || p_mip_sizes[i] <= 0) {
							chunk_plan_ok = false;
							break;
						}
						const uint64_t offset = static_cast<uint64_t>(p_mip_offsets[i]);
						const uint32_t compressed_size = static_cast<uint32_t>(p_mip_sizes[i]);
						if (is_none && compressed_size != static_cast<uint32_t>(expected_footprint)) {
							chunk_plan_ok = false;
							break;
						}
						if (offset > UINT64_MAX - compressed_size) {
							chunk_plan_ok = false;
							break;
						}
						chunk_plans.push_back({ i, offset, compressed_size,
								static_cast<uint32_t>(expected_footprint), 0 });
						mip_request_first[i] = first;
						mip_request_count[i] = 1;
						continue;
					}
					if (chunk_cursor > p_chunk_offsets.size() - static_cast<int64_t>(count)) {
						chunk_plan_ok = false;
						break;
					}
					uint64_t rows = 0;
					uint64_t uncompressed_sum = 0;
					for (int32_t c = 0; c < count; ++c, ++chunk_cursor) {
						const int64_t raw_offset = p_chunk_offsets[chunk_cursor];
						const int32_t raw_compressed = p_chunk_compressed_sizes[chunk_cursor];
						const int32_t raw_uncompressed = p_chunk_uncompressed_sizes[chunk_cursor];
						if (raw_offset < 0 || raw_compressed <= 0 || raw_uncompressed <= 0) {
							chunk_plan_ok = false;
							break;
						}
						const uint64_t uncompressed = static_cast<uint64_t>(raw_uncompressed);
						if (uncompressed % static_cast<uint64_t>(pitch) != 0) {
							chunk_plan_ok = false;
							break;
						}
						const uint64_t chunk_rows = uncompressed / static_cast<uint64_t>(pitch);
						if (chunk_rows == 0 || rows > layout.row_count ||
								chunk_rows > layout.row_count - rows) {
							chunk_plan_ok = false;
							break;
						}
						if (uncompressed_sum > layout.footprint_size ||
								uncompressed > layout.footprint_size - uncompressed_sum) {
							chunk_plan_ok = false;
							break;
						}
						const uint32_t compressed_size = static_cast<uint32_t>(raw_compressed);
						if (is_none && compressed_size != static_cast<uint32_t>(uncompressed)) {
							chunk_plan_ok = false;
							break;
						}
						const uint64_t offset = static_cast<uint64_t>(raw_offset);
						if (offset > UINT64_MAX - compressed_size) {
							chunk_plan_ok = false;
							break;
						}
						chunk_plans.push_back({ i, offset, compressed_size,
								static_cast<uint32_t>(uncompressed), rows });
						rows += chunk_rows;
						uncompressed_sum += uncompressed;
					}
					if (!chunk_plan_ok) {
						break;
					}
					if (rows != layout.row_count || uncompressed_sum != layout.footprint_size) {
						chunk_plan_ok = false;
						break;
					}
					mip_request_first[i] = first;
					mip_request_count[i] = count;
				}
				if (chunk_plan_ok && chunk_cursor != p_chunk_offsets.size()) {
					chunk_plan_ok = false;
				}
			}

			if (!chunk_plan_ok) {
				UtilityFunctions::push_error("DSResourceFormatLoader: Invalid chunked payload table for '", p_cache_key, "'.");
			} else {
				bool chunk_ds_eligible = is_physical_source && ds_ctx != nullptr &&
						ds_ctx->is_initialized() &&
						(!is_zstd || ds_ctx->is_zstd_request_path_allowed());
				if (chunk_ds_eligible && p_use_sub_threads && ds_ctx != nullptr) {
					if (!ds_ctx->is_batch_complete() || ds_ctx->has_stream_pending()) {
						chunk_ds_eligible = false;
					}
				}
				size_t chunk_wave_budget = 0;
				if (chunk_ds_eligible && ds_ctx != nullptr) {
					const uint16_t queue_capacity = ds_ctx->get_queue_capacity();
					const size_t capacity_budget = queue_capacity > 2
							? static_cast<size_t>(queue_capacity) - 2u : 0u;
					chunk_wave_budget = std::min<size_t>(capacity_budget,
							dsgd_budget::per_flush_request_budget(queue_capacity, false));
					if (chunk_wave_budget == 0) {
						chunk_ds_eligible = false;
					}
				}

				Vector<Ref<DSRequest>> chunk_requests;
				bool chunk_ds_submitted = false;
				if (chunk_ds_eligible && ds_ctx != nullptr) {
					const uint64_t load_tag = alloc_loader_load_tag();
					chunk_requests.resize(static_cast<int64_t>(chunk_plans.size()));
					for (size_t pi = 0; pi < chunk_plans.size(); ++pi) {
						const ChunkRequestPlan &plan = chunk_plans[pi];
						Ref<DSRequest> req;
						req.instantiate();
						req->set_file_path(p_file_path);
						req->set_offset(plan.offset);
						req->set_size(plan.compressed_size);
						req->set_uncompressed_size(plan.uncompressed_size);
						req->set_compression_format(dsgd_texture_pipeline::ds_compression_to_request_format(
								static_cast<DSCompressionFormat>(p_compression_format)));
						req->set_cancellation_tag(load_tag);
						// FallbackBackend workers allocate and resize the
						// destination in parallel; no serial loader pre-resize.
						chunk_requests.write[static_cast<int>(pi)] = req;
					}
					bool all_submitted = true;
					for (size_t wave_start = 0; wave_start < chunk_plans.size(); wave_start += chunk_wave_budget) {
						const size_t wave_count = std::min(chunk_wave_budget, chunk_plans.size() - wave_start);
						Vector<Ref<DSRequest>> wave_requests;
						wave_requests.resize(static_cast<int64_t>(wave_count));
						bool wave_enqueued = true;
						for (size_t wi = 0; wi < wave_count; ++wi) {
							const size_t pi = wave_start + wi;
							Ref<DSRequest> req = chunk_requests[static_cast<int>(pi)];
							if (ds_ctx->enqueue_request(req, false)) {
								wave_requests.write[static_cast<int>(wi)] = req;
							} else {
								wave_enqueued = false;
								ds_ctx->cancel_requests_with_tag(load_tag);
								UtilityFunctions::push_warning("DSResourceFormatLoader: Chunked DirectStorage enqueue failed at request ",
										static_cast<int64_t>(pi), " for ", p_cache_key, "; using CPU decompression fallback.");
								break;
							}
						}
						if (!wave_enqueued) {
							all_submitted = false;
							break;
						}
						if (!submit_loader_memory_wave(ds_ctx, wave_requests, load_tag, p_use_sub_threads,
									p_cache_key, "chunked")) {
							all_submitted = false;
							break;
						}
					}
					chunk_ds_submitted = all_submitted;
				}

				Ref<GDeflateDecompressor> chunk_gdeflate_decompressor;
				struct ChunkZstdCtxGuard {
					zstd_codec::DecodeContext *ctx = nullptr;
					~ChunkZstdCtxGuard() {
						if (ctx != nullptr) {
							zstd_codec::free_decode_context(ctx);
						}
					}
				} chunk_zstd_ctx_guard;
				PackedByteArray chunk_decode_scratch;
				auto decode_chunked_payload = [&](const PackedByteArray &p_compressed, uint32_t p_expected,
						PackedByteArray &r_owned, const uint8_t *&r_data) -> bool {
					if (p_expected == 0 || p_expected > DSTEX_MAX_TOTAL_BYTES) {
						return false;
					}
					if (is_gdeflate) {
						if (chunk_gdeflate_decompressor.is_null()) {
							chunk_gdeflate_decompressor.instantiate();
						}
						r_owned = chunk_gdeflate_decompressor->decompress(
								p_compressed, static_cast<int>(p_expected));
						if (r_owned.size() != static_cast<int64_t>(p_expected)) {
							return false;
						}
						r_data = r_owned.ptr();
						return true;
					}
					if (is_zstd) {
						if (chunk_zstd_ctx_guard.ctx == nullptr) {
							chunk_zstd_ctx_guard.ctx = zstd_codec::create_decode_context();
						}
						if (chunk_decode_scratch.size() < static_cast<int64_t>(p_expected)) {
							chunk_decode_scratch.resize(static_cast<int64_t>(p_expected));
						}
						const Error err = zstd_codec::decompress(chunk_zstd_ctx_guard.ctx,
								p_compressed.ptr(), static_cast<size_t>(p_compressed.size()),
								chunk_decode_scratch.ptrw(),
								static_cast<size_t>(chunk_decode_scratch.size()),
								static_cast<uint64_t>(p_expected), nullptr);
						if (err != OK) {
							return false;
						}
						r_data = chunk_decode_scratch.ptr();
						return true;
					}
					if (p_compressed.size() != static_cast<int64_t>(p_expected)) {
						return false;
					}
					r_data = p_compressed.ptr();
					return true;
				};
				Ref<FileAccess> chunk_file;
				PackedByteArray chunk_compressed_buf;
				auto read_chunked_file_range = [&](uint64_t p_offset, uint32_t p_size,
						PackedByteArray &r_out) -> bool {
					if (chunk_file.is_null()) {
						chunk_file = FileAccess::open(p_file_path, FileAccess::READ);
					}
					if (chunk_file.is_null() || !chunk_file->is_open()) {
						return false;
					}
					chunk_file->seek(p_offset);
					r_out = chunk_file->get_buffer(static_cast<int64_t>(p_size));
					return r_out.size() == static_cast<int64_t>(p_size);
				};

				natural_texture_data.resize(static_cast<int64_t>(total_natural_size));
				bool all_mips_ok = true;
				for (uint32_t i = 0; i < mip_count && all_mips_ok; ++i) {
					const DSTexMipLayout &layout = chunk_mip_layouts[i];
					uint8_t *mip_dst = natural_texture_data.ptrw() + chunk_mip_natural_offsets[i];
					const int first = mip_request_first[i];
					const int req_count = mip_request_count[i];
					auto copy_chunk_rows = [&](const uint8_t *p_src, uint64_t p_row_offset, uint64_t p_rows) {
						for (uint64_t r = 0; r < p_rows; ++r) {
							memcpy(mip_dst + (p_row_offset + r) * layout.source_row_bytes,
									p_src + r * layout.row_pitch,
									static_cast<size_t>(layout.source_row_bytes));
						}
					};
					bool mip_ok = false;
					bool use_ds_buffers = chunk_ds_submitted;
					if (use_ds_buffers) {
						for (int r = 0; r < req_count; ++r) {
							const Ref<DSRequest> &req = chunk_requests[first + r];
							if (req.is_null() || req->get_status() != DSRequest::STATUS_COMPLETED) {
								use_ds_buffers = false;
								break;
							}
						}
					}
					if (use_ds_buffers) {
						bool copies_ok = true;
						for (int r = 0; r < req_count && copies_ok; ++r) {
							const ChunkRequestPlan &plan = chunk_plans[first + r];
							const PackedByteArray data = chunk_requests[first + r]->get_destination_buffer();
							if (data.size() != static_cast<int64_t>(plan.uncompressed_size)) {
								copies_ok = false;
								break;
							}
							const uint64_t rows = static_cast<uint64_t>(plan.uncompressed_size) /
									static_cast<uint64_t>(layout.row_pitch);
							if (plan.row_offset > layout.row_count ||
									rows > layout.row_count - plan.row_offset) {
								copies_ok = false;
								break;
							}
							copy_chunk_rows(data.ptr(), plan.row_offset, rows);
						}
						if (copies_ok) {
							mip_ok = true;
						}
					}
					if (!mip_ok) {
						bool fallback_ok = true;
						for (int r = 0; r < req_count && fallback_ok; ++r) {
							const ChunkRequestPlan &plan = chunk_plans[first + r];
							if (!read_chunked_file_range(plan.offset, plan.compressed_size,
										chunk_compressed_buf)) {
								fallback_ok = false;
								break;
							}
							PackedByteArray owned_decoded;
							const uint8_t *decoded_ptr = nullptr;
							if (!decode_chunked_payload(chunk_compressed_buf, plan.uncompressed_size,
										owned_decoded, decoded_ptr)) {
								fallback_ok = false;
								break;
							}
							const uint64_t rows = static_cast<uint64_t>(plan.uncompressed_size) /
									static_cast<uint64_t>(layout.row_pitch);
							if (plan.row_offset > layout.row_count ||
									rows > layout.row_count - plan.row_offset) {
								fallback_ok = false;
								break;
							}
							copy_chunk_rows(decoded_ptr, plan.row_offset, rows);
						}
						mip_ok = fallback_ok;
					}
					if (!mip_ok) {
						UtilityFunctions::push_error("DSResourceFormatLoader: Failed to decompress mip ", i,
								" for ", p_cache_key);
						all_mips_ok = false;
						break;
					}
				}

				if (all_mips_ok && natural_texture_data.size() > 0) {
					bool use_mipmaps = mip_count > 1;
					PackedByteArray image_data;
					const uint32_t full_chain =
							dsgd_texture_pipeline::full_mip_chain_count(p_width, p_height);
					if (use_mipmaps && mip_count < full_chain) {
						const DSTexMipLayout base_layout = DSTex::get_mip_layout(p_width, p_height, img_fmt);
						const int64_t base_size = static_cast<int64_t>(base_layout.source_size);
						if (base_size > 0 && natural_texture_data.size() >= base_size) {
							image_data.resize(base_size);
							memcpy(image_data.ptrw(), natural_texture_data.ptr(),
									static_cast<size_t>(base_size));
							use_mipmaps = false;
							UtilityFunctions::push_warning("DSResourceFormatLoader: Partial mip chain (",
									mip_count, " of ", full_chain, ") for '", p_cache_key,
									"'; using base mip without mipmaps.");
						} else {
							UtilityFunctions::push_error("DSResourceFormatLoader: Partial mip chain with bad base size for '",
									p_cache_key, "' (mips=", mip_count, ", full=", full_chain, ").");
						}
					} else {
						image_data = natural_texture_data;
					}
					Ref<Image> image;
					if (image_data.size() > 0) {
						image = Image::create_from_data(p_width, p_height, use_mipmaps,
								static_cast<Image::Format>(img_fmt), image_data);
					}
					if (image.is_valid() && !image->is_empty()) {
						Ref<ImageTexture> img_tex = dsgd_texture_pipeline::create_image_texture_safe(image);
						if (needs_size_override && img_tex.is_valid()) {
							img_tex->set_size_override(Vector2i(static_cast<int32_t>(logical_width),
									static_cast<int32_t>(logical_height)));
						}
						result_texture = img_tex;
					}
				}
			}
		} else if (p_is_v2 && p_mip_offsets.size() >= static_cast<int64_t>(mip_count) && p_mip_sizes.size() >= static_cast<int64_t>(mip_count)) {
			// Decompress each non-chunked mip independently and unpad from
			// 256-byte pitch footprint to natural image data. Chunked v2 payloads
			// are handled by the branch above.
			// Zstd memory requests must also pass the shared Win32 Zstd gate: when
			// use_gpu_zstd_decompression is false or tier < 2, submit no Zstd request
			// and decode locally with libzstd instead.
			bool ds_usable = is_physical_source && ds_ctx && ds_ctx->is_initialized() &&
					(!is_zstd || ds_ctx->is_zstd_request_path_allowed());
			if (p_use_sub_threads && ds_usable) {
				if (!ds_ctx->is_batch_complete() || ds_ctx->has_stream_pending()) {
					ds_usable = false;
				}
			}
			Vector<Ref<DSRequest>> mip_requests;
			if (ds_usable) {
				// Validate every mip frame once before stamping requests; archive
				// header validation bits are not an integrity proof, so the stamp
				// records runtime validation of this payload instead.
				bool zstd_mips_prevalidated = false;
				if (is_zstd) {
					Ref<FileAccess> zstd_validation_file = FileAccess::open(p_file_path, FileAccess::READ);
					zstd_mips_prevalidated = zstd_validation_file.is_valid() && zstd_validation_file->is_open();
					for (uint32_t i = 0; zstd_mips_prevalidated && i < mip_count; ++i) {
						const int64_t stream_offset = p_mip_offsets[i];
						const int64_t stream_size = p_mip_sizes[i];
						const int64_t stream_uncomp = i < p_mip_uncompressed_sizes.size()
								? static_cast<int64_t>(static_cast<uint32_t>(p_mip_uncompressed_sizes[i])) : 0;
						String frame_error;
						if (stream_offset < 0 || stream_size <= 0 || stream_uncomp <= 0 ||
								zstd_codec::validate_file_frame(zstd_validation_file,
										static_cast<uint64_t>(stream_offset), static_cast<uint64_t>(stream_size),
										static_cast<uint64_t>(stream_uncomp), &frame_error) != OK) {
							zstd_mips_prevalidated = false;
						}
					}
				}
				mip_requests.resize(mip_count);
				Vector<Ref<DSRequest>> queued_requests;
				for (uint32_t i = 0; i < mip_count; ++i) {
					Ref<DSRequest> req;
					req.instantiate();
					req->set_file_path(p_file_path);
					req->set_offset(static_cast<uint64_t>(p_mip_offsets[i]));
					req->set_size(static_cast<uint32_t>(p_mip_sizes[i]));
					uint32_t uncomp_size = (p_mip_uncompressed_sizes.size() > static_cast<int64_t>(i)) ? static_cast<uint32_t>(p_mip_uncompressed_sizes[i]) : 0;
					req->set_uncompressed_size(uncomp_size);
					req->set_compression_format(dsgd_texture_pipeline::ds_compression_to_request_format(
							static_cast<DSCompressionFormat>(p_compression_format)));
					if (zstd_mips_prevalidated && is_zstd) {
						req->set_zstd_stream_prevalidated(p_file_path, req->get_offset(),
								req->get_size(), req->get_uncompressed_size());
					}
					req->get_destination_buffer_ref().resize(static_cast<int64_t>(uncomp_size));
					// Sync path: from_stream=false; stream queue untouched.
					if (ds_ctx->enqueue_request(req, false)) {
						mip_requests.write[i] = req;
						queued_requests.push_back(req);
					}
				}
				if (!submit_memory_requests(queued_requests) && p_use_sub_threads) {
					UtilityFunctions::push_warning("DSResourceFormatLoader: Asynchronous DirectStorage memory load timed out for ", p_cache_key, "; using CPU decompression fallback.");
				}
			}

			Ref<GDeflateDecompressor> gdeflate_decompressor;
			gdeflate_decompressor.instantiate();
			// One Zstd context per load, reused across mips and chunks and freed
			// on every return path by the guard's destructor.
			struct ZstdCtxGuard {
				zstd_codec::DecodeContext *ctx = nullptr;
				~ZstdCtxGuard() {
					if (ctx != nullptr) {
						zstd_codec::free_decode_context(ctx);
					}
				}
			} zstd_ctx_guard;
			auto decode_payload = [&](const PackedByteArray &p_compressed, int64_t p_expected) -> PackedByteArray {
				if (p_expected <= 0 || p_expected > DSTEX_MAX_TOTAL_BYTES) {
					return PackedByteArray();
				}
				if (is_gdeflate) {
					return gdeflate_decompressor->decompress(p_compressed, static_cast<int>(p_expected));
				}
				if (is_zstd) {
					if (zstd_ctx_guard.ctx == nullptr) {
						zstd_ctx_guard.ctx = zstd_codec::create_decode_context();
					}
					PackedByteArray out;
					out.resize(static_cast<int64_t>(p_expected));
					const Error err = zstd_codec::decompress(zstd_ctx_guard.ctx, p_compressed.ptr(),
							static_cast<size_t>(p_compressed.size()), out.ptrw(), static_cast<size_t>(out.size()),
							static_cast<uint64_t>(p_expected), nullptr);
					return err == OK ? out : PackedByteArray();
				}
				return p_compressed.size() == p_expected ? p_compressed : PackedByteArray();
			};
			Ref<FileAccess> file;
			uint32_t cur_w = p_width;
			uint32_t cur_h = p_height;
			bool all_mips_ok = true;

			for (uint32_t i = 0; i < mip_count; ++i) {
				PackedByteArray mip_decompressed;
				uint32_t expected_footprint_size = (p_mip_uncompressed_sizes.size() > static_cast<int64_t>(i)) ? static_cast<uint32_t>(p_mip_uncompressed_sizes[i]) : 0;

				if (mip_requests.size() > static_cast<int>(i) && mip_requests[i].is_valid() && mip_requests[i]->get_status() == DSRequest::STATUS_COMPLETED) {
					mip_decompressed = mip_requests[i]->get_destination_buffer();
				}

				if (mip_decompressed.size() == 0) {
					if (file.is_null()) {
						file = FileAccess::open(p_file_path, FileAccess::READ);
					}
					if (file.is_valid() && file->is_open()) {
						file->seek(static_cast<uint64_t>(p_mip_offsets[i]));
						PackedByteArray compressed_mip = file->get_buffer(static_cast<int64_t>(p_mip_sizes[i]));
						if (compressed_mip.size() == static_cast<int64_t>(p_mip_sizes[i])) {
							mip_decompressed = decode_payload(compressed_mip, static_cast<int64_t>(expected_footprint_size));
						}
					}
				}

				if (mip_decompressed.size() == 0) {
					UtilityFunctions::push_error("DSResourceFormatLoader: Failed to decompress mip ", i, " for ", p_cache_key);
					all_mips_ok = false;
					break;
				}

				DSTexMipLayout layout = DSTex::get_mip_layout(cur_w, cur_h, img_fmt);
				if (layout.row_pitch > 0 && layout.source_row_bytes > 0 && mip_decompressed.size() == static_cast<int64_t>(layout.footprint_size)) {
					int64_t natural_mip_size = static_cast<int64_t>(layout.source_size);
					int64_t current_total_size = natural_texture_data.size();
					natural_texture_data.resize(current_total_size + natural_mip_size);
					uint8_t *dst_ptr = natural_texture_data.ptrw() + current_total_size;
					const uint8_t *src_ptr = mip_decompressed.ptr();
					for (uint64_t r = 0; r < layout.row_count; ++r) {
						memcpy(dst_ptr + r * layout.source_row_bytes, src_ptr + r * layout.row_pitch, static_cast<size_t>(layout.source_row_bytes));
					}
				} else {
					natural_texture_data.append_array(mip_decompressed);
				}

				cur_w = std::max<uint32_t>(1, cur_w / 2);
				cur_h = std::max<uint32_t>(1, cur_h / 2);
			}

			if (all_mips_ok && natural_texture_data.size() > 0) {
				// Graceful Base Fallback: use_mipmaps=true demands the full chain.
				// Partial chains slice mip 0 and build without mipmaps + warning.
				bool use_mipmaps = mip_count > 1;
				PackedByteArray image_data;
				const uint32_t full_chain = dsgd_texture_pipeline::full_mip_chain_count(p_width, p_height);
				if (use_mipmaps && mip_count < full_chain) {
					const DSTexMipLayout base_layout = DSTex::get_mip_layout(p_width, p_height, img_fmt);
					const int64_t base_size = static_cast<int64_t>(base_layout.source_size);
					if (base_size > 0 && natural_texture_data.size() >= base_size) {
						image_data.resize(base_size);
						memcpy(image_data.ptrw(), natural_texture_data.ptr(), static_cast<size_t>(base_size));
						use_mipmaps = false;
						UtilityFunctions::push_warning("DSResourceFormatLoader: Partial mip chain (", mip_count, " of ", full_chain, ") for '", p_cache_key, "'; using base mip without mipmaps.");
					} else {
						UtilityFunctions::push_error("DSResourceFormatLoader: Partial mip chain with bad base size for '", p_cache_key, "' (mips=", mip_count, ", full=", full_chain, ").");
					}
				} else {
					image_data = natural_texture_data;
				}
				Ref<Image> image;
				if (image_data.size() > 0) {
					image = Image::create_from_data(p_width, p_height, use_mipmaps, static_cast<Image::Format>(img_fmt), image_data);
				}
				if (image.is_valid() && !image->is_empty()) {
					Ref<ImageTexture> img_tex = dsgd_texture_pipeline::create_image_texture_safe(image);
					if (needs_size_override && img_tex.is_valid()) {
						// Engine-blessed path (mirrors CompressedTexture2D):
						// reports logical dims from get_width() and applies
						// the RS override for render-side size queries.
						img_tex->set_size_override(Vector2i(static_cast<int32_t>(logical_width), static_cast<int32_t>(logical_height)));
					}
					result_texture = img_tex;
				}
			}
		} else {
			// Legacy v1 path (single continuous stream, not footprint padded)
			PackedByteArray decompressed_data;
			bool ds_usable = is_physical_source && ds_ctx && ds_ctx->is_initialized();
			if (p_use_sub_threads && ds_usable) {
				if (!ds_ctx->is_batch_complete() || ds_ctx->has_stream_pending()) {
					ds_usable = false;
				}
			}
			if (ds_usable) {
				Ref<DSRequest> req;
				Vector<Ref<DSRequest>> queued_requests;
				req.instantiate();
				req->set_file_path(p_file_path);
				req->set_offset(p_offset);
				req->set_size(static_cast<uint32_t>(p_compressed_size));
				req->set_uncompressed_size(static_cast<uint32_t>(p_original_size));
				req->set_compression_format(DSRequest::COMPRESSION_GDEFLATE);
				req->get_destination_buffer_ref().resize(static_cast<int64_t>(p_original_size));

				// Sync path: from_stream=false; stream queue untouched.
				if (ds_ctx->enqueue_request(req, false)) {
					queued_requests.push_back(req);
					if (!submit_memory_requests(queued_requests) && p_use_sub_threads) {
						UtilityFunctions::push_warning("DSResourceFormatLoader: Asynchronous DirectStorage memory load timed out for ", p_cache_key, "; using CPU decompression fallback.");
					}
				}
				if (req->get_status() == DSRequest::STATUS_COMPLETED) {
					decompressed_data = req->get_destination_buffer();
				}
			}
			if (decompressed_data.size() == 0) {
				Ref<FileAccess> file = FileAccess::open(p_file_path, FileAccess::READ);
				if (file.is_valid() && file->is_open()) {
					file->seek(p_offset);
					PackedByteArray compressed = file->get_buffer(static_cast<int64_t>(p_compressed_size));
					if (compressed.size() == static_cast<int64_t>(p_compressed_size)) {
						Ref<GDeflateDecompressor> gdeflate_decompressor;
						gdeflate_decompressor.instantiate();
						decompressed_data = gdeflate_decompressor->decompress(compressed, static_cast<int>(p_original_size));
					}
				}
			}
			if (decompressed_data.size() > 0) {
				// Graceful Base Fallback (v1): partial chains slice mip 0, no mipmaps.
				bool use_mipmaps_v1 = mip_count > 1;
				PackedByteArray image_data_v1;
				const uint32_t full_chain_v1 = dsgd_texture_pipeline::full_mip_chain_count(p_width, p_height);
				if (use_mipmaps_v1 && mip_count < full_chain_v1) {
					const DSTexMipLayout base_layout_v1 = DSTex::get_mip_layout(p_width, p_height, img_fmt);
					const int64_t base_size_v1 = static_cast<int64_t>(base_layout_v1.source_size);
					if (base_size_v1 > 0 && decompressed_data.size() >= base_size_v1) {
						image_data_v1.resize(base_size_v1);
						memcpy(image_data_v1.ptrw(), decompressed_data.ptr(), static_cast<size_t>(base_size_v1));
						use_mipmaps_v1 = false;
						UtilityFunctions::push_warning("DSResourceFormatLoader: Partial mip chain (", mip_count, " of ", full_chain_v1, ") for '", p_cache_key, "'; using base mip without mipmaps.");
					} else {
						UtilityFunctions::push_error("DSResourceFormatLoader: Partial mip chain with bad base size for '", p_cache_key, "' (mips=", mip_count, ", full=", full_chain_v1, ").");
					}
				} else {
					image_data_v1 = decompressed_data;
				}
				Ref<Image> image;
				if (image_data_v1.size() > 0) {
					image = Image::create_from_data(p_width, p_height, use_mipmaps_v1, static_cast<Image::Format>(img_fmt), image_data_v1);
				}
				if (image.is_valid() && !image->is_empty()) {
					Ref<ImageTexture> img_tex_v1 = dsgd_texture_pipeline::create_image_texture_safe(image);
					if (needs_size_override && img_tex_v1.is_valid()) {
						img_tex_v1->set_size_override(Vector2i(static_cast<int32_t>(logical_width), static_cast<int32_t>(logical_height)));
					}
					result_texture = img_tex_v1;
				}
			}
		}
	}

	if (result_texture.is_valid()) {
		// GPU textures already carry an owner (cache entry or DSTextureOwner)
		// from the GPU branch. Only the CPU-built ImageTexture reaches here
		// without one; a refused store is harmless for it because its
		// RenderingServer RID frees itself when the Ref drops.
		if (!ownership_transferred &&
				(p_cache_mode == ResourceFormatLoader::CACHE_MODE_REUSE || p_cache_mode == ResourceFormatLoader::CACHE_MODE_REPLACE)) {
			DSTextureCache *cache = DSTextureCache::get_singleton();
			if (cache) {
				String alias = (!p_original_cache_key.is_empty() && p_original_cache_key != p_cache_key) ? p_original_cache_key : String();
				cache->store(p_cache_key, result_texture, p_cache_mode, alias, false, p_original_size);
			}
		}
		return result_texture;
	}

	UtilityFunctions::push_error("DSResourceFormatLoader: Failed to create GPU/Image texture for ", p_cache_key);
	return Variant();
}

Variant DSResourceFormatLoader::_load_layered_texture_payload(
		const String &p_file_path, uint64_t /*p_offset*/, uint64_t /*p_compressed_size*/,
		uint64_t /*p_original_size*/, uint32_t p_width, uint32_t p_height,
		uint32_t p_pixel_format, uint32_t p_array_layers, uint32_t p_mip_count,
		bool p_is_v2, const PackedInt64Array &p_mip_offsets,
		const PackedInt32Array &p_mip_sizes, const PackedInt32Array &p_mip_uncompressed_sizes,
		const PackedInt32Array &p_mip_row_pitches, const PackedInt32Array &p_mip_chunk_counts,
		const PackedInt64Array &p_chunk_offsets, const PackedInt32Array &p_chunk_compressed_sizes,
		const PackedInt32Array &p_chunk_uncompressed_sizes, bool p_chunked,
		const String &p_cache_key, const String &p_original_cache_key,
		int32_t p_cache_mode, bool p_use_sub_threads, int p_compression_format,
		bool p_as_image_texture, bool p_prewarmed_at_entry, bool p_pending_at_entry) const {
	const uint64_t subresources = static_cast<uint64_t>(p_mip_count) * p_array_layers;
	if (p_array_layers < 1 || p_array_layers > DSTEX_MAX_ARRAY_LAYERS ||
			p_mip_count == 0 || p_mip_count > DSTEX_MAX_MIP_COUNT ||
			subresources > DSTEX_MAX_SUBRESOURCES) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Invalid layered subresource table for '", p_cache_key, "'.");
		return Variant();
	}
	if (p_width == 0 || p_height == 0 || p_pixel_format >= RenderingDevice::DATA_FORMAT_MAX) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Invalid layered texture dimensions or format for '", p_cache_key, "'.");
		return Variant();
	}
	const int img_fmt = DSTex::rd_format_to_godot_format(p_pixel_format);
	if (img_fmt == Image::FORMAT_MAX || !DSTex::is_format_supported(img_fmt)) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Unsupported layered texture format for '", p_cache_key, "'.");
		return Variant();
	}
	if (p_mip_offsets.size() < static_cast<int64_t>(subresources) ||
			p_mip_sizes.size() < static_cast<int64_t>(subresources) ||
			p_mip_uncompressed_sizes.size() < static_cast<int64_t>(subresources) ||
			p_mip_row_pitches.size() < static_cast<int64_t>(subresources) ||
			p_mip_chunk_counts.size() < static_cast<int64_t>(subresources)) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Layered mip table is shorter than the subresource count for '", p_cache_key, "'.");
		return Variant();
	}
	uint64_t footprint_bytes = 0;
	for (int i = 0; i < p_mip_uncompressed_sizes.size(); ++i) {
		footprint_bytes += static_cast<uint64_t>(p_mip_uncompressed_sizes[i]);
	}
	const bool is_gdeflate = p_compression_format == static_cast<int>(DSCompressionFormat::GDEFLATE);
	const bool is_zstd = p_compression_format == static_cast<int>(DSCompressionFormat::ZSTD);
	if (!ds_compression_format_is_valid(static_cast<uint8_t>(p_compression_format))) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Unsupported layered payload codec ", p_compression_format, " for '", p_cache_key, "'.");
		return Variant();
	}

	DSContext *ds_ctx = DSContext::get_singleton();
	_maybe_initialize_context(ds_ctx);
	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
	const bool gpu_codec_active = loader_gpu_path_active(p_compression_format, ds_ctx);
	const int codec_route_decision = ds_ctx ? ds_ctx->resolve_codec_route_for_payload(p_compression_format, true) : DSContext::CODEC_ROUTE_DEFAULT;
	const bool gpu_active = gpu_codec_active && codec_route_decision != DSContext::CODEC_ROUTE_CPU;
	// Chunked layered chains are supported by build_gpu_upload_requests(); only
	// an explicit as_image_texture request forces the CPU ImageTexture path.
	// Godot's TextureLayeredRD rejects TEXTURE_TYPE_2D_ARRAY with one layer
	// (texture_rd.cpp: ERR_FAIL_COND(tf.array_layers <= 1)), and silently returns
	// a wrapper with no RID. One-slice atlases must take the CPU Texture2DArray
	// path instead, even though the container is explicitly a 2D_ARRAY.
	const bool gpu_codec_ok = loader_gpu_codec_allowed(p_compression_format, ds_ctx);
	const GpuSourceGate source_gate = _check_gpu_source(p_file_path, p_use_sub_threads);
	const bool can_attempt_gpu = gpu_active && ds_ctx->get_prefer_gpu() && p_is_v2 && p_array_layers > 1 && !p_as_image_texture &&
			source_gate.ok() && rd != nullptr && rs != nullptr && rs->is_on_render_thread() &&
			rs->get_current_rendering_driver_name().to_lower() == "d3d12" && gpu_codec_ok;

	if (can_attempt_gpu) {
		Ref<RDTextureFormat> rd_fmt = dsgd_texture_pipeline::build_gpu_destination_texture_format(
				p_width, p_height, p_pixel_format, p_mip_count, p_array_layers, true);
		Ref<RDTextureView> rd_view;
		rd_view.instantiate();
		const RID tex_rid = rd->texture_create(rd_fmt, rd_view, TypedArray<PackedByteArray>());
		if (tex_rid.is_valid()) {
			const uint64_t native_format = rd->get_driver_resource(
					RenderingDevice::DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, tex_rid, 0);
			if (native_format != 0) {
				dsgd_texture_pipeline::GpuUploadPlanInput plan;
				plan.file_path = &p_file_path;
				plan.debug_label = &p_cache_key;
				plan.width = p_width;
				plan.height = p_height;
				plan.pixel_format = p_pixel_format;
				plan.mip_count = p_mip_count;
				plan.array_layers = p_array_layers;
				plan.compression_format = static_cast<uint8_t>(p_compression_format);
				plan.chunked = p_chunked;
				plan.mip_offsets = &p_mip_offsets;
				plan.mip_sizes = &p_mip_sizes;
				plan.mip_uncompressed_sizes = &p_mip_uncompressed_sizes;
				plan.mip_row_pitches = &p_mip_row_pitches;
				plan.mip_chunk_counts = &p_mip_chunk_counts;
				plan.chunk_offsets = &p_chunk_offsets;
				plan.chunk_compressed_sizes = &p_chunk_compressed_sizes;
				plan.chunk_uncompressed_sizes = &p_chunk_uncompressed_sizes;
				if (is_gdeflate) {
					String preval_error;
					plan.gdeflate_prevalidated = dsgd_texture_pipeline::prevalidate_gdeflate_upload_streams(plan, preval_error);
				}
				if (is_zstd) {
					String preval_error;
					plan.zstd_prevalidated = dsgd_texture_pipeline::prevalidate_zstd_upload_streams(plan, preval_error);
				}
				Vector<Ref<DSRequest>> uploads;
				if (dsgd_texture_pipeline::build_gpu_upload_requests(plan, tex_rid, native_format, uploads) &&
						!uploads.is_empty()) {
					bool all_enqueued = true;
					bool any_enqueued = false;
					for (int i = 0; i < uploads.size(); ++i) {
						if (ds_ctx->enqueue_request(uploads[i], false)) {
							any_enqueued = true;
						} else {
							all_enqueued = false;
						}
					}
					if (any_enqueued) {
						// Submit partial successes even when a sibling failed to
						// stage: the backend then owns tex_rid via those requests
						// and release_owned_rid() can defer the free correctly.
						ds_ctx->flush_batch();
					}
					bool all_completed = all_enqueued;
					if (any_enqueued) {
						for (int i = 0; i < uploads.size(); ++i) {
							if (uploads[i]->get_status() != DSRequest::STATUS_COMPLETED) {
								all_completed = false;
								break;
							}
						}
					}
					if (all_completed) {
						Ref<Texture2DArrayRD> tex_rd;
						tex_rd.instantiate();
						tex_rd->set_texture_rd_rid(tex_rid);
						const String alias = (!p_original_cache_key.is_empty() && p_original_cache_key != p_cache_key)
								? p_original_cache_key : String();
						DSTextureCache *cache = DSTextureCache::get_singleton();
						if (cache == nullptr || !cache->store_texture(p_cache_key, tex_rd,
									p_cache_mode, alias, false, footprint_bytes)) {
							DSTextureOwner::attach(tex_rd, tex_rid);
						}
						if (ds_ctx != nullptr) {
							ds_ctx->note_loader_gpu_load(p_cache_key, p_original_cache_key, p_cache_mode,
									p_prewarmed_at_entry, p_pending_at_entry, true);
						}
						return tex_rd;
					}
				}
			}
			// A failed upload leaves the RID owned by the backend. release_owned_rid()
			// re-tests in-flight, frees inline on the render thread when no request
			// targets it, and otherwise defers to the evict queue that drains once the
			// governing fence retires. Never duplicate that re-test here.
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
			debug_last_failed_gpu_rid = tex_rid;
			debug_last_failed_gpu_rid_in_flight = ds_ctx != nullptr && ds_ctx->is_resource_in_flight(tex_rid);
#endif
			DSTextureCache::release_owned_rid(tex_rid);
		}
	}

	// CPU path: one natural mip chain per layer, assembled into a Texture2DArray.
	// Every CPU outcome is recorded, matching the 2D loader's telemetry.
	if (ds_ctx != nullptr) {
		DSContext::LoaderFallback reason = DSContext::LOADER_FALLBACK_GPU_FAILED;
		if (p_array_layers <= 1) {
			// Godot has no one-layer TextureLayeredRD wrapper; this is an
			// intentional CPU fallback, not a GPU failure.
			reason = DSContext::LOADER_FALLBACK_SINGLE_LAYER_ARRAY;
		} else if (p_as_image_texture) {
			reason = DSContext::LOADER_FALLBACK_IMAGE_TEXTURE_OPT_IN;
		} else if (!source_gate.is_physical_source) {
			reason = DSContext::LOADER_FALLBACK_EMBEDDED_IN_PCK;
		} else if (!gpu_codec_active) {
			reason = DSContext::LOADER_FALLBACK_GPU_DISABLED;
		} else if (!ds_ctx->get_prefer_gpu()) {
			reason = DSContext::LOADER_FALLBACK_PREFER_GPU_FALSE;
		} else if (loader_codec_route_is_explicit_cpu(p_compression_format, ds_ctx)) {
			reason = DSContext::LOADER_FALLBACK_CODEC_ROUTE_CPU;
		} else if (loader_codec_route_is_default_zstd_tier2(p_compression_format, ds_ctx)) {
			reason = DSContext::LOADER_FALLBACK_ZSTD_TIER2_CPU;
		} else if (!p_is_v2) {
			reason = DSContext::LOADER_FALLBACK_LEGACY_V1;
		} else if (source_gate.use_sub_threads) {
			reason = DSContext::LOADER_FALLBACK_SUB_THREADS;
		} else if (rs == nullptr || !rs->is_on_render_thread()) {
			reason = Thread::is_main_thread() ? DSContext::LOADER_FALLBACK_SEPARATE_THREAD : DSContext::LOADER_FALLBACK_WORKER_THREAD;
		} else if (rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
			reason = DSContext::LOADER_FALLBACK_NO_D3D12;
		} else if (rd == nullptr) {
			reason = DSContext::LOADER_FALLBACK_NO_RENDERING_DEVICE;
		} else if (!gpu_codec_ok) {
			reason = is_zstd ? DSContext::LOADER_FALLBACK_ZSTD_GPU_UNAVAILABLE : DSContext::LOADER_FALLBACK_GPU_FAILED;
		}
		String display_path = p_cache_key;
		if (!p_original_cache_key.is_empty() && p_original_cache_key != p_cache_key) {
			display_path = p_original_cache_key + String("', payload '") + p_cache_key;
		}
		ds_ctx->note_loader_cpu_fallback(reason, display_path);
	}
	const bool is_none = p_compression_format == static_cast<int>(DSCompressionFormat::NONE);
	if (p_chunked && (p_chunk_offsets.size() != p_chunk_compressed_sizes.size() ||
			p_chunk_offsets.size() != p_chunk_uncompressed_sizes.size())) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Layered chunk tables have mismatched lengths for '", p_cache_key, "'.");
		return Variant();
	}
	std::vector<DSTexMipLayout> layered_layouts(p_mip_count);
	std::vector<int64_t> layered_natural_offsets(p_mip_count);
	int64_t layer_natural_size = 0;
	bool layered_layouts_ok = true;
	{
		uint32_t mip_w = p_width;
		uint32_t mip_h = p_height;
		for (uint32_t mip = 0; mip < p_mip_count; ++mip) {
			const DSTexMipLayout layout = DSTex::get_mip_layout(mip_w, mip_h, img_fmt);
			if (layout.row_pitch == 0 || layout.source_row_bytes == 0 || layout.row_count == 0 ||
					layout.source_size == 0 || layout.footprint_size == 0 ||
					layout.source_size > DSTEX_MAX_TOTAL_BYTES ||
					static_cast<uint64_t>(layer_natural_size) >
							DSTEX_MAX_TOTAL_BYTES - layout.source_size) {
				layered_layouts_ok = false;
				break;
			}
			layered_layouts[mip] = layout;
			layered_natural_offsets[mip] = layer_natural_size;
			layer_natural_size += static_cast<int64_t>(layout.source_size);
			mip_w = std::max<uint32_t>(1, mip_w / 2);
			mip_h = std::max<uint32_t>(1, mip_h / 2);
		}
	}
	if (!layered_layouts_ok) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Invalid layered mip layout for '", p_cache_key, "'.");
		return Variant();
	}

	Ref<GDeflateDecompressor> decompressor;
	decompressor.instantiate();
	struct LayeredZstdCtxGuard {
		zstd_codec::DecodeContext *ctx = nullptr;
		~LayeredZstdCtxGuard() {
			if (ctx != nullptr) {
				zstd_codec::free_decode_context(ctx);
			}
		}
	} layered_zstd_ctx_guard;
	PackedByteArray layered_decode_scratch;
	auto decode_layered_payload = [&](const PackedByteArray &p_compressed, int64_t p_expected,
			PackedByteArray &r_owned, const uint8_t *&r_data) -> bool {
		if (p_expected <= 0 || p_expected > DSTEX_MAX_TOTAL_BYTES) {
			return false;
		}
		if (is_gdeflate) {
			r_owned = decompressor->decompress(p_compressed, static_cast<int>(p_expected));
			if (r_owned.size() != p_expected) {
				return false;
			}
			r_data = r_owned.ptr();
			return true;
		}
		if (is_zstd) {
			if (layered_zstd_ctx_guard.ctx == nullptr) {
				layered_zstd_ctx_guard.ctx = zstd_codec::create_decode_context();
			}
			if (layered_decode_scratch.size() < p_expected) {
				layered_decode_scratch.resize(p_expected);
			}
			const Error err = zstd_codec::decompress(layered_zstd_ctx_guard.ctx, p_compressed.ptr(),
					static_cast<size_t>(p_compressed.size()), layered_decode_scratch.ptrw(),
					static_cast<size_t>(layered_decode_scratch.size()),
					static_cast<uint64_t>(p_expected), nullptr);
			if (err != OK) {
				return false;
			}
			r_data = layered_decode_scratch.ptr();
			return true;
		}
		if (p_compressed.size() != p_expected) {
			return false;
		}
		r_data = p_compressed.ptr();
		return true;
	};
	Ref<FileAccess> file = FileAccess::open(p_file_path, FileAccess::READ);
	if (file.is_null() || !file->is_open()) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Could not open layered payload for '", p_cache_key, "'.");
		return Variant();
	}

	struct LayeredRequestPlan {
		uint32_t layer = 0;
		uint32_t mip = 0;
		uint64_t offset = 0;
		uint32_t compressed_size = 0;
		uint32_t uncompressed_size = 0;
		uint64_t row_offset = 0;
	};
	std::vector<LayeredRequestPlan> layered_plans;
	std::vector<int> layered_first(static_cast<size_t>(subresources), -1);
	std::vector<int> layered_plan_count(static_cast<size_t>(subresources), 0);
	std::vector<int> layered_layer_first(p_array_layers, -1);
	std::vector<int> layered_layer_count(p_array_layers, 0);
	bool layered_plan_ok = p_is_v2 && layered_layouts_ok;
	int64_t plan_chunk_cursor = 0;
	if (layered_plan_ok) {
		for (uint32_t layer = 0; layer < p_array_layers && layered_plan_ok; ++layer) {
			layered_layer_first[layer] = static_cast<int>(layered_plans.size());
			for (uint32_t mip = 0; mip < p_mip_count; ++mip) {
				const int64_t sub = static_cast<int64_t>(layer) * p_mip_count + mip;
				const DSTexMipLayout &layout = layered_layouts[mip];
				const int32_t count = p_mip_chunk_counts[sub];
				const int64_t expected = static_cast<int64_t>(p_mip_uncompressed_sizes[sub]);
				const int32_t pitch = p_mip_row_pitches[sub];
				if (count < 1 || count > static_cast<int32_t>(DSTEX_MAX_CHUNKS_PER_MIP) ||
						expected <= 0 || static_cast<uint64_t>(expected) != layout.footprint_size ||
						pitch <= 0 || static_cast<uint32_t>(pitch) != layout.row_pitch) {
					layered_plan_ok = false;
					break;
				}
				const int first = static_cast<int>(layered_plans.size());
				if (p_chunked && count > 1) {
					if (plan_chunk_cursor > p_chunk_offsets.size() - static_cast<int64_t>(count)) {
						layered_plan_ok = false;
						break;
					}
					uint64_t rows = 0;
					uint64_t uncompressed_sum = 0;
					for (int32_t c = 0; c < count; ++c, ++plan_chunk_cursor) {
						const int64_t raw_offset = p_chunk_offsets[plan_chunk_cursor];
						const int32_t raw_compressed = p_chunk_compressed_sizes[plan_chunk_cursor];
						const int32_t raw_uncompressed = p_chunk_uncompressed_sizes[plan_chunk_cursor];
						if (raw_offset < 0 || raw_compressed <= 0 || raw_uncompressed <= 0) {
							layered_plan_ok = false;
							break;
						}
						const uint64_t chunk_uncompressed = static_cast<uint64_t>(raw_uncompressed);
						if (chunk_uncompressed % static_cast<uint64_t>(pitch) != 0) {
							layered_plan_ok = false;
							break;
						}
						const uint64_t chunk_rows = chunk_uncompressed / static_cast<uint64_t>(pitch);
						if (chunk_rows == 0 || rows > layout.row_count ||
								chunk_rows > layout.row_count - rows ||
								uncompressed_sum > layout.footprint_size ||
								chunk_uncompressed > layout.footprint_size - uncompressed_sum) {
							layered_plan_ok = false;
							break;
						}
						const uint32_t compressed_size = static_cast<uint32_t>(raw_compressed);
						if ((is_none && compressed_size != static_cast<uint32_t>(chunk_uncompressed)) ||
								static_cast<uint64_t>(raw_offset) > UINT64_MAX - compressed_size) {
							layered_plan_ok = false;
							break;
						}
						layered_plans.push_back({ layer, mip, static_cast<uint64_t>(raw_offset),
								compressed_size, static_cast<uint32_t>(chunk_uncompressed), rows });
						rows += chunk_rows;
						uncompressed_sum += chunk_uncompressed;
					}
					if (!layered_plan_ok) {
						break;
					}
					if (rows != layout.row_count || uncompressed_sum != layout.footprint_size) {
						layered_plan_ok = false;
						break;
					}
				} else {
					if (p_mip_offsets[sub] < 0 || p_mip_sizes[sub] <= 0) {
						layered_plan_ok = false;
						break;
					}
					const uint32_t compressed_size = static_cast<uint32_t>(p_mip_sizes[sub]);
					if ((is_none && compressed_size != static_cast<uint32_t>(expected)) ||
							static_cast<uint64_t>(p_mip_offsets[sub]) > UINT64_MAX - compressed_size) {
						layered_plan_ok = false;
						break;
					}
					layered_plans.push_back({ layer, mip, static_cast<uint64_t>(p_mip_offsets[sub]),
							compressed_size, static_cast<uint32_t>(expected), 0 });
				}
				layered_first[static_cast<size_t>(sub)] = first;
				layered_plan_count[static_cast<size_t>(sub)] =
						static_cast<int>(layered_plans.size()) - first;
				layered_layer_count[layer] += layered_plan_count[static_cast<size_t>(sub)];
			}
		}
		if (layered_plan_ok && p_chunked && plan_chunk_cursor != p_chunk_offsets.size()) {
			layered_plan_ok = false;
		}
	}
	bool layered_ds_eligible = layered_plan_ok && source_gate.is_physical_source &&
			ds_ctx != nullptr && ds_ctx->is_initialized() &&
			(!is_zstd || ds_ctx->is_zstd_request_path_allowed());
	if (layered_ds_eligible && p_use_sub_threads) {
		if (!ds_ctx->is_batch_complete() || ds_ctx->has_stream_pending()) {
			layered_ds_eligible = false;
		}
	}
	size_t layered_wave_budget = 0;
	if (layered_ds_eligible) {
		const uint16_t queue_capacity = ds_ctx->get_queue_capacity();
		const size_t capacity_budget = queue_capacity > 2
				? static_cast<size_t>(queue_capacity) - 2u : 0u;
		layered_wave_budget = std::min<size_t>(capacity_budget,
				dsgd_budget::per_flush_request_budget(queue_capacity, false));
		if (layered_wave_budget == 0) {
			layered_ds_eligible = false;
		}
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	{
		std::lock_guard<std::mutex> lock(debug_layered_capture_mutex);
		if (debug_capture_layered_bytes) {
			debug_last_layered_bytes.clear();
		}
	}
#endif
	TypedArray<Ref<Image>> images;
	int64_t layered_chunk_cursor = 0;
	for (uint32_t layer = 0; layer < p_array_layers; ++layer) {
		PackedByteArray layer_data;
		layer_data.resize(layer_natural_size);
		bool layer_ok = true;
		Vector<Ref<DSRequest>> layer_requests;
		bool layer_ds_submitted = false;
		int layer_plan_start = -1;
		if (layered_ds_eligible) {
			layer_plan_start = layered_layer_first[layer];
			const int layer_plan_total = layered_layer_count[layer];
			if (layer_plan_start >= 0 && layer_plan_total > 0) {
				const uint64_t layer_tag = alloc_loader_load_tag();
				layer_requests.resize(layer_plan_total);
				for (int i = 0; i < layer_plan_total; ++i) {
					const LayeredRequestPlan &plan = layered_plans[static_cast<size_t>(layer_plan_start + i)];
					Ref<DSRequest> req;
					req.instantiate();
					req->set_file_path(p_file_path);
					req->set_offset(plan.offset);
					req->set_size(plan.compressed_size);
					req->set_uncompressed_size(plan.uncompressed_size);
					req->set_compression_format(dsgd_texture_pipeline::ds_compression_to_request_format(
							static_cast<DSCompressionFormat>(p_compression_format)));
					req->set_cancellation_tag(layer_tag);
					layer_requests.write[i] = req;
				}
				bool layer_submitted = true;
				const int wave_budget = static_cast<int>(layered_wave_budget);
				for (int wave_start = 0; wave_start < layer_plan_total; wave_start += wave_budget) {
					const int wave_count = std::min(wave_budget, layer_plan_total - wave_start);
					Vector<Ref<DSRequest>> wave_requests;
					wave_requests.resize(wave_count);
					bool wave_enqueued = true;
					for (int wi = 0; wi < wave_count; ++wi) {
						const int local_idx = wave_start + wi;
						Ref<DSRequest> req = layer_requests[local_idx];
						if (ds_ctx->enqueue_request(req, false)) {
							wave_requests.write[wi] = req;
						} else {
							wave_enqueued = false;
							ds_ctx->cancel_requests_with_tag(layer_tag);
							UtilityFunctions::push_warning("DSResourceFormatLoader: Layered DirectStorage enqueue failed at layer ",
									static_cast<int64_t>(layer), " request ", static_cast<int64_t>(local_idx),
									" for ", p_cache_key, "; using CPU decompression fallback.");
							break;
						}
					}
					if (!wave_enqueued) {
						layer_submitted = false;
						break;
					}
					if (!submit_loader_memory_wave(ds_ctx, wave_requests, layer_tag, p_use_sub_threads,
								p_cache_key, "layered")) {
						layer_submitted = false;
						break;
					}
				}
				layer_ds_submitted = layer_submitted;
			}
		}
		for (uint32_t mip = 0; mip < p_mip_count; ++mip) {
			const int64_t sub = static_cast<int64_t>(layer) * p_mip_count + mip;
			const DSTexMipLayout &layout = layered_layouts[mip];
			const int32_t count = p_mip_chunk_counts[sub];
			const int64_t expected = static_cast<int64_t>(p_mip_uncompressed_sizes[sub]);
			const int32_t pitch = p_mip_row_pitches[sub];
			if (count < 1 || count > static_cast<int32_t>(DSTEX_MAX_CHUNKS_PER_MIP) ||
					expected <= 0 || static_cast<uint64_t>(expected) != layout.footprint_size ||
					pitch <= 0 || static_cast<uint32_t>(pitch) != layout.row_pitch) {
				layer_ok = false;
				break;
			}
			uint8_t *mip_dst = layer_data.ptrw() + layered_natural_offsets[mip];
			auto copy_rows = [&](const uint8_t *p_src, uint64_t p_row_offset, uint64_t p_rows) {
				for (uint64_t row = 0; row < p_rows; ++row) {
					memcpy(mip_dst + (p_row_offset + row) * layout.source_row_bytes,
							p_src + row * layout.row_pitch,
							static_cast<size_t>(layout.source_row_bytes));
				}
			};
			bool used_ds_buffer = false;
			if (layer_ds_submitted) {
				const int first = layered_first[static_cast<size_t>(sub)];
				const int req_count = layered_plan_count[static_cast<size_t>(sub)];
				if (layer_plan_start >= 0 && first >= layer_plan_start && req_count > 0) {
					bool buffers_ok = true;
					for (int r = 0; r < req_count && buffers_ok; ++r) {
						const LayeredRequestPlan &plan = layered_plans[static_cast<size_t>(first + r)];
						const int local_index = first - layer_plan_start + r;
						if (local_index < 0 || local_index >= static_cast<int>(layer_requests.size())) {
							buffers_ok = false;
							break;
						}
						const Ref<DSRequest> &req = layer_requests[local_index];
						if (req.is_null() || req->get_status() != DSRequest::STATUS_COMPLETED) {
							buffers_ok = false;
							break;
						}
						const PackedByteArray data = req->get_destination_buffer();
						if (data.size() != static_cast<int64_t>(plan.uncompressed_size)) {
							buffers_ok = false;
							break;
						}
						const uint64_t rows = static_cast<uint64_t>(plan.uncompressed_size) /
								static_cast<uint64_t>(layout.row_pitch);
						if (plan.row_offset > layout.row_count ||
								rows > layout.row_count - plan.row_offset) {
							buffers_ok = false;
							break;
						}
						copy_rows(data.ptr(), plan.row_offset, rows);
					}
					if (buffers_ok) {
						used_ds_buffer = true;
					}
				}
			}
			if (used_ds_buffer) {
				if (p_chunked && count > 1) {
					layered_chunk_cursor += count;
				}
			} else if (p_chunked && count > 1) {
				if (layered_chunk_cursor > p_chunk_offsets.size() - static_cast<int64_t>(count)) {
					layer_ok = false;
					break;
				}
				uint64_t rows_written = 0;
				uint64_t uncompressed_written = 0;
				for (int32_t c = 0; c < count; ++c, ++layered_chunk_cursor) {
					const int64_t raw_offset = p_chunk_offsets[layered_chunk_cursor];
					const int32_t raw_compressed = p_chunk_compressed_sizes[layered_chunk_cursor];
					const int32_t raw_uncompressed = p_chunk_uncompressed_sizes[layered_chunk_cursor];
					if (raw_offset < 0 || raw_compressed <= 0 || raw_uncompressed <= 0) {
						layer_ok = false;
						break;
					}
					const uint64_t chunk_uncompressed = static_cast<uint64_t>(raw_uncompressed);
					if (chunk_uncompressed % static_cast<uint64_t>(pitch) != 0) {
						layer_ok = false;
						break;
					}
					const uint64_t chunk_rows = chunk_uncompressed / static_cast<uint64_t>(pitch);
					if (chunk_rows == 0 || rows_written > layout.row_count ||
							chunk_rows > layout.row_count - rows_written ||
							uncompressed_written > layout.footprint_size ||
							chunk_uncompressed > layout.footprint_size - uncompressed_written) {
						layer_ok = false;
						break;
					}
					const uint32_t compressed_size = static_cast<uint32_t>(raw_compressed);
					if ((is_none && compressed_size != static_cast<uint32_t>(chunk_uncompressed)) ||
							static_cast<uint64_t>(raw_offset) > UINT64_MAX - compressed_size) {
						layer_ok = false;
						break;
					}
					file->seek(static_cast<uint64_t>(raw_offset));
					const PackedByteArray compressed = file->get_buffer(static_cast<int64_t>(compressed_size));
					if (compressed.size() != static_cast<int64_t>(compressed_size)) {
						layer_ok = false;
						break;
					}
					PackedByteArray owned_decoded;
					const uint8_t *decoded_ptr = nullptr;
					if (!decode_layered_payload(compressed, static_cast<int64_t>(chunk_uncompressed),
								owned_decoded, decoded_ptr)) {
						layer_ok = false;
						break;
					}
					copy_rows(decoded_ptr, rows_written, chunk_rows);
					rows_written += chunk_rows;
					uncompressed_written += chunk_uncompressed;
				}
				if (!layer_ok || rows_written != layout.row_count ||
						uncompressed_written != layout.footprint_size) {
					layer_ok = false;
					break;
				}
			} else {
				if (p_mip_offsets[sub] < 0 || p_mip_sizes[sub] <= 0) {
					layer_ok = false;
					break;
				}
				const uint32_t compressed_size = static_cast<uint32_t>(p_mip_sizes[sub]);
				if ((is_none && compressed_size != static_cast<uint32_t>(expected)) ||
						static_cast<uint64_t>(p_mip_offsets[sub]) > UINT64_MAX - compressed_size) {
					layer_ok = false;
					break;
				}
				file->seek(static_cast<uint64_t>(p_mip_offsets[sub]));
				const PackedByteArray compressed = file->get_buffer(static_cast<int64_t>(compressed_size));
				if (compressed.size() != static_cast<int64_t>(compressed_size)) {
					layer_ok = false;
					break;
				}
				PackedByteArray owned_decoded;
				const uint8_t *decoded_ptr = nullptr;
				if (!decode_layered_payload(compressed, expected, owned_decoded, decoded_ptr)) {
					layer_ok = false;
					break;
				}
				copy_rows(decoded_ptr, 0, layout.row_count);
			}
		}
		if (!layer_ok) {
			UtilityFunctions::push_error("DSResourceFormatLoader: Failed to decode layer ", layer, " for '", p_cache_key, "'.");
			return Variant();
		}
		Ref<Image> image = Image::create_from_data(p_width, p_height, p_mip_count > 1,
				static_cast<Image::Format>(img_fmt), layer_data);
		if (image.is_null() || image->is_empty()) {
			UtilityFunctions::push_error("DSResourceFormatLoader: Failed to build Image for layer ", layer, " of '", p_cache_key, "'.");
			return Variant();
		}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
		{
			std::lock_guard<std::mutex> lock(debug_layered_capture_mutex);
			if (debug_capture_layered_bytes) {
				debug_last_layered_bytes.push_back(layer_data);
			}
		}
#endif
		images.push_back(image);
	}
	if (p_chunked && layered_chunk_cursor != p_chunk_offsets.size()) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Layered chunk table has unconsumed entries for '", p_cache_key, "'.");
		return Variant();
	}
	Ref<Texture2DArray> array_texture;
	array_texture.instantiate();
	if (array_texture->create_from_images(images) != OK) {
		UtilityFunctions::push_error("DSResourceFormatLoader: Failed to create Texture2DArray for '", p_cache_key, "'.");
		return Variant();
	}
	DSTextureCache *cache = DSTextureCache::get_singleton();
	if (cache != nullptr) {
		const String alias = (!p_original_cache_key.is_empty() && p_original_cache_key != p_cache_key)
				? p_original_cache_key : String();
		cache->store_texture(p_cache_key, array_texture, p_cache_mode, alias, false, footprint_bytes);
	}
	return array_texture;
}

Variant DSResourceFormatLoader::_load(const String &p_path, const String &p_original_path, bool p_use_sub_threads, int32_t p_cache_mode) const {
	if (p_cache_mode == ResourceFormatLoader::CACHE_MODE_REUSE) {
		DSTextureCache *cache = DSTextureCache::get_singleton();
		// A REUSE hit skips decompression entirely, so it is neither a GPU load nor
		// a CPU fallback; count it separately.
		auto cache_hit = [](const Ref<Texture> &p_texture) {
			DSContext *ctx = DSContext::get_singleton();
			if (ctx != nullptr) {
				ctx->note_loader_cache_hit();
			}
			return p_texture;
		};
		if (cache) {
			// Base-texture accessor: layered payloads are Texture2DArrayRD /
			// Texture2DArray, invisible to the 2D-only get_cached() wrapper.
			Ref<Texture> cached = cache->get_cached_texture(p_path, p_cache_mode);
			if (cached.is_valid()) {
				return cache_hit(cached);
			}
			if (!p_original_path.is_empty() && p_original_path != p_path) {
				cached = cache->get_cached_texture(p_original_path, p_cache_mode);
				if (cached.is_valid()) {
					return cache_hit(cached);
				}
			}

			// In-flight stream entries are pumped on the main/render thread.
			// The render thread pumps completions inline (timeout 0). A threaded
			// loader worker may instead block on a bounded wait: the prewarm pump
			// is driven by the main/render threads and the worker pool, not by the
			// waiting thread, so the wait cannot deadlock the pump. The main thread
			// must never wait here - DSRuntime._process() drives the pump from it,
			// so blocking would stall the prewarm this call is waiting for.
			String wait_path;
			if (DSPreloader::is_texture_pending(p_path)) {
				wait_path = p_path;
			} else if (!p_original_path.is_empty() && DSPreloader::is_texture_pending(p_original_path)) {
				wait_path = p_original_path;
			}

			if (!wait_path.is_empty()) {
				RenderingServer *rs_tmp = RenderingServer::get_singleton();
				bool on_render = rs_tmp != nullptr && rs_tmp->is_on_render_thread();
				bool on_worker = !Thread::is_main_thread() && !on_render;
				if (on_render || on_worker) {
					cached = DSPreloader::await_pending_texture(wait_path, on_render ? 0U : kThreadedLoaderAwaitPendingMs);
					if (cached.is_valid()) {
						return cache_hit(cached);
					}
				}
				// Re-fetch after a potentially sleeping wait: teardown may have
				// cleared the cache singleton while we waited on pending_cv.
				DSTextureCache *post_wait_cache = DSTextureCache::get_singleton();
				if (post_wait_cache != nullptr) {
					if (p_path != wait_path) {
						cached = post_wait_cache->get_cached_texture(p_path, p_cache_mode);
						if (cached.is_valid()) {
							return cache_hit(cached);
						}
					}
					if (!p_original_path.is_empty() && p_original_path != wait_path) {
						cached = post_wait_cache->get_cached_texture(p_original_path, p_cache_mode);
						if (cached.is_valid()) {
							return cache_hit(cached);
						}
					}
				}
			}
		}
	}

	String target_path = p_path;
	bool in_dspkg = false;
	Ref<DSPkg> dspkg_instance;

	String resolved_archive_path = _resolve_archive_path(p_path);
	String ext = p_path.get_extension().to_lower();
	if (ext == "dspkg" && !resolved_archive_path.is_empty()) {
		// A caller-owned instance, never the loader's cached archive: a script
		// may open() it, and that clears the entry tables the loader relies on.
		Ref<DSPkg> pkg = _open_archive_instance(resolved_archive_path);
		if (pkg.is_valid()) {
			return pkg;
		}
		UtilityFunctions::push_error("DSResourceFormatLoader: Failed to open DSPkg archive: ", p_path);
		return Variant();
	}

	if (!FileAccess::file_exists(p_path)) {
		resolved_archive_path = _resolve_archive_path(_configured_archive_logical());
		if (!resolved_archive_path.is_empty()) {
			dspkg_instance = _get_or_open_archive(resolved_archive_path);
			if (dspkg_instance.is_valid()) {
				if (dspkg_instance->has_texture(p_path)) {
					target_path = p_path;
					in_dspkg = true;
				} else if (!p_original_path.is_empty() && dspkg_instance->has_texture(p_original_path)) {
					target_path = p_original_path;
					in_dspkg = true;
				}
			}
		}
		if (!in_dspkg) {
			return Variant();
		}
	}

	if (in_dspkg && dspkg_instance.is_valid()) {
		Dictionary entry_info = dspkg_instance->get_entry_info(target_path);
		if (entry_info.has("archive_path") && entry_info.has("data_offset")) {
			String archive_path = entry_info["archive_path"];
			uint64_t data_offset = entry_info["data_offset"];
			uint64_t comp_size = entry_info["compressed_size"];
			uint64_t orig_size = entry_info["original_size"];
			uint32_t width = entry_info["width"];
			uint32_t height = entry_info["height"];
			uint32_t pixel_format = entry_info["pixel_format"];
			bool is_srgb = (entry_info.has("flags") && (static_cast<uint32_t>(entry_info["flags"]) & 1U) != 0) ||
					(entry_info.has("is_srgb") && (bool)entry_info["is_srgb"]) ||
					DSTex::is_rd_format_srgb(pixel_format);
			uint32_t mip_count = entry_info["mip_count"];
			uint32_t depth_or_layers = entry_info.has("depth_or_layers") ? static_cast<uint32_t>(entry_info["depth_or_layers"]) : 1u;
			// A one-slice 2D_ARRAY is still layered: the archive TLV records
			// texture_type even when depth_or_layers is 1.
			bool is_layered = depth_or_layers > 1 ||
					(entry_info.has("texture_type") &&
							static_cast<uint32_t>(entry_info["texture_type"]) == DSTEX_TEXTURE_TYPE_2D_ARRAY);
			bool is_v2 = entry_info.has("has_gpu_metadata") ? (bool)entry_info["has_gpu_metadata"] : false;
			int entry_kind = entry_info.has("entry_kind") ? (int)entry_info["entry_kind"] : 0;
			int compression_format = entry_info.has("compression_format") ? (int)entry_info["compression_format"] : 1;
			int gacl_transform = entry_info.has("gacl_transform") ? (int)entry_info["gacl_transform"] : 0;
			bool chunked = entry_info.has("chunked") ? (bool)entry_info["chunked"] : false;
			if (entry_kind != static_cast<int>(DSPkgEntryKind::TEXTURE)) {
				UtilityFunctions::push_error("DSResourceFormatLoader: DSPkg entry is not a texture: ", target_path);
				return Variant();
			}
			// The CPU/ImageTexture path decodes GDeflate, Zstd and raw NONE
			// payloads. Chunked payloads are supported when the entry carries
			// its chunk table; GACL still fails closed.
			if (!ds_compression_format_is_valid(static_cast<uint8_t>(compression_format)) ||
					gacl_transform != static_cast<int>(DSGaclTransform::NONE)) {
				UtilityFunctions::push_error("DSResourceFormatLoader: DSPkg entry uses an unsupported codec or GACL transform: ", target_path);
				return Variant();
			}
			PackedInt64Array mip_offsets = entry_info.has("mip_offsets") ? (PackedInt64Array)entry_info["mip_offsets"] : PackedInt64Array();
			PackedInt32Array mip_sizes = entry_info.has("mip_sizes") ? (PackedInt32Array)entry_info["mip_sizes"] : PackedInt32Array();
			PackedInt32Array mip_uncompressed_sizes = entry_info.has("mip_uncompressed_sizes") ? (PackedInt32Array)entry_info["mip_uncompressed_sizes"] : PackedInt32Array();
			PackedInt32Array mip_row_pitches = entry_info.has("mip_row_pitches") ? (PackedInt32Array)entry_info["mip_row_pitches"] : PackedInt32Array();
			PackedInt32Array mip_chunk_counts = entry_info.has("mip_chunk_counts") ? (PackedInt32Array)entry_info["mip_chunk_counts"] : PackedInt32Array();
			PackedInt64Array chunk_offsets = entry_info.has("chunk_offsets") ? (PackedInt64Array)entry_info["chunk_offsets"] : PackedInt64Array();
			PackedInt32Array chunk_compressed_sizes = entry_info.has("chunk_compressed_sizes") ? (PackedInt32Array)entry_info["chunk_compressed_sizes"] : PackedInt32Array();
			PackedInt32Array chunk_uncompressed_sizes = entry_info.has("chunk_uncompressed_sizes") ? (PackedInt32Array)entry_info["chunk_uncompressed_sizes"] : PackedInt32Array();
			if (chunked && (chunk_offsets.size() == 0 ||
					chunk_compressed_sizes.size() != chunk_offsets.size() ||
					chunk_uncompressed_sizes.size() != chunk_offsets.size())) {
				UtilityFunctions::push_error("DSResourceFormatLoader: DSPkg entry is marked chunked but carries no chunk table: ", target_path);
				return Variant();
			}

			bool as_image_texture = (entry_info.has("flags") && (static_cast<uint32_t>(entry_info["flags"]) & 2U) != 0) ||
					(entry_info.has("as_image_texture") && (bool)entry_info["as_image_texture"]);
			uint32_t logical_width = entry_info.has("logical_width") ? static_cast<uint32_t>(entry_info["logical_width"]) : 0;
			uint32_t logical_height = entry_info.has("logical_height") ? static_cast<uint32_t>(entry_info["logical_height"]) : 0;

			return _load_texture_payload(archive_path, data_offset, comp_size, orig_size, width, height, pixel_format, is_srgb, mip_count, is_v2, mip_offsets, mip_sizes, mip_uncompressed_sizes, mip_row_pitches, mip_chunk_counts, chunk_offsets, chunk_compressed_sizes, chunk_uncompressed_sizes, chunked, p_path, p_original_path, p_cache_mode, p_use_sub_threads, compression_format, as_image_texture, logical_width, logical_height, depth_or_layers, is_layered);
		}
		UtilityFunctions::push_error("DSResourceFormatLoader: Failed to get entry info from res://textures.dspkg for ", target_path);
		return Variant();
	}

	if (ext == "dstex") {
		Ref<DSTex> dstex;
		dstex.instantiate();
		Dictionary header = dstex->read_header(p_path);
		if (header.is_empty()) {
			return Variant();
		}

		uint32_t width = header["width"];
		uint32_t height = header["height"];
		uint32_t pixel_format = header["pixel_format"];
		bool is_srgb = (header.has("flags") && (static_cast<uint32_t>(header["flags"]) & 1U) != 0) || DSTex::is_rd_format_srgb(pixel_format);
		bool as_image_texture = (header.has("flags") && (static_cast<uint32_t>(header["flags"]) & 2U) != 0) || (header.has("as_image_texture") && (bool)header["as_image_texture"]);
		uint32_t mip_count = header["mip_count"];
		uint32_t depth_or_layers = header.has("depth_or_layers") ? static_cast<uint32_t>(header["depth_or_layers"]) : 1u;
		bool is_layered = depth_or_layers > 1 ||
				(header.has("texture_type") &&
						static_cast<uint32_t>(header["texture_type"]) == DSTEX_TEXTURE_TYPE_2D_ARRAY);
		uint64_t original_size = header["original_size"];
		uint64_t compressed_size = header["compressed_size"];
		const int header_version = header.has("version") ? (int)header["version"] : 1;
		bool is_v2 = header_version == 2 || header_version == 3;
		// v2 has no codec field, so it is GDeflate by definition; read_header
		// already reports that default for v2 files.
		const int compression_format = header.has("compression_format") ?
				(int)header["compression_format"] : static_cast<int>(DSCompressionFormat::GDEFLATE);
		bool chunked = false;
		if (header_version == 3) {
			const int gacl_transform = header.has("gacl_transform") ? (int)header["gacl_transform"] : 0;
			chunked = header.has("chunked") ? (bool)header["chunked"] : false;
			if (!ds_compression_format_is_valid(static_cast<uint8_t>(compression_format)) ||
					gacl_transform != static_cast<int>(DSGaclTransform::NONE)) {
				UtilityFunctions::push_error("DSResourceFormatLoader: DSTex v3 uses an unsupported codec or GACL transform: ", p_path);
				return Variant();
			}
		}
		PackedInt64Array mip_offsets = header.has("mip_offsets") ? (PackedInt64Array)header["mip_offsets"] : PackedInt64Array();
		PackedInt32Array mip_sizes = header.has("mip_sizes") ? (PackedInt32Array)header["mip_sizes"] : PackedInt32Array();
		PackedInt32Array mip_uncompressed_sizes = header.has("mip_uncompressed_sizes") ? (PackedInt32Array)header["mip_uncompressed_sizes"] : PackedInt32Array();
		PackedInt32Array mip_row_pitches = header.has("mip_row_pitches") ? (PackedInt32Array)header["mip_row_pitches"] : PackedInt32Array();
		PackedInt32Array mip_chunk_counts = header.has("mip_chunk_counts") ? (PackedInt32Array)header["mip_chunk_counts"] : PackedInt32Array();
		PackedInt64Array chunk_offsets = header.has("chunk_offsets") ? (PackedInt64Array)header["chunk_offsets"] : PackedInt64Array();
		PackedInt32Array chunk_compressed_sizes = header.has("chunk_compressed_sizes") ? (PackedInt32Array)header["chunk_compressed_sizes"] : PackedInt32Array();
		PackedInt32Array chunk_uncompressed_sizes = header.has("chunk_uncompressed_sizes") ? (PackedInt32Array)header["chunk_uncompressed_sizes"] : PackedInt32Array();
		if (chunked && (chunk_offsets.size() == 0 ||
				chunk_compressed_sizes.size() != chunk_offsets.size() ||
				chunk_uncompressed_sizes.size() != chunk_offsets.size())) {
			UtilityFunctions::push_error("DSResourceFormatLoader: DSTex is marked chunked but carries no chunk table: ", p_path);
			return Variant();
		}
		// read_header reports logical keys with a storage fallback, so v1/v2
		// files yield storage dims and no override is applied.
		uint32_t logical_width = header.has("logical_width") ? static_cast<uint32_t>(header["logical_width"]) : 0;
		uint32_t logical_height = header.has("logical_height") ? static_cast<uint32_t>(header["logical_height"]) : 0;

		uint64_t data_offset = dstex_header_size(header_version) + ((is_v2 ? sizeof(DSTexMipEntryV2) : sizeof(DSTexMipEntry)) * static_cast<uint64_t>(mip_count) * depth_or_layers);
		if (header_version == 3) {
			PackedInt32Array chunk_counts = header.has("mip_chunk_counts") ? (PackedInt32Array)header["mip_chunk_counts"] : PackedInt32Array();
			uint64_t total_chunk_entries = 0;
			for (int i = 0; i < chunk_counts.size(); ++i) {
				if (chunk_counts[i] > 1) {
					total_chunk_entries += static_cast<uint64_t>(chunk_counts[i]);
				}
			}
			data_offset += total_chunk_entries * sizeof(DSChunkEntry);
		}
		if (is_v2) {
			data_offset = (data_offset + 511) & ~uint64_t(511);
		}

		return _load_texture_payload(p_path, data_offset, compressed_size, original_size, width, height, pixel_format, is_srgb, mip_count, is_v2, mip_offsets, mip_sizes, mip_uncompressed_sizes, mip_row_pitches, mip_chunk_counts, chunk_offsets, chunk_compressed_sizes, chunk_uncompressed_sizes, chunked, p_path, p_original_path, p_cache_mode, p_use_sub_threads, compression_format, as_image_texture, logical_width, logical_height, depth_or_layers, is_layered);
	}

	if (ext == "dspkg") {
		Ref<DSPkg> pkg = _open_archive_instance(p_path);
		if (pkg.is_valid()) {
			return pkg;
		}
		UtilityFunctions::push_error("DSResourceFormatLoader: Failed to open DSPkg archive: ", p_path);
		return Variant();
	}

	return Variant();
}

} // namespace godot
