// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "register_types.h"
#include "compression/gdeflate_compressor.h"
#include "compression/gdeflate_decompressor.h"
#include "compression/gdeflate_parallel.h"
#include "core/ds_build_provenance.h"
#include "core/ds_context.h"
#include "core/ds_cpu_budget.h"
#include "core/ds_crypto.h"
#include "core/ds_error_handler.h"
#include "core/ds_pack_scanner.h"
#include "core/ds_profiler.h"
#include "core/ds_request.h"
#include "formats/dspkg_format.h"
#include "formats/dstex_format.h"
#include "integration/ds_pso_warmer.h"
#include "integration/ds_resource_format_loader.h"
#include "integration/ds_scene_slicer.h"
#include "integration/ds_texture_cache.h"
#include "integration/ds_texture_owner.h"
#include "tools/ds_tools.h"

#include <gdextension_interface.h>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/worker_thread_pool.hpp>
#include <godot_cpp/core/defs.hpp>
#include <godot_cpp/godot.hpp>

#include "core/ds_settings.h"
#include "integration/ds_stream_driver.h"

#include <godot_cpp/variant/utility_functions.hpp>

#ifdef _WIN32
#include "platform/win32/ds_win32_backend.h"
#endif

using namespace godot;

static DSContext *ds_context_singleton = nullptr;
static DSErrorHandler *ds_error_handler_singleton = nullptr;
static DSProfiler *ds_profiler_singleton = nullptr;
static DSTextureCache *ds_texture_cache_singleton = nullptr;
static Ref<DSResourceFormatLoader> ds_resource_format_loader;

static void register_directstorage_project_settings() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!ps) {
		return;
	}

	// Migrate the pre-rename "directstorage/*" keys first: registering defaults
	// beforehand would occupy the new key and mask the user's legacy value.
	dsgd_settings::migrate_all();

	// Rename inside this namespace too: carry an existing value over before the
	// new default is registered, then drop the old key so only one knob exists.
	if (!ps->has_setting(dsgd_settings::key("max_cpu_threads")) &&
			ps->has_setting(dsgd_settings::key("cpu_decompression_threads"))) {
		ps->set_setting(dsgd_settings::key("max_cpu_threads"),
				ps->get_setting(dsgd_settings::key("cpu_decompression_threads")));
	}
	if (ps->has_setting(dsgd_settings::key("cpu_decompression_threads"))) {
		ps->clear(dsgd_settings::key("cpu_decompression_threads"));
	}
	// Rename the Zstd toggles to describe their distinct roles: queue-family
	// allocation vs GPU-vs-CPU decompression. Carry user values over and drop
	// the old keys before the new defaults are registered.
	if (!ps->has_setting(dsgd_settings::key("enable_zstd_gpu_queues")) &&
			ps->has_setting(dsgd_settings::key("enable_zstd_gpu"))) {
		ps->set_setting(dsgd_settings::key("enable_zstd_gpu_queues"),
				ps->get_setting(dsgd_settings::key("enable_zstd_gpu")));
	}
	if (ps->has_setting(dsgd_settings::key("enable_zstd_gpu"))) {
		ps->clear(dsgd_settings::key("enable_zstd_gpu"));
	}
	if (!ps->has_setting(dsgd_settings::key("use_gpu_zstd_decompression")) &&
			ps->has_setting(dsgd_settings::key("loader_zstd_gpu"))) {
		ps->set_setting(dsgd_settings::key("use_gpu_zstd_decompression"),
				ps->get_setting(dsgd_settings::key("loader_zstd_gpu")));
	}
	if (ps->has_setting(dsgd_settings::key("loader_zstd_gpu"))) {
		ps->clear(dsgd_settings::key("loader_zstd_gpu"));
	}

	auto register_setting = [ps](const StringName &p_name, Variant::Type p_type, const Variant &p_default, PropertyHint p_hint, const String &p_hint_string) {
		if (!ps->has_setting(p_name)) {
			ps->set_setting(p_name, p_default);
		}

		ps->set_initial_value(p_name, p_default);

		Dictionary property_info;
		property_info["name"] = p_name;
		property_info["type"] = static_cast<int>(p_type);
		property_info["hint"] = static_cast<int>(p_hint);
		property_info["hint_string"] = p_hint_string;
		ps->add_property_info(property_info);
		ps->set_as_basic(p_name, true);
	};

	register_setting(dsgd_settings::key("staging_buffer_size_mb"), Variant::INT, 32, PROPERTY_HINT_RANGE, "16,2048,16");
	register_setting(dsgd_settings::key("disable_gpu_decompression"), Variant::BOOL, false, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("disable_gpu_decompression_metacommand"), Variant::BOOL, false, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("force_disable_bypass_io"), Variant::BOOL, false, PROPERTY_HINT_NONE, "");
	// Advanced (diagnostic) setting: forces SoftwareFallback even on a
	// DirectStorage-capable Windows D3D12 host. Kept out of the basic page
	// because enabling it discards all DirectStorage acceleration, but still
	// discoverable for driver troubleshooting and benchmark reproduction.
	register_setting(dsgd_settings::key("force_software_fallback"), Variant::BOOL, false, PROPERTY_HINT_NONE, "");
	ps->set_as_basic(dsgd_settings::key("force_software_fallback"), false);
	// Advanced rollback / A/B switch for the relaxed volume gate: when false,
	// only the legacy NVMe/SATA/ATA + NTFS volumes initialize Win32Backend.
	register_setting(dsgd_settings::key("allow_directstorage_without_bypassio"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	ps->set_as_basic(dsgd_settings::key("allow_directstorage_without_bypassio"), false);
	register_setting(dsgd_settings::key("max_cpu_threads"), Variant::INT, 0, PROPERTY_HINT_RANGE, "0,32,1");
	register_setting(dsgd_settings::key("debug_break_on_error"), Variant::BOOL, false, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("queue_capacity"), Variant::INT, 512, PROPERTY_HINT_RANGE, "128,8192,64");
	// Allocates the optional DirectStorage 1.4 Zstd queue family at
	// initialization. Measured cost on a GTX 1050 Ti with no Zstd assets is
	// about 13 MiB host commit + 4 MiB dedicated VRAM, so the rollback/resource
	// switch stays user-visible.
	register_setting(dsgd_settings::key("enable_zstd_gpu_queues"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	// Lets the resource loader and GPU prewarm hand Zstd payloads to the
	// DirectStorage GPU path when the active backend reports tier 2 (shader
	// fallback) or tier 3 (driver optimized). On by default: tier 3 is the
	// preferred path, and tier 2 still beats libzstd CPU decode; set false to
	// force CPU decode when the shader fallback contends with rendering.
	register_setting(dsgd_settings::key("use_gpu_zstd_decompression"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	ps->set_as_basic(dsgd_settings::key("use_gpu_zstd_decompression"), true);
	// Startup configuration for the texture cache: DSTextureCache is constructed
	// at MODULE_INITIALIZATION_LEVEL_SCENE and reads texture_cache_enabled,
	// texture_cache_max_entries, and texture_cache_max_vram_mb in its constructor;
	// apply_vram_budget_guard() reads the auto_tune_* toggles from the constructor
	// (when RenderingServer exists) and from DSContext::initialize_ds(). Mutating
	// these via ProjectSettings.set_setting() after module init does not
	// reconfigure the live cache; use DSTextureCache.set_max_vram_mb() or
	// DSGD.set_vram_budget_mb() for runtime changes.
	register_setting(dsgd_settings::key("auto_tune_for_integrated_gpu"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("auto_tune_for_low_vram_gpu"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("auto_tune_texture_cache_vram_budget"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("texture_cache_enabled"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("texture_cache_max_entries"), Variant::INT, 512, PROPERTY_HINT_RANGE, "16,2048,16");
	// Optional VRAM byte budget for the texture cache. 0 uses the auto-derived
	// 1280 MiB budget on 4-6 GB discrete GPUs when both auto_tune_for_low_vram_gpu
	// and auto_tune_texture_cache_vram_budget are true. Explicit positive values
	// are never auto-tuned; set auto_tune_texture_cache_vram_budget=false to keep
	// 0 as disabled. This is the retention/eviction target for ordinary evictable
	// cache entries; active-scene prewarm is not deferred or truncated by it, and
	// held or unconsumed prewarm entries may keep the cache temporarily over budget.
	register_setting(dsgd_settings::key("texture_cache_max_vram_mb"), Variant::INT, 0, PROPERTY_HINT_RANGE, "0,65536,1");
	// Editor lightmap workflow switches. Registered natively so they are
	// discoverable in Project Settings in every build, including exported and
	// headless ones where ds_plugin.gd is not instantiated.
	register_setting(dsgd_settings::key("auto_convert_baked_lightmaps"), Variant::BOOL, false, PROPERTY_HINT_NONE, "");
	register_setting(dsgd_settings::key("warn_on_non_dsgd_lightmaps"), Variant::BOOL, true, PROPERTY_HINT_NONE, "");
	// Single-layer lightmaps load on the CPU path; skipping disk compression
	// avoids the dominant load cost at the price of a larger .dstex.
	register_setting(dsgd_settings::key("skip_compression_on_single_layer_lightmap"), Variant::BOOL, false, PROPERTY_HINT_NONE, "");
	// Internal / experimental prewarm sequence and boot-prefix controls (deferred to 1.3).
	// Hidden from Project Settings UI even under Advanced Settings; still readable via
	// ProjectSettings.get_setting() for experiments and tests.
	auto register_internal_setting = [ps](const StringName &p_name, Variant::Type p_type, const Variant &p_default, PropertyHint p_hint, const String &p_hint_string) {
		if (!ps->has_setting(p_name)) {
			ps->set_setting(p_name, p_default);
		}

		ps->set_initial_value(p_name, p_default);

		Dictionary property_info;
		property_info["name"] = p_name;
		property_info["type"] = static_cast<int>(p_type);
		property_info["hint"] = static_cast<int>(p_hint);
		property_info["hint_string"] = p_hint_string;
		property_info["usage"] = static_cast<int>(PROPERTY_USAGE_NO_EDITOR);
		ps->add_property_info(property_info);
		ps->set_as_basic(p_name, false);
	};
	register_internal_setting(dsgd_settings::key("prewarm_resolution"), Variant::STRING, String("auto"), PROPERTY_HINT_ENUM, "auto,sequence,index,crawl");
	register_internal_setting(dsgd_settings::key("prewarm_boot_source"), Variant::STRING, String("off"), PROPERTY_HINT_ENUM, "auto,capture,heuristic,manual,off");
	register_internal_setting(dsgd_settings::key("prewarm_boot_max_textures"), Variant::INT, 0, PROPERTY_HINT_RANGE, "0,1024,1");
	register_internal_setting(dsgd_settings::key("prewarm_boot_set"), Variant::DICTIONARY, Dictionary(), PROPERTY_HINT_NONE, "");
}

void initialize_directstorage_accelerator_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) {
		return;
	}

	register_directstorage_project_settings();

	// godot-cpp resolves an engine singleton lazily on first use; do it here, on the
	// main thread, so a loader worker that later dispatches GDeflate tile jobs cannot
	// race the binding's static initialisation. The pool capacity is resolved here too:
	// both values are process-wide and must not be read per decompression.
	(void)WorkerThreadPool::get_singleton();
	ds_gdeflate_init_pool_capacity();
	ds_init_max_cpu_threads(ds_gdeflate_get_pool_capacity());

	ClassDB::register_class<DSContext>();
	ClassDB::register_class<DSRequest>();
	ClassDB::register_class<DSErrorHandler>();
	ClassDB::register_class<DSCrypto>();
	ClassDB::register_class<DSPackScanner>();
	// DSProfilerResult must be registered before DSProfiler. It was previously
	// registered inside DSProfiler::_bind_methods() which is re-entrant and unsafe.
	ClassDB::register_class<DSProfilerResult>();
	ClassDB::register_class<DSProfiler>();
	ClassDB::register_class<GDeflateCompressor>();
	ClassDB::register_class<GDeflateDecompressor>();
	ClassDB::register_class<DSTex>();
	ClassDB::register_class<DSPkg>();
	ClassDB::register_class<DSTools>();
	ClassDB::register_class<DSSceneSlicer>();
	ClassDB::register_class<DSPsoWarmer>();
	ClassDB::register_class<DSTextureCache>();
	ClassDB::register_class<DSResourceFormatLoader>();
	// Internal helper (not exposed to scripting): lifetime owner for device
	// texture RIDs the cache does not take (#0126).
	ClassDB::register_internal_class<DSTextureOwner>();
	DSTextureOwner::initialize();

	ds_context_singleton = memnew(DSContext);
	ds_error_handler_singleton = memnew(DSErrorHandler);
	ds_profiler_singleton = memnew(DSProfiler);
	ds_texture_cache_singleton = memnew(DSTextureCache);

	Engine::get_singleton()->register_singleton("DSContext", DSContext::get_singleton());
	Engine::get_singleton()->register_singleton("DSErrorHandler", DSErrorHandler::get_singleton());
	Engine::get_singleton()->register_singleton("DSProfiler", DSProfiler::get_singleton());
	Engine::get_singleton()->register_singleton("DSTextureCache", DSTextureCache::get_singleton());

	ds_resource_format_loader.instantiate();
	ResourceLoader::get_singleton()->add_resource_format_loader(ds_resource_format_loader, true);

	// One startup check, before the first asset can load: the editor and a debug
	// player run the debug binary while an export runs the release one, so a
	// stale release binary is otherwise invisible until an export behaves
	// differently from what was tested. Silent unless the shipped manifest proves
	// the two binaries were built from different sources.
	ds_check_binary_provenance();
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
static bool s_probe_join_before_cache = false;
#endif

// One teardown slice, shared by the real module terminator and the DEBUG replay
// used by native tests. Joins stream tasks before any singleton they use dies,
// and frees the cache only when the join proved every payload was reaped.
static bool ds_teardown_stream_and_cache(bool p_destroy, bool &r_cache_freed) {
	bool fully_joined = true;
	if (ds_context_singleton) {
		fully_joined = ds_context_singleton->join_stream_tasks();
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_probe_join_before_cache = true;
	UtilityFunctions::print("[DSGD-PROBE] join_before_cache_delete fully_joined=",
			fully_joined ? 1 : 0,
			" active_tasks=", DSStreamDriver::_debug_active_execute_tasks_for_testing());
#endif
	const bool delete_cache = fully_joined && ds_texture_cache_singleton != nullptr;
	r_cache_freed = delete_cache;
	if (p_destroy && ds_texture_cache_singleton) {
		if (delete_cache) {
			memdelete(ds_texture_cache_singleton);
		} else {
			// A deliberately leaked WorkerThreadPool payload may still be inside
			// poll_completed(); freeing the cache under it is the use-after-free
			// this teardown order exists to prevent.
			UtilityFunctions::push_warning("[DirectStorage] DSTextureCache left unreleased at teardown: a stream worker was still active.");
		}
		ds_texture_cache_singleton = nullptr;
	}
	return fully_joined;
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
void ds_debug_replay_teardown_order(bool &r_cache_freed, bool &r_join_before_cache) {
	s_probe_join_before_cache = false;
	ds_teardown_stream_and_cache(false, r_cache_freed);
	r_join_before_cache = s_probe_join_before_cache;
	UtilityFunctions::print("[DSGD-PROBE] replay_cache_delete_decision would_delete=",
			r_cache_freed ? 1 : 0, " join_before_cache=", r_join_before_cache ? 1 : 0);
}
#endif

void uninitialize_directstorage_accelerator_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) {
		return;
	}

	// Stop uncached-texture destructors from posting render-thread work before
	// any singleton is torn down. Their RIDs die with the device.
	DSTextureOwner::shutdown();

	if (ds_resource_format_loader.is_valid()) {
		ResourceLoader::get_singleton()->remove_resource_format_loader(ds_resource_format_loader);
		ds_resource_format_loader.unref();
	}

	Engine *engine = Engine::get_singleton();
	if (engine) {
		if (engine->has_singleton("DSTextureCache")) {
			engine->unregister_singleton("DSTextureCache");
		}
		if (engine->has_singleton("DSProfiler")) {
			engine->unregister_singleton("DSProfiler");
		}
		if (engine->has_singleton("DSErrorHandler")) {
			engine->unregister_singleton("DSErrorHandler");
		}
		if (engine->has_singleton("DSContext")) {
			engine->unregister_singleton("DSContext");
		}
	}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	{
		DSStreamDriver *probe_driver = ds_context_singleton ? ds_context_singleton->get_stream_driver() : nullptr;
		UtilityFunctions::print("[DSGD-PROBE] teardown_start initialized=",
				ds_context_singleton ? (ds_context_singleton->is_initialized() ? 1 : 0) : -1,
				" driver=", probe_driver ? 1 : 0,
				" active_tasks=", DSStreamDriver::_debug_active_execute_tasks_for_testing(),
				" last_shutdown_leaked=", DSStreamDriver::_debug_last_shutdown_leaked_for_testing() ? 1 : 0);
	}
#endif

	// Join the stream coordinator's workers before freeing the cache they may
	// be polling. The full shutdown_ds() still runs below, after the cache
	// destructor, so the preloader RID-deferral contract is unchanged.
	bool stream_tasks_reaped = true;
	bool cache_released_probe = false;
	if (ds_context_singleton) {
		stream_tasks_reaped = ds_teardown_stream_and_cache(true, cache_released_probe);
	}
	(void)cache_released_probe;
	if (ds_profiler_singleton) {
		memdelete(ds_profiler_singleton);
		ds_profiler_singleton = nullptr;
	}
	if (ds_error_handler_singleton) {
		memdelete(ds_error_handler_singleton);
		ds_error_handler_singleton = nullptr;
	}

	// DirectStorage must be shut down BEFORE the flush below. The deferred
	// queue only holds RIDs that were held back because a request still
	// targeted them, so freeing them while the backend is live is exactly the
	// use-after-free the queue exists to avoid. shutdown_ds() is idempotent
	// (the destructor calls it again) and was_last_shutdown_clean() reports
	// whether its drain actually completed.
	bool ds_drain_clean = true;
	if (ds_context_singleton) {
		ds_context_singleton->shutdown_ds();
		ds_drain_clean = ds_context_singleton->was_last_shutdown_clean();
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
		UtilityFunctions::print("[DSGD-PROBE] after_shutdown_ds leaked=",
				DSStreamDriver::_debug_last_shutdown_leaked_for_testing() ? 1 : 0,
				" active_tasks=", DSStreamDriver::_debug_active_execute_tasks_for_testing());
#endif
		if (stream_tasks_reaped) {
			memdelete(ds_context_singleton);
		} else {
			// A leaked stream worker can still call DSContext::get_singleton().
			// Keep the singleton object alive for the life of the process,
			// matching the abandoned backend and leaked cache contract, and
			// only drop ownership.
			UtilityFunctions::push_warning("[DirectStorage] DSContext left unreleased at teardown: a stream worker survived the join timeout. This is a deliberate leak.");
		}
		ds_context_singleton = nullptr;
	}
	// Every process-wide D3D12 reference must be dropped here, while the engine is
	// alive and the loader lock is NOT held. Left to static destruction it would
	// run inside DLL_PROCESS_DETACH, where Release() destroys the D3D12 object
	// under the loader lock and the driver deadlocks.
#ifdef _WIN32
	ds_win32_release_static_d3d12_state();
#endif
	// The cache destructor (clear) can defer RIDs behind an in-flight request.
	// Nothing is writing any more, so release them here rather than letting
	// RenderingDevice::finalize report them as leaked. A drain timeout leaves
	// the queue untouched on purpose. (#0126 drain hardening)
	DSTextureCache::flush_deferred_rid_releases(ds_drain_clean);
}

extern "C" {
GDExtensionBool GDE_EXPORT directstorage_accelerator_init(GDExtensionInterfaceGetProcAddress p_get_proc_address, const GDExtensionClassLibraryPtr p_library, GDExtensionInitialization *r_initialization) {
	godot::GDExtensionBinding::InitObject init_obj(p_get_proc_address, p_library, r_initialization);

	init_obj.register_initializer(initialize_directstorage_accelerator_module);
	init_obj.register_terminator(uninitialize_directstorage_accelerator_module);
	init_obj.set_minimum_library_initialization_level(MODULE_INITIALIZATION_LEVEL_SCENE);

	return init_obj.init();
}
}
