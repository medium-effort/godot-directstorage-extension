// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "ds_context.h"
#include "ds_cpu_budget.h"
#include "ds_error_handler.h"
#include "ds_log.h"
#include "ds_profiler.h"
#include "ds_request_budget.h"
#include "ds_settings.h"
#include "ds_zstd_gate.h"
#include "../integration/ds_preloader.h"
#include "../integration/ds_stream_driver.h"
#include "../integration/ds_texture_cache.h"
#include "../platform/fallback/ds_fallback_backend.h"
#include "../formats/dstex_format.h"
#include "../compression/zstd_codec.h"
#ifdef _WIN32
#include "../platform/win32/ds_win32_backend.h"
#endif

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/thread.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <type_traits>

namespace godot {

#ifdef _WIN32
#include <wrl/client.h>
#include <dxgi.h>
#include <dxgi1_4.h>
Microsoft::WRL::ComPtr<ID3D12Device> ds_win32_get_d3d12_device();
#endif

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
// Test-only adapter classification override for the auto-tune block. Plain
// atomics, never a Godot object at file scope; cleared by the owning test.
std::atomic<bool> g_autotune_adapter_override{ false };
std::atomic<bool> g_autotune_adapter_available{ false };
std::atomic<bool> g_autotune_adapter_integrated{ false };
std::atomic<int64_t> g_autotune_dedicated_vram_mb{ 0 };
#endif

// Upper bound on how long one backend fence wait may hold the backend lifecycle
// reader lock. Shutdown takes that lock exclusively, so this is the worst-case
// delay a quit can suffer because of a single stalled transfer - and the same
// bound applies to any reader queued behind the pending writer.
static constexpr uint32_t COMPLETION_WAIT_SLICE_MS = 250;

// Editor codec benchmark polling bounds. A poll call never blocks on a fence,
// sleep or synchronous submit; deadlines are measured across poll calls.
static constexpr int64_t CODEC_BENCHMARK_BATCH_TIMEOUT_MS = 20000;
static constexpr int64_t CODEC_BENCHMARK_SETTLE_STEP_MS = 500;
static constexpr int64_t CODEC_BENCHMARK_SETTLE_MIN_MS = 2000;
static constexpr int64_t CODEC_BENCHMARK_SETTLE_MAX_MS = 5000;
static constexpr int64_t CODEC_BENCHMARK_DRAIN_ABANDON_MS = 5000;

// The one-shot latch for the SDK-lock re-enable warning. File-scope so a later
// case in the same process can reset it through a DEBUG-only seam; declared in
// every build because the warning itself is emitted in template_release too.
static std::atomic<bool> s_gpu_reenable_warned{ false };

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
// Deterministic observation for the one-shot SDK-lock warning; never bound.
static std::atomic<int64_t> s_live_gpu_reenable_warning_count{ 0 };
#endif

// In template_release (!DEBUG_ENABLED), godot-cpp's RenderingServer::get_singleton()
// passes nullptr to object_get_instance_binding() when RenderingServer is not
// registered yet (e.g. MODULE_INITIALIZATION_LEVEL_SCENE), crashing with 0xC0000005.
static RenderingServer *safe_get_rendering_server() {
	Engine *engine = Engine::get_singleton();
	if (!engine || !engine->has_singleton("RenderingServer")) {
		return nullptr;
	}
	return RenderingServer::get_singleton();
}

static uint64_t ds_startup_ticks_usec() {
	Time *time = Time::get_singleton();
	return time ? static_cast<uint64_t>(time->get_ticks_usec()) : 0;
}

// Derive the flush mode from the thread that actually executes it. The
// DSRuntime gate is a snapshot taken earlier on the main thread: a GPU
// destination staged after that check must not be processed by a worker,
// because the Win32 destination query would need a render-thread handoff.
static bool stream_flush_is_memory_only() {
	if (Thread::is_main_thread()) {
		return false;
	}
	RenderingServer *rs = safe_get_rendering_server();
	return rs == nullptr || !rs->is_on_render_thread();
}

static bool validate_d3d12_rendering_device_active(const String &p_phase) {
#ifdef _WIN32
	RenderingServer *rs = safe_get_rendering_server();
	if (!rs || rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "D3D12 RenderingDevice validation unavailable during " + p_phase + ": D3D12 is not active.");
		return false;
	}

	RenderingDevice *rd = rs->get_rendering_device();
	if (!rd) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "D3D12 RenderingDevice validation unavailable during " + p_phase + ": no RenderingDevice is active.");
		return false;
	}

	// DirectStorage GPU synchronization contract:
	// - Note: This function validates D3D12 driver presence and active RenderingDevice.
	//   It does NOT submit or synchronize GPU command lists; command list synchronization
	//   is managed via ID3D12Fence / DirectStorage completion fences and call_on_render_thread().
	// - DirectStorage SDK requirement: destination resources for GPU decompression
	//   (DSTORAGE_DESTINATION_MULTIPLE_SUBRESOURCES / buffer destinations)
	//   MUST be in D3D12_RESOURCE_STATE_COMMON before DirectStorage writes to them.
	// - Transfers write directly into D3D12 resources on the DirectStorage queue and are
	//   synchronized via ID3D12Fence / IDStorageQueue completion fences.
	return true;
#else
	UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "D3D12 RenderingDevice validation unavailable during " + p_phase + ": platform is not Windows.");
	return false;
#endif
}

DSContext *DSContext::singleton = nullptr;
std::once_flag DSContext::support_probe_once;
bool DSContext::supported_probe_result = false;

DSContext *DSContext::get_singleton() {
	return singleton;
}

DSContext::DSContext() {
	if (singleton == nullptr) {
		singleton = this;
	}
	for (std::atomic<uint64_t> &slot : loader_fallbacks) {
		slot.store(0, std::memory_order_relaxed);
	}
	for (size_t i = 0; i < runtime_codec_routes.size(); i++) {
		runtime_codec_routes[i].store(CODEC_ROUTE_UNSET, std::memory_order_relaxed);
		configured_codec_routes[i].store(CODEC_ROUTE_DEFAULT, std::memory_order_relaxed);
	}
}

DSContext::~DSContext() {
	shutdown_ds();
	if (singleton == this) {
		singleton = nullptr;
	}
}

void DSContext::evict_old_reports_if_needed_locked() {
	while (request_execution_reports.size() > (int)MAX_EXECUTION_REPORTS && !report_order.empty()) {
		int64_t request_id = report_order.front();
		if (pending_request_ids.count(request_id) > 0) {
			break;
		}
		std::unordered_map<int64_t, Ref<DSRequest>>::const_iterator tracked_it = tracked_requests.find(request_id);
		if (tracked_it != tracked_requests.end() && tracked_it->second.is_valid()) {
			DSRequest::Status st = tracked_it->second->get_status();
			if (st != DSRequest::STATUS_COMPLETED && st != DSRequest::STATUS_FAILED) {
				break;
			}
		}
		report_order_map.erase(request_id);
		report_order.pop_front();
		request_execution_reports.erase(request_id);
		tracked_requests.erase(request_id);
	}
	// Observability for the 32768-cap risk: eviction legitimately blocks on
	// pending/in-flight IDs (they must not be freed). If the list is still
	// over capacity here, growth is unbounded until those requests terminate.
	// Verbose-only to avoid spamming the main-thread flush path per request.
	if (request_execution_reports.size() > (int)MAX_EXECUTION_REPORTS) {
		UtilityFunctions::print_verbose(String(dsgd_log::EXTENSION_PREFIX) + "Execution reports over cap (", (int64_t)request_execution_reports.size(), " > ", (int64_t)MAX_EXECUTION_REPORTS, ") with pending/in-flight IDs blocking eviction; growth bounded by request termination.");
	}
}

void DSContext::remove_report_locked(int64_t p_request_id) {
	request_execution_reports.erase(p_request_id);
	tracked_requests.erase(p_request_id);
	auto map_it = report_order_map.find(p_request_id);
	if (map_it != report_order_map.end()) {
		report_order.erase(map_it->second);
		report_order_map.erase(map_it);
	}
}

void DSContext::count_stream_request_terminal(const Ref<DSRequest> &p_request) {
	// Takes stream_mutex only; safe both inside finalize_completed_reports_locked
	// (context_mutex held, order context -> stream) and on its own.
	if (p_request.is_null()) {
		return;
	}
	uint64_t tag = p_request->get_cancellation_tag();
	std::lock_guard<std::mutex> stream_lock(stream_mutex);
	std::unordered_map<uint64_t, StreamTagInfo>::iterator it = stream_tags.find(tag);
	if (it != stream_tags.end()) {
		it->second.completed++;
	}
}

void DSContext::finalize_completed_reports_locked() {
	for (std::unordered_map<int64_t, Ref<DSRequest>>::iterator it = tracked_requests.begin(); it != tracked_requests.end();) {
		Ref<DSRequest> request = it->second;
		DSRequest::Status status = request->get_status();
		if (status != DSRequest::STATUS_COMPLETED && status != DSRequest::STATUS_FAILED) {
			++it;
			continue;
		}
		if (request->is_gpu_in_flight()) {
			uint64_t cancel_time = request->get_cancel_timestamp_usec();
			if (cancel_time > 0 && Time::get_singleton()) {
				uint64_t now_us = Time::get_singleton()->get_ticks_usec();
				if (now_us > cancel_time && (now_us - cancel_time) > 5000000ULL) {
					UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Context: GPU cancellation retirement timed out (>5.0s, GPU hang/TDR). Force-finalizing request.");
					request->set_gpu_in_flight(false);
				} else {
					++it;
					continue;
				}
			} else {
				++it;
				continue;
			}
		}

		int64_t request_id = it->first;
		Dictionary report = request_execution_reports.get(request_id, Dictionary());
		if (report.size() > 0) {
			const bool gpu_decompression_pending = report.get("gpu_decompression_pending", false);
			// Attribution uses the state captured at submission, not the live
			// toggle at completion: a request that really used GPU decompression
			// stays attributed to it after an in-game preset change.
			const bool submitted_with_gpu = report.has("submitted_with_gpu_decompression")
					? static_cast<bool>(report["submitted_with_gpu_decompression"])
					: gpu_decompression_pending;
			report["gpu_decompression_pending"] = false;
			const bool used_gpu = submitted_with_gpu && status == DSRequest::STATUS_COMPLETED &&
					String(report.get("actual_backend", "None")) == "Win32DirectStorage";
			report["was_gpu_decompression_used"] = used_gpu;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
			if (submitted_with_gpu) {
				last_finalized_gpu_attribution.store(used_gpu ? 1 : 0, std::memory_order_release);
			}
#endif
			request_execution_reports[request_id] = report;
		}
		count_stream_request_terminal(request);
		request_execution_reports.erase(request_id);
		auto map_it = report_order_map.find(request_id);
		if (map_it != report_order_map.end()) {
			report_order.erase(map_it->second);
			report_order_map.erase(map_it);
		}
		it = tracked_requests.erase(it);
	}
}

bool DSContext::is_supported() const {
	{
		std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
		if (active_backend) {
			return active_backend->get_name() == "Win32DirectStorage";
		}
	}
	std::call_once(support_probe_once, []() {
#ifdef _WIN32
		DSContext::supported_probe_result = Win32Backend::probe_system_support();
#else
		DSContext::supported_probe_result = false;
#endif
	});
	return supported_probe_result;
}

bool DSContext::is_d3d12_backend() const {
	if (!is_supported()) {
		return false;
	}
#ifdef _WIN32
	RenderingServer *rs = safe_get_rendering_server();
	if (!rs || rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
		return false;
	}
	RenderingDevice *rd = rs->get_rendering_device();
	return rd != nullptr;
#else
	return false;
#endif
}

bool DSContext::is_initialized() const {
	return initialized.load(std::memory_order_acquire);
}

DSContext::InitStatus DSContext::get_init_status() const {
	return init_status.load(std::memory_order_acquire);
}

namespace {

// std::is_atomic is missing from this toolchain's STL, so detect the wrapper
// directly. Used only by the DEBUG/DEV configuration-field type probe.
template <typename T>
struct ds_is_atomic_type : std::false_type {};
template <typename T>
struct ds_is_atomic_type<std::atomic<T>> : std::true_type {};

#ifdef _WIN32
// File-scope so an epoch change can drop the cached result. The early returns
// below are still not latched: "no renderer yet" or "no device yet" is not an
// answer, so a later call must be able to ask again.
static std::mutex s_support_cache_mutex;
static DSTORAGE_COMPRESSION_SUPPORT s_cached_support = DSTORAGE_COMPRESSION_SUPPORT_NONE;
static bool s_support_cached = false;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
static std::atomic<int64_t> s_support_cache_reset_count{ 0 };
#endif

static DSTORAGE_COMPRESSION_SUPPORT query_gpu_decompression_support(uint16_t p_queue_capacity) {
	// Guarded, and deliberately not latched on the early returns below: "no renderer
	// yet" or "no device yet" is not an answer, so a later call must be able to ask
	// again. An unguarded pair of statics here let two callers race on the cache.
	{
		std::lock_guard<std::mutex> lock(s_support_cache_mutex);
		if (s_support_cached) {
			return s_cached_support;
		}
	}

	RenderingServer *rs = safe_get_rendering_server();
	if (!rs || rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
		return DSTORAGE_COMPRESSION_SUPPORT_NONE;
	}

	RenderingDevice *rd = rs->get_rendering_device();
	if (!rd) {
		return DSTORAGE_COMPRESSION_SUPPORT_NONE;
	}

	Microsoft::WRL::ComPtr<ID3D12Device> d3d12_device = ds_win32_get_d3d12_device();
	if (!d3d12_device) {
		return DSTORAGE_COMPRESSION_SUPPORT_NONE;
	}

	HMODULE core_module = GetModuleHandleW(L"dstoragecore.dll");
	HMODULE dstorage_module = GetModuleHandleW(L"dstorage.dll");
	bool release_core_module = false;
	bool release_dstorage_module = false;
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if ((!core_module || !dstorage_module) && ps) {
		// Same loader and search order as Win32Backend: addon bin first
		// (editor/dev), then the executable directory (exported games, flat DLLs).
		PackedStringArray search_dirs = Win32Backend::get_runtime_search_dirs();
		for (int i = 0; i < search_dirs.size(); i++) {
			if (core_module && dstorage_module) {
				break;
			}
			String bin_dir = search_dirs[i];
			if (!core_module) {
				core_module = Win32Backend::load_runtime_module(bin_dir, "dstoragecore.dll");
				release_core_module = core_module != nullptr;
			}
			if (!dstorage_module) {
				dstorage_module = Win32Backend::load_runtime_module(bin_dir, "dstorage.dll");
				release_dstorage_module = dstorage_module != nullptr;
			}
		}
	}

	DSTORAGE_COMPRESSION_SUPPORT support = DSTORAGE_COMPRESSION_SUPPORT_NONE;
	if (dstorage_module) {
		Win32Backend::apply_dstorage_configuration();
		using DStorageGetFactoryFunction = HRESULT(WINAPI *)(REFIID, void **);
		DStorageGetFactoryFunction get_factory = reinterpret_cast<DStorageGetFactoryFunction>(GetProcAddress(dstorage_module, "DStorageGetFactory"));
		IDStorageFactory *factory = nullptr;
		if (get_factory && SUCCEEDED(get_factory(__uuidof(IDStorageFactory), reinterpret_cast<void **>(&factory))) && factory) {
			DSTORAGE_QUEUE_DESC queue_desc = {};
			queue_desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
			queue_desc.Capacity = MAX(static_cast<uint16_t>(DSTORAGE_MIN_QUEUE_CAPACITY), p_queue_capacity);
			queue_desc.Capacity = MIN(static_cast<uint16_t>(DSTORAGE_MAX_QUEUE_CAPACITY), queue_desc.Capacity);
			queue_desc.Priority = DSTORAGE_PRIORITY_NORMAL;
			queue_desc.Name = "DirectStorageCapabilityReport";
			queue_desc.Device = d3d12_device.Get();

			IDStorageQueue1 *queue = nullptr;
			if (SUCCEEDED(factory->CreateQueue(&queue_desc, __uuidof(IDStorageQueue1), reinterpret_cast<void **>(&queue))) && queue) {
				IDStorageQueue2 *queue2 = nullptr;
				if (SUCCEEDED(queue->QueryInterface(__uuidof(IDStorageQueue2), reinterpret_cast<void **>(&queue2))) && queue2) {
					support = queue2->GetCompressionSupport(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE);
					queue2->Close();
					queue2->Release();
				} else {
					queue->Close();
				}
				queue->Release();
			}
			factory->Release();
		}
	}

	if (release_dstorage_module) {
		// The settings live in the module instance. Dropping only this reference does not
		// discard them while another owner still has the module loaded, so the release -
		// not a marker reset - is what decides whether they survived.
		Win32Backend::release_runtime_module(dstorage_module);
	}
	if (release_core_module) {
		FreeLibrary(core_module);
	}
	{
		std::lock_guard<std::mutex> lock(s_support_cache_mutex);
		s_cached_support = support;
		s_support_cached = true;
	}
	return support;
}

struct DSD3D12AdapterProbe {
	// NOTE: no Godot types here. This struct lives in static storage and
	// is constructed at DLL load, before the GDExtension interface
	// exists — a godot::String member would crash in DllMain (Error
	// 1114). UTF-8 bytes only; converted to String at call time.
	bool available = false;
	std::string adapter_name;
	uint32_t vendor_id = 0;
	uint32_t device_id = 0;
	uint64_t dedicated_bytes = 0;
	uint64_t shared_bytes = 0;
	bool software_adapter = false;
	bool is_uma = false;
	bool is_cache_coherent_uma = false;
	bool integrated_guess = false;
};

static DSD3D12AdapterProbe s_adapter_probe;
static std::mutex s_adapter_probe_mutex;
static bool s_adapter_probe_finalized = false;

static String ds_adapter_vendor_name(uint32_t p_vendor_id) {
	switch (p_vendor_id) {
		case 0x10DE:
			return "NVIDIA";
		case 0x1002:
			return "AMD";
		case 0x8086:
			return "Intel";
		case 0x1414:
			return "Microsoft (WARP/software)";
		case 0x5143:
			return "Qualcomm";
		default:
			return "Unknown";
	}
}

static void probe_d3d12_adapter_locked() {
	if (s_adapter_probe.available || s_adapter_probe_finalized) {
		return;
	}

	RenderingServer *rs = safe_get_rendering_server();
	if (!rs) {
		// RenderingServer not registered yet (e.g. MODULE_INITIALIZATION_LEVEL_SCENE).
		// Do not cache finalized=true so subsequent calls re-probe once it is up.
		return;
	}
	if (rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
		// Permanently finalized: active driver is Vulkan/OpenGL, D3D12 device will never exist.
		s_adapter_probe = DSD3D12AdapterProbe();
		s_adapter_probe_finalized = true;
		return;
	}

	Microsoft::WRL::ComPtr<ID3D12Device> device = ds_win32_get_d3d12_device();
	if (!device) {
		// D3D12 device not created or acquired yet. Do not cache available=false so
		// subsequent calls (e.g. at initialize_ds_locked) re-probe when the device is up.
		return;
	}

	DSD3D12AdapterProbe info;
	// Direct D3D12 hardware architecture query: arch.UMA == TRUE is the
	// authoritative hardware indicator of unified memory architecture (APU /
	// integrated GPU sharing physical RAM with CPU), immune to BIOS-carved
	// dedicated video memory reservations (e.g. AMD APUs reporting 2GB VRAM).
	D3D12_FEATURE_DATA_ARCHITECTURE1 arch1 = {};
	if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch1, sizeof(arch1)))) {
		info.is_uma = (arch1.UMA == TRUE);
		info.is_cache_coherent_uma = (arch1.CacheCoherentUMA == TRUE);
	} else {
		D3D12_FEATURE_DATA_ARCHITECTURE arch0 = {};
		if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch0, sizeof(arch0)))) {
			info.is_uma = (arch0.UMA == TRUE);
			info.is_cache_coherent_uma = (arch0.CacheCoherentUMA == TRUE);
		}
	}
	// Match Godot's exact device by LUID so multi-GPU systems report the
	// adapter actually in use, not default adapter #0.
	LUID luid = device->GetAdapterLuid();
	IDXGIFactory *factory = nullptr;
	if (FAILED(CreateDXGIFactory(__uuidof(IDXGIFactory), reinterpret_cast<void **>(&factory))) || !factory) {
		info.available = true;
		info.integrated_guess = info.is_uma;
		s_adapter_probe = info;
		return;
	}
	for (UINT i = 0;; i++) {
		IDXGIAdapter *candidate = nullptr;
		if (FAILED(factory->EnumAdapters(i, &candidate)) || !candidate) {
			break;
		}
		DXGI_ADAPTER_DESC desc = {};
		bool is_match = SUCCEEDED(candidate->GetDesc(&desc)) &&
				desc.AdapterLuid.HighPart == luid.HighPart &&
				desc.AdapterLuid.LowPart == luid.LowPart;
		candidate->Release();
		if (!is_match) {
			continue;
		}
		char utf8[128] = {};
		WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8, sizeof(utf8), nullptr, nullptr);
		info.available = true;
		info.adapter_name = utf8;
		info.vendor_id = desc.VendorId;
		info.device_id = desc.DeviceId;
		info.dedicated_bytes = desc.DedicatedVideoMemory;
		info.shared_bytes = desc.SharedSystemMemory;
		info.software_adapter = (desc.VendorId == 0x1414);
		// An adapter is integrated if D3D12 reports UMA == TRUE, or fallback
		// heuristic: <1 GiB dedicated VRAM on non-software adapters.
		info.integrated_guess = !info.software_adapter &&
				(info.is_uma || desc.DedicatedVideoMemory < (1024ULL * 1024ULL * 1024ULL));
		break;
	}
	factory->Release();
	if (!info.available) {
		info.available = true;
		info.integrated_guess = info.is_uma;
	}
	s_adapter_probe = info;
}

static const DSD3D12AdapterProbe &query_d3d12_adapter() {
	std::lock_guard<std::mutex> lock(s_adapter_probe_mutex);
	if (!s_adapter_probe.available && !s_adapter_probe_finalized) {
		probe_d3d12_adapter_locked();
	}
	return s_adapter_probe;
}

struct DSDXGIVramBudget {
	bool available = false;
	uint64_t current_usage = 0;
	uint64_t budget = 0;
	uint64_t non_local_usage = 0;
	uint64_t non_local_budget = 0;
};

// Read-only DXGI QueryVideoMemoryInfo snapshot for the exact adapter Godot
// runs on (matched by adapter LUID like probe_d3d12_adapter_locked). Stateless
// per call: every COM reference is released before returning, so there is no
// cached pointer or new lifetime/threading contract. Diagnostic use only; not
// intended for per-frame calls.
static DSDXGIVramBudget query_dxgi_vram_budget() {
	DSDXGIVramBudget info;
	RenderingServer *rs = safe_get_rendering_server();
	if (!rs || rs->get_current_rendering_driver_name().to_lower() != "d3d12") {
		return info;
	}
	Microsoft::WRL::ComPtr<ID3D12Device> device = ds_win32_get_d3d12_device();
	if (!device) {
		return info;
	}
	const LUID luid = device->GetAdapterLuid();
	IDXGIFactory *factory = nullptr;
	if (FAILED(CreateDXGIFactory(__uuidof(IDXGIFactory), reinterpret_cast<void **>(&factory))) || !factory) {
		return info;
	}
	for (UINT i = 0;; i++) {
		IDXGIAdapter *candidate = nullptr;
		if (FAILED(factory->EnumAdapters(i, &candidate)) || !candidate) {
			break;
		}
		DXGI_ADAPTER_DESC desc = {};
		const bool is_match = SUCCEEDED(candidate->GetDesc(&desc)) &&
				desc.AdapterLuid.HighPart == luid.HighPart &&
				desc.AdapterLuid.LowPart == luid.LowPart;
		if (!is_match) {
			candidate->Release();
			continue;
		}
		IDXGIAdapter3 *adapter3 = nullptr;
		const HRESULT qi = candidate->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void **>(&adapter3));
		candidate->Release();
		if (SUCCEEDED(qi) && adapter3) {
			DXGI_QUERY_VIDEO_MEMORY_INFO local = {};
			DXGI_QUERY_VIDEO_MEMORY_INFO non_local = {};
			if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
					SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non_local))) {
				info.available = true;
				info.current_usage = static_cast<uint64_t>(local.CurrentUsage);
				info.budget = static_cast<uint64_t>(local.Budget);
				info.non_local_usage = static_cast<uint64_t>(non_local.CurrentUsage);
				info.non_local_budget = static_cast<uint64_t>(non_local.Budget);
			}
			adapter3->Release();
		}
		break;
	}
	factory->Release();
	return info;
}
#endif

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
// Test-only Zstd tier override; -1 restores the live backend query. Cross-platform
// so the tier gating can be unit-tested on a headless/FallbackBackend host.
static std::atomic<int> s_zstd_support_tier_override{ -1 };
static std::atomic<int64_t> s_zstd_tier_public_lock_calls{ 0 };
static std::atomic<int64_t> s_zstd_enqueue_requests{ 0 };
static std::atomic<int64_t> s_memory_enqueue_requests{ 0 };
static std::atomic<bool> s_zstd_request_path_forced_disallowed{ false };
#endif

// Per-codec route slot index (NONE=0, GDEFLATE=1, ZSTD=2), or -1 for invalid.
static int codec_route_slot_for_format(int p_format) {
	switch (p_format) {
		case DSRequest::COMPRESSION_NONE:
			return 0;
		case DSRequest::COMPRESSION_GDEFLATE:
			return 1;
		case DSRequest::COMPRESSION_ZSTD:
			return 2;
		default:
			return -1;
	}
}

static bool codec_route_is_valid(int p_route) {
	return p_route >= DSContext::CODEC_ROUTE_DEFAULT && p_route <= DSContext::CODEC_ROUTE_CPU;
}

// Reads dsgd_extension/<p_suffix> as "default"/"gpu"/"cpu" or 0/1/2.
// Invalid values are warned once per init read and fall back to DEFAULT.
static int codec_route_setting(const char *p_suffix) {
	if (!dsgd_settings::has_setting(p_suffix, p_suffix)) {
		return DSContext::CODEC_ROUTE_DEFAULT;
	}
	const Variant value = dsgd_settings::get_setting(p_suffix, p_suffix);
	if (value.get_type() == Variant::INT) {
		const int64_t route = static_cast<int64_t>(value);
		if (route >= DSContext::CODEC_ROUTE_DEFAULT && route <= DSContext::CODEC_ROUTE_CPU) {
			return static_cast<int>(route);
		}
		UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Invalid " +
				dsgd_settings::key(p_suffix) + " value " + String::num_int64(route) +
				"; expected default/gpu/cpu. Using default.");
		return DSContext::CODEC_ROUTE_DEFAULT;
	}
	if (value.get_type() == Variant::STRING) {
		const String route = String(value).strip_edges().to_lower();
		if (route == "default") {
			return DSContext::CODEC_ROUTE_DEFAULT;
		}
		if (route == "gpu") {
			return DSContext::CODEC_ROUTE_GPU;
		}
		if (route == "cpu") {
			return DSContext::CODEC_ROUTE_CPU;
		}
		UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Invalid " +
				dsgd_settings::key(p_suffix) + " value '" + String(value) +
				"'; expected default/gpu/cpu. Using default.");
		return DSContext::CODEC_ROUTE_DEFAULT;
	}
	UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Invalid " +
			dsgd_settings::key(p_suffix) + " type; expected string default/gpu/cpu. Using default.");
	return DSContext::CODEC_ROUTE_DEFAULT;
}

} // namespace

void DSContext::clear_gpu_decompression_support_cache() {
#ifdef _WIN32
	{
		std::lock_guard<std::mutex> lock(s_support_cache_mutex);
		s_support_cached = false;
		s_cached_support = DSTORAGE_COMPRESSION_SUPPORT_NONE;
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_support_cache_reset_count.fetch_add(1, std::memory_order_release);
#endif
#endif
}

bool DSContext::is_gpu_decompression_available() const {
	return get_gpu_decompression_support_tier() > 0;
}

bool DSContext::is_gpu_decompression_enabled() const {
	// An SDK instance configured with GPU decompression off cannot be flipped
	// back on without a fresh initialize(), even if the user setting changed.
	return !backend_gpu_decompression_locked_off.load(std::memory_order_acquire) &&
			is_gpu_decompression_available() && !disable_gpu_decompression.load();
}

void DSContext::set_prefer_gpu(bool p_prefer_gpu) {
	prefer_gpu.store(p_prefer_gpu, std::memory_order_release);
}

bool DSContext::get_prefer_gpu() const {
	return prefer_gpu.load(std::memory_order_acquire);
}

Error DSContext::set_codec_route(int p_compression_format, int p_route) {
	const int slot = codec_route_slot_for_format(p_compression_format);
	if (slot < 0 || !codec_route_is_valid(p_route)) {
		return ERR_INVALID_PARAMETER;
	}
	runtime_codec_routes[slot].store(p_route, std::memory_order_release);
	return OK;
}

int DSContext::get_codec_route(int p_compression_format) const {
	const int slot = codec_route_slot_for_format(p_compression_format);
	if (slot < 0) {
		return CODEC_ROUTE_DEFAULT;
	}
	const int runtime = runtime_codec_routes[slot].load(std::memory_order_acquire);
	if (runtime != CODEC_ROUTE_UNSET) {
		return runtime;
	}
	return configured_codec_routes[slot].load(std::memory_order_acquire);
}

Error DSContext::clear_codec_route(int p_compression_format) {
	const int slot = codec_route_slot_for_format(p_compression_format);
	if (slot < 0) {
		return ERR_INVALID_PARAMETER;
	}
	runtime_codec_routes[slot].store(CODEC_ROUTE_UNSET, std::memory_order_release);
	return OK;
}

void DSContext::clear_codec_routes() {
	for (size_t i = 0; i < runtime_codec_routes.size(); i++) {
		runtime_codec_routes[i].store(CODEC_ROUTE_UNSET, std::memory_order_release);
	}
}

bool DSContext::is_gpu_route_available_for(int p_compression_format) const {
	if (!is_initialized() || !is_d3d12_backend()) {
		return false;
	}
	if (p_compression_format == DSRequest::COMPRESSION_NONE) {
		return is_gpu_decompression_enabled() ||
				is_gpu_decompression_enabled_for(DSRequest::COMPRESSION_ZSTD);
	}
	if (p_compression_format == DSRequest::COMPRESSION_GDEFLATE ||
			p_compression_format == DSRequest::COMPRESSION_ZSTD) {
		return is_gpu_decompression_enabled_for(p_compression_format);
	}
	return false;
}

int DSContext::get_effective_codec_route(int p_compression_format) const {
	if (codec_route_slot_for_format(p_compression_format) < 0) {
		return CODEC_ROUTE_DEFAULT;
	}
	if (!is_initialized() || !is_d3d12_backend() || !get_prefer_gpu() ||
			!is_gpu_route_available_for(p_compression_format)) {
		return CODEC_ROUTE_CPU;
	}
	const int route = get_codec_route(p_compression_format);
	if (route == CODEC_ROUTE_CPU) {
		return CODEC_ROUTE_CPU;
	}
	if (route == CODEC_ROUTE_GPU) {
		return CODEC_ROUTE_GPU;
	}
	if (p_compression_format == DSRequest::COMPRESSION_ZSTD &&
			get_compression_support_tier(DSRequest::COMPRESSION_ZSTD) < 3) {
		return CODEC_ROUTE_CPU;
	}
	return CODEC_ROUTE_GPU;
}

int DSContext::resolve_codec_route_for_payload(int p_compression_format, bool p_context_allows_gpu) const {
	if (codec_route_slot_for_format(p_compression_format) < 0) {
		return CODEC_ROUTE_DEFAULT;
	}
	// Session-wide destination preference is a hard gate above any explicit
	// codec route or per-call payload gate, matching get_effective_codec_route().
	if (!get_prefer_gpu()) {
		return CODEC_ROUTE_CPU;
	}
	const int route = get_codec_route(p_compression_format);
	if (route == CODEC_ROUTE_CPU) {
		return CODEC_ROUTE_CPU;
	}
	const bool gpu_available = is_gpu_route_available_for(p_compression_format);
	if (route == CODEC_ROUTE_GPU) {
		return (p_context_allows_gpu && gpu_available) ? CODEC_ROUTE_GPU : CODEC_ROUTE_CPU;
	}
	if (!p_context_allows_gpu || !gpu_available) {
		return CODEC_ROUTE_CPU;
	}
	if (p_compression_format == DSRequest::COMPRESSION_ZSTD &&
			get_compression_support_tier(DSRequest::COMPRESSION_ZSTD) < 3) {
		return CODEC_ROUTE_CPU;
	}
	return CODEC_ROUTE_DEFAULT;
}

int DSContext::get_gpu_decompression_support_tier() const {
#ifdef _WIN32
	if (!is_d3d12_backend()) {
		return 0;
	}

	DSTORAGE_COMPRESSION_SUPPORT support = query_gpu_decompression_support(queue_capacity.load());
	if ((support & DSTORAGE_COMPRESSION_SUPPORT_GPU_OPTIMIZED) != 0) {
		return 2;
	}
	if ((support & DSTORAGE_COMPRESSION_SUPPORT_GPU_FALLBACK) != 0) {
		return 1;
	}
#endif
	return 0;
}

int DSContext::get_zstd_support_tier_locked() const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	const int forced_tier = s_zstd_support_tier_override.load(std::memory_order_acquire);
	if (forced_tier >= 0) {
		return forced_tier;
	}
#endif
	if (!initialized.load(std::memory_order_acquire) ||
			shut_down.load(std::memory_order_acquire) || !active_backend) {
		return 0;
	}
	return active_backend->get_zstd_support_tier();
}

int DSContext::get_compression_support_tier_locked(int p_format) const {
	if (p_format != DSRequest::COMPRESSION_GDEFLATE && p_format != DSRequest::COMPRESSION_ZSTD) {
		return 0;
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (p_format == DSRequest::COMPRESSION_ZSTD) {
		const int forced_tier = s_zstd_support_tier_override.load(std::memory_order_acquire);
		if (forced_tier >= 0) {
			return forced_tier;
		}
	}
#endif
	if (!initialized.load(std::memory_order_acquire) ||
			shut_down.load(std::memory_order_acquire) || !active_backend) {
		return 0;
	}
	return active_backend->get_compression_support_tier(p_format);
}

int DSContext::get_compression_support_tier(int p_format) const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	return get_compression_support_tier_locked(p_format);
}

bool DSContext::is_gpu_decompression_enabled_for_locked(int p_format) const {
	if (p_format != DSRequest::COMPRESSION_GDEFLATE && p_format != DSRequest::COMPRESSION_ZSTD) {
		return false;
	}
	if (backend_gpu_decompression_locked_off.load(std::memory_order_acquire) ||
			disable_gpu_decompression.load(std::memory_order_acquire)) {
		return false;
	}
	const int tier = get_compression_support_tier_locked(p_format);
	if (tier < 2) {
		return false;
	}
	if (p_format == DSRequest::COMPRESSION_ZSTD) {
		return static_cast<bool>(dsgd_settings::get_setting(
				"use_gpu_zstd_decompression", "use_gpu_zstd_decompression", true));
	}
	return true;
}

bool DSContext::is_gpu_decompression_enabled_for(int p_format) const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	return is_gpu_decompression_enabled_for_locked(p_format);
}

int DSContext::get_zstd_support_tier() const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_zstd_tier_public_lock_calls.fetch_add(1, std::memory_order_relaxed);
#endif
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	return get_zstd_support_tier_locked();
}

bool DSContext::is_zstd_request_path_allowed() const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (s_zstd_request_path_forced_disallowed.load(std::memory_order_acquire)) {
		return false;
	}
#endif
	const bool is_win32 = get_active_backend_name() == "Win32DirectStorage";
	if (!is_win32) {
		// FallbackBackend decodes Zstd on its CPU request path; only the Win32
		// Zstd queue family needs the GPU/setting gate. "None" preserves the
		// historic prewarm behavior (do not skip before the context initializes).
		return ds_zstd_request_path_allowed(false, false, false, 0, true);
	}
	const bool enabled_for_zstd = is_gpu_decompression_enabled_for(DSRequest::COMPRESSION_ZSTD);
	return ds_zstd_request_path_allowed(true, is_d3d12_backend(), enabled_for_zstd,
			get_compression_support_tier(DSRequest::COMPRESSION_ZSTD), true);
}

String DSContext::get_compression_queue_type(int p_format) const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) ||
			shut_down.load(std::memory_order_acquire) || !active_backend) {
		return "none";
	}
	return active_backend->get_compression_queue_type(p_format);
}

String DSContext::get_gpu_decompression_queue_type() const {
#ifdef _WIN32
	if (!is_d3d12_backend()) {
		return "none";
	}
	DSTORAGE_COMPRESSION_SUPPORT support = query_gpu_decompression_support(queue_capacity.load());
	if ((support & DSTORAGE_COMPRESSION_SUPPORT_USES_COMPUTE_QUEUE) != 0) {
		return "compute";
	}
	if ((support & DSTORAGE_COMPRESSION_SUPPORT_USES_COPY_QUEUE) != 0) {
		return "copy";
	}
#endif
	return "none";
}

bool DSContext::is_gpu_decompression_optimized() const {
#ifdef _WIN32
	if (!is_d3d12_backend()) {
		return false;
	}
	DSTORAGE_COMPRESSION_SUPPORT support = query_gpu_decompression_support(queue_capacity.load());
	return (support & DSTORAGE_COMPRESSION_SUPPORT_GPU_OPTIMIZED) != 0;
#else
	return false;
#endif
}

Dictionary DSContext::get_gpu_adapter_info() const {
	Dictionary info;
	info["available"] = false;
	info["adapter_name"] = String("unknown");
	info["adapter_vendor"] = String("Unknown");
	info["vendor_id"] = static_cast<int64_t>(0);
	info["device_id"] = static_cast<int64_t>(0);
	info["dedicated_vram_mb"] = static_cast<int64_t>(0);
	info["shared_system_mb"] = static_cast<int64_t>(0);
	info["software_adapter"] = false;
	info["is_uma"] = false;
	info["is_cache_coherent_uma"] = false;
	info["integrated_gpu_guess"] = false;
#ifdef _WIN32
	const DSD3D12AdapterProbe &probe = query_d3d12_adapter();
	if (!probe.available) {
		return info;
	}
	const uint64_t mib = 1024ULL * 1024ULL;
	info["available"] = true;
	info["adapter_name"] = probe.adapter_name.empty() ? String("unknown") : String(probe.adapter_name.c_str());
	info["adapter_vendor"] = ds_adapter_vendor_name(probe.vendor_id);
	info["vendor_id"] = static_cast<int64_t>(probe.vendor_id);
	info["device_id"] = static_cast<int64_t>(probe.device_id);
	info["dedicated_vram_mb"] = static_cast<int64_t>(probe.dedicated_bytes / mib);
	info["shared_system_mb"] = static_cast<int64_t>(probe.shared_bytes / mib);
	info["software_adapter"] = probe.software_adapter;
	info["is_uma"] = probe.is_uma;
	info["is_cache_coherent_uma"] = probe.is_cache_coherent_uma;
	info["integrated_gpu_guess"] = probe.integrated_guess;
#endif
	return info;
}

bool DSContext::is_integrated_gpu() const {
#ifdef _WIN32
	const DSD3D12AdapterProbe &probe = query_d3d12_adapter();
	return probe.is_uma || probe.integrated_guess;
#else
	return false;
#endif
}

Dictionary DSContext::get_vram_budget_info() const {
	Dictionary info;
	info["available"] = false;
	info["current_usage"] = static_cast<int64_t>(0);
	info["budget"] = static_cast<int64_t>(0);
	info["non_local_usage"] = static_cast<int64_t>(0);
	info["non_local_budget"] = static_cast<int64_t>(0);
#ifdef _WIN32
	const DSDXGIVramBudget budget = query_dxgi_vram_budget();
	if (!budget.available) {
		return info;
	}
	info["available"] = true;
	info["current_usage"] = static_cast<int64_t>(budget.current_usage);
	info["budget"] = static_cast<int64_t>(budget.budget);
	info["non_local_usage"] = static_cast<int64_t>(budget.non_local_usage);
	info["non_local_budget"] = static_cast<int64_t>(budget.non_local_budget);
#endif
	return info;
}

bool DSContext::is_uma() const {
#ifdef _WIN32
	return query_d3d12_adapter().is_uma;
#else
	return false;
#endif
}

int64_t DSContext::get_dedicated_vram_mb() const {
#ifdef _WIN32
	const DSD3D12AdapterProbe &probe = query_d3d12_adapter();
	if (!probe.available) {
		return 0;
	}
	return static_cast<int64_t>(probe.dedicated_bytes / (1024ULL * 1024ULL));
#else
	return 0; // Conservative tier: falls back to the 16 MiB byte cap.
#endif
}

// Stable keys for get_capability_report()["loader_cpu_fallbacks"]. Keep in the
// same order as DSContext::LoaderFallback; a reason added to the enum without a
// name here reports as "unknown".
static const char *ds_loader_fallback_name(int p_reason) {
	static const char *const names[] = {
		"image_texture_opt_in",
		"embedded_in_pck",
		"gpu_disabled",
		"prefer_gpu_disabled",
		"legacy_v1",
		"sub_threads",
		"worker_thread",
		"separate_thread",
		"no_d3d12",
		"no_rendering_device",
		"no_mips",
		"chunk_layout",
		"queue_budget",
		"gpu_failed",
		"single_layer_array",
		"zstd_gpu_unavailable",
		"codec_route_cpu",
		"zstd_tier2_cpu",
	};
	static_assert(sizeof(names) / sizeof(names[0]) == DSContext::LOADER_FALLBACK_COUNT, "loader fallback name table must cover every reason");
	if (p_reason < 0 || p_reason >= DSContext::LOADER_FALLBACK_COUNT) {
		return "unknown";
	}
	return names[p_reason];
}

void DSContext::note_loader_gpu_load(const String &p_path, const String &p_original_path, int32_t p_cache_mode, bool p_prewarmed, bool p_pending, bool p_layered) {
	const uint64_t seq = loader_gpu_loads.fetch_add(1, std::memory_order_relaxed) + 1;
	LoaderGpuLoadTrace entry;
	entry.seq = seq;
	entry.path = p_path;
	entry.original_path = (p_original_path != p_path) ? p_original_path : String();
	entry.cache_mode = p_cache_mode;
	entry.prewarmed = p_prewarmed;
	entry.pending = p_pending;
	entry.layered = p_layered;
	entry.main_thread = Thread::is_main_thread();
	RenderingServer *rs = RenderingServer::get_singleton();
	entry.render_thread = rs != nullptr && rs->is_on_render_thread();
	Time *time_singleton = Time::get_singleton();
	entry.usec = time_singleton != nullptr ? static_cast<uint64_t>(time_singleton->get_ticks_usec()) : 0;
	std::lock_guard<std::mutex> lock(loader_trace_mutex);
	loader_gpu_trace.push_back(entry);
	if (loader_gpu_trace.size() > LOADER_GPU_TRACE_LIMIT) {
		loader_gpu_trace.pop_front();
	}
}

void DSContext::note_loader_cache_hit() {
	loader_cache_hits.fetch_add(1, std::memory_order_relaxed);
}

void DSContext::note_loader_double_load() {
	loader_double_loads.fetch_add(1, std::memory_order_relaxed);
}

void DSContext::note_loader_cpu_fallback(LoaderFallback p_reason, const String &p_path) {
	if (p_reason < 0 || p_reason >= LOADER_FALLBACK_COUNT) {
		return;
	}
	loader_fallbacks[p_reason].fetch_add(1, std::memory_order_relaxed);
	// Thread affinity is the only fallback the user can act on, and the per-load
	// detail stays on print_verbose. Say it once per process (never in the editor,
	// where background thumbnail/preview generation loads on worker threads): a
	// background scene load would otherwise print one line per texture.
	if (p_reason != LOADER_FALLBACK_WORKER_THREAD && p_reason != LOADER_FALLBACK_SEPARATE_THREAD) {
		return;
	}
	Engine *engine = Engine::get_singleton();
	if (engine && engine->is_editor_hint()) {
		return;
	}
	if (loader_thread_fallback_warned.exchange(true, std::memory_order_relaxed)) {
		return;
	}
	const char *reason = p_reason == LOADER_FALLBACK_WORKER_THREAD
			? "this load ran on a worker thread (background/threaded loading)"
			: "the rendering thread is separate from the main thread (rendering/driver/threads/thread_model = Separate)";
	const String first_seen = p_path.is_empty() ? String("") : String(" (first seen on '") + p_path + "')";
	UtilityFunctions::push_warning(
			"DirectStorage: GPU decompression is inactive for this texture load", first_seen, " because ",
			reason, ". Threaded texture loads decompress on the CPU; load on the main thread "
			"under the default thread model, or prewarm with DSPreloader.prewarm_gpu_async(), "
			"to reach the GPU path. Logged once per session; all occurrences are counted in "
			"DSContext.get_loader_stats() / get_capability_report()[\"loader_cpu_fallbacks\"].");
}

Dictionary DSContext::get_loader_stats() const {
	Dictionary stats;
	Dictionary fallback_counts;
	for (int i = 0; i < LOADER_FALLBACK_COUNT; i++) {
		const uint64_t count = loader_fallbacks[i].load(std::memory_order_relaxed);
		if (count > 0) {
			fallback_counts[ds_loader_fallback_name(i)] = static_cast<int64_t>(count);
		}
	}
	const int64_t cache_hits = static_cast<int64_t>(loader_cache_hits.load(std::memory_order_relaxed));
	stats["loader_gpu_loads"] = static_cast<int64_t>(loader_gpu_loads.load(std::memory_order_relaxed));
	stats["loader_hits"] = cache_hits;
	stats["loader_cache_hits"] = cache_hits;
	stats["loader_double_loads"] = static_cast<int64_t>(loader_double_loads.load(std::memory_order_relaxed));
	stats["loader_cpu_fallbacks"] = fallback_counts;
	Array recent_gpu_loads;
	{
		std::lock_guard<std::mutex> lock(loader_trace_mutex);
		if (!loader_gpu_trace.empty()) {
			recent_gpu_loads.resize(static_cast<int64_t>(loader_gpu_trace.size()));
			int64_t index = 0;
			for (const LoaderGpuLoadTrace &entry : loader_gpu_trace) {
				Dictionary item;
				item["seq"] = static_cast<int64_t>(entry.seq);
				item["path"] = entry.path;
				item["original_path"] = entry.original_path;
				item["cache_mode"] = static_cast<int64_t>(entry.cache_mode);
				item["prewarmed"] = entry.prewarmed;
				item["pending"] = entry.pending;
				item["layered"] = entry.layered;
				item["main_thread"] = entry.main_thread;
				item["render_thread"] = entry.render_thread;
				item["usec"] = static_cast<int64_t>(entry.usec);
				recent_gpu_loads.set(index++, item);
			}
		}
	}
	stats["loader_recent_gpu_loads"] = recent_gpu_loads;
	return stats;
}

Dictionary DSContext::get_startup_timings() const {
	StartupTimings timings;
	Dictionary win32;
	{
		std::lock_guard<std::mutex> lock(startup_timings_mutex);
		timings = startup_timings;
		win32 = win32_startup_timings;
	}
	Dictionary out;
	if (!timings.recorded) {
		return out;
	}
	out["total_usec"] = static_cast<int64_t>(timings.total_usec);
	out["settings_usec"] = static_cast<int64_t>(timings.settings_usec);
	out["adapter_autotune_usec"] = static_cast<int64_t>(timings.adapter_autotune_usec);
	out["vram_guard_usec"] = static_cast<int64_t>(timings.vram_guard_usec);
	out["win32_attempt_usec"] = static_cast<int64_t>(timings.win32_attempt_usec);
	out["win32_cleanup_usec"] = static_cast<int64_t>(timings.win32_cleanup_usec);
	out["publish_usec"] = static_cast<int64_t>(timings.publish_usec);
	out["fallback_usec"] = static_cast<int64_t>(timings.fallback_usec);
	out["succeeded"] = timings.succeeded;
	if (!win32.is_empty()) {
		out["win32"] = win32;
	}
	return out;
}

static String ds_compression_tier_label(int p_tier) {
	switch (p_tier) {
		case 3:
			return "GPU_OPTIMIZED";
		case 2:
			return "GPU_FALLBACK";
		case 1:
			return "CPU_FALLBACK";
		default:
			return "NONE";
	}
}

Dictionary DSContext::get_capability_report() const {
	Dictionary report;
	int gpu_tier = get_gpu_decompression_support_tier();
	Array supported_destinations;
	supported_destinations.push_back(DSRequest::DESTINATION_MEMORY);
	if (is_d3d12_backend()) {
		supported_destinations.push_back(DSRequest::DESTINATION_GPU_BUFFER);
		supported_destinations.push_back(DSRequest::DESTINATION_GPU_TEXTURE);
	}

#ifdef _WIN32
	String directstorage_version = String::num_int64(DSTORAGE_SDK_VERSION / 100) + "." + String::num_int64(DSTORAGE_SDK_VERSION % 100);
	DSTORAGE_COMPRESSION_SUPPORT compression_support = is_d3d12_backend() ? query_gpu_decompression_support(queue_capacity.load()) : DSTORAGE_COMPRESSION_SUPPORT_NONE;
	bool gpu_optimized = (compression_support & DSTORAGE_COMPRESSION_SUPPORT_GPU_OPTIMIZED) != 0;
	bool gpu_shader_fallback = (compression_support & DSTORAGE_COMPRESSION_SUPPORT_GPU_FALLBACK) != 0;
	bool cpu_fallback = (compression_support & DSTORAGE_COMPRESSION_SUPPORT_CPU_FALLBACK) != 0;
	String queue_type = (compression_support & DSTORAGE_COMPRESSION_SUPPORT_USES_COMPUTE_QUEUE) != 0 ? "compute" :
			((compression_support & DSTORAGE_COMPRESSION_SUPPORT_USES_COPY_QUEUE) != 0 ? "copy" : "none");
#else
	String directstorage_version = "Unavailable";
	bool gpu_optimized = false;
	bool gpu_shader_fallback = false;
	bool cpu_fallback = false;
	String queue_type = "none";
#endif
	report["directstorage_version"] = directstorage_version;
	// The header's DSTORAGE_SDK_VERSION is what this binary was built against;
	// runtime_version is the dstoragecore.dll actually installed/loaded. They
	// diverge as soon as the addon ships a 1.3 binary next to a 1.4 runtime.
#ifdef _WIN32
	Dictionary runtime = Win32Backend::get_runtime_info();
	report["runtime_version"] = runtime.get("version", "Unavailable");
	report["runtime_loaded"] = runtime.get("loaded", false);
	report["runtime_capabilities"] = runtime.get("capabilities", Dictionary());
#else
	report["runtime_version"] = "Unavailable";
	report["runtime_loaded"] = false;
	report["runtime_capabilities"] = Dictionary();
#endif
	report["gpu_decompression_available"] = gpu_tier > 0;
	report["gpu_decompression_enabled"] = gpu_tier > 0 && !disable_gpu_decompression.load();
	report["gpu_decompression_tier"] = gpu_tier;
	report["gpu_decompression_queue_type"] = queue_type;
	report["gpu_decompression_optimized"] = gpu_optimized;
	report["gpu_decompression_shader_fallback"] = gpu_shader_fallback;
	report["cpu_decompression_fallback_available"] = cpu_fallback;
	const int zstd_tier = get_zstd_support_tier();
	report["zstd_support_tier"] = zstd_tier;
	report["zstd_gpu_available"] = zstd_tier >= 2;
	Dictionary adapter = get_gpu_adapter_info();
	report["adapter_name"] = adapter.get("adapter_name", "unknown");
	report["adapter_vendor"] = adapter.get("adapter_vendor", "unknown");
	report["dedicated_vram_mb"] = adapter.get("dedicated_vram_mb", 0);
	report["shared_system_mb"] = adapter.get("shared_system_mb", 0);
	report["software_adapter"] = adapter.get("software_adapter", false);
	report["is_uma"] = adapter.get("is_uma", false);
	report["is_cache_coherent_uma"] = adapter.get("is_cache_coherent_uma", false);
	report["integrated_gpu_guess"] = adapter.get("integrated_gpu_guess", false);
	const String active_backend_name = get_active_backend_name();
	report["active_backend"] = active_backend_name;
	Dictionary codecs;
	auto build_codec_entry = [&](int p_format) {
		const int tier = get_compression_support_tier(p_format);
		Dictionary entry;
		entry["tier"] = static_cast<int64_t>(tier);
		entry["label"] = ds_compression_tier_label(tier);
		entry["gpu_available"] = tier >= 2;
		entry["enabled"] = is_gpu_decompression_enabled_for(p_format);
		entry["route"] = static_cast<int64_t>(get_codec_route(p_format));
		entry["effective_route"] = static_cast<int64_t>(get_effective_codec_route(p_format));
		entry["queue_type"] = get_compression_queue_type(p_format);
		entry["backend"] = active_backend_name;
		return entry;
	};
	codecs["gdeflate"] = build_codec_entry(DSRequest::COMPRESSION_GDEFLATE);
	codecs["zstd"] = build_codec_entry(DSRequest::COMPRESSION_ZSTD);
	report["codecs"] = codecs;
	report["supported_destination_types"] = supported_destinations;
	// "gpu_decompression_enabled" says the GPU path is available, not that any
	// load used it. These counters answer the second question.
	Dictionary loader_stats = get_loader_stats();
	report["loader_gpu_loads"] = loader_stats["loader_gpu_loads"];
	report["loader_hits"] = loader_stats["loader_hits"];
	report["loader_cache_hits"] = loader_stats["loader_cache_hits"];
	report["loader_double_loads"] = loader_stats["loader_double_loads"];
	report["loader_cpu_fallbacks"] = loader_stats["loader_cpu_fallbacks"];
	report["loader_recent_gpu_loads"] = loader_stats["loader_recent_gpu_loads"];
	report["prewarm_skipped_unsupported_codec"] = static_cast<int64_t>(DSPreloader::get_skipped_unsupported_codec_count());
	report["startup_timings"] = get_startup_timings();
	// Expose the backend's render-thread handoff telemetry when it has any.
	// A backend without rendezvous (fallback, or Win32 on a single-thread model)
	// returns an empty Dictionary and the key is left out entirely.
	{
		std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
		if (active_backend) {
			Dictionary handoff = active_backend->get_backend_diagnostics();
			if (!handoff.is_empty()) {
				report["destination_handoff"] = handoff;
			}
		}
	}
	return report;
}

Dictionary DSContext::get_runtime_info() const {
#ifdef _WIN32
	return Win32Backend::get_runtime_info();
#else
	return Dictionary();
#endif
}

Dictionary DSContext::get_request_execution_report(Ref<DSRequest> p_request) const {
	Dictionary report;
	report["actual_destination_type"] = -1;
	report["actual_backend"] = "None";
	report["was_gpu_decompression_used"] = false;
	report["submitted_with_gpu_decompression"] = false;
	if (p_request.is_null()) {
		return report;
	}

	int64_t request_id = static_cast<int64_t>(p_request->get_instance_id());
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		if (request_execution_reports.has(request_id)) {
			std::unordered_map<int64_t, Ref<DSRequest>>::const_iterator tracked = tracked_requests.find(request_id);
			if (tracked != tracked_requests.end() && tracked->second.ptr() == p_request.ptr()) {
				return request_execution_reports.get(request_id, report);
			}
		}
	}
	return report;
}

DSRequest::DSDestinationType DSContext::get_actual_destination_type(Ref<DSRequest> p_request) const {
	Dictionary report = get_request_execution_report(p_request);
	int actual_destination_type = report.get("actual_destination_type", -1);
	return actual_destination_type >= DSRequest::DESTINATION_MEMORY && actual_destination_type <= DSRequest::DESTINATION_GPU_TEXTURE
			? static_cast<DSRequest::DSDestinationType>(actual_destination_type)
			: DSRequest::DESTINATION_MEMORY;
}

String DSContext::get_actual_backend(Ref<DSRequest> p_request) const {
	return get_request_execution_report(p_request).get("actual_backend", "None");
}

bool DSContext::was_gpu_decompression_used(Ref<DSRequest> p_request) const {
	return get_request_execution_report(p_request).get("was_gpu_decompression_used", false);
}

uint64_t DSContext::get_async_batches_submitted() const {
	// Counts submitted batches so callers can verify batching efficiency
	// (many textures per submit). No queue merge; the sync and async
	// queues stay separate.
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return 0;
	}
	if (active_backend->get_name() != "Win32DirectStorage") {
		const FallbackBackend *fallback = static_cast<const FallbackBackend *>(active_backend);
		return fallback->get_async_batches_submitted();
	}
	std::lock_guard<std::mutex> lock(context_mutex);
	return async_batches_submitted_cache;
}

uint64_t DSContext::get_in_flight_async_batch_count() const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return 0;
	}
	if (active_backend->get_name() != "Win32DirectStorage") {
		const FallbackBackend *fallback = static_cast<const FallbackBackend *>(active_backend);
		return static_cast<uint64_t>(fallback->get_in_flight_async_batch_count());
	}
#ifdef _WIN32
	// Win32 exposes its per-slot counter: up to two batches can be in flight.
	return static_cast<Win32Backend *>(active_backend)->get_in_flight_batch_count();
#else
	return 0;
#endif
}

uint64_t DSContext::get_completion_fence() const {
#ifdef _WIN32
	{
		std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
		if (initialized.load(std::memory_order_acquire) && !shut_down.load(std::memory_order_acquire) &&
				active_backend && active_backend->get_name() == "Win32DirectStorage") {
			uint64_t backend_fence = active_backend->get_completion_fence();
			if (backend_fence != 0) {
				return backend_fence;
			}
		}
	}
#endif
	std::lock_guard<std::mutex> lock(context_mutex);
	return completion_fence;
}

bool DSContext::wait_for_completion(int p_timeout_msec) {
	return _wait_for_completion_sliced(-1, p_timeout_msec);
}

bool DSContext::wait_for_priority_completion(int p_priority, int p_timeout_msec) {
	const int lane = std::clamp(p_priority, 0, static_cast<int>(DSRequest::PRIORITY_HIGH));
	return _wait_for_completion_sliced(lane, p_timeout_msec);
}

bool DSContext::_wait_for_completion_sliced(int p_priority, int p_timeout_msec) {
	const bool lane_scoped = p_priority >= 0;
	if (p_timeout_msec < 0) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Completion wait rejected: timeout must not be negative.");
		return false;
	}

	uint64_t fence_value = 0;
	if (!lane_scoped) {
		fence_value = get_completion_fence();
		if (fence_value == 0) {
			bool has_gpu_pending = false;
			{
				std::lock_guard<std::mutex> lock(context_mutex);
				has_gpu_pending = gpu_requests_pending;
			}
			if (has_gpu_pending) {
				UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Completion wait failed: GPU requests have no completion fence.");
				return false;
			}
			return true;
		}
	}

#ifdef _WIN32
	// backend_lifecycle_mutex is a reader/writer lock and shutdown_ds_locked()
	// needs it exclusively before it can retire the backend. Holding it for the
	// caller's whole budget turns a stalled fence into a shutdown stall of the
	// same length, and parks every other reader (is_resource_in_flight() on the
	// eviction drain) behind the pending writer. The wait is therefore sliced:
	// each slice re-acquires the reader lock, re-tests the lifecycle flags and
	// spends at most COMPLETION_WAIT_SLICE_MS inside the backend. The caller's
	// total budget is unchanged; only the lock hold is bounded.
	const uint64_t wait_start_msec = Time::get_singleton() ? static_cast<uint64_t>(Time::get_singleton()->get_ticks_msec()) : 0;
	const uint64_t wait_deadline_msec = wait_start_msec + static_cast<uint64_t>(p_timeout_msec);

	{
		// Entry check keeps the diagnostic the unwrapped call reported: a caller
		// that waits before initialize_ds() (or after shutdown_ds()) is a bug, not
		// a teardown race, and must still hear about it.
		std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
		if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
			UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Completion fence wait failed: context not initialized or already shut down.");
			return false;
		}
		if (active_backend->get_name() != "Win32DirectStorage") {
			// Fallback backends complete synchronously: nothing to wait on.
			return true;
		}
	}

	for (;;) {
		const uint64_t now_msec = Time::get_singleton() ? static_cast<uint64_t>(Time::get_singleton()->get_ticks_msec()) : 0;
		const uint64_t remaining_msec = now_msec >= wait_deadline_msec ? 0 : wait_deadline_msec - now_msec;
		const uint32_t slice_msec = static_cast<uint32_t>(std::min<uint64_t>(remaining_msec, COMPLETION_WAIT_SLICE_MS));
		{
			std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
			if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
				// Shutdown won the lock between slices: there is no fence left to
				// wait on and no budget left worth honouring. Not an error - this
				// is how a stalled wait is meant to end.
				return false;
			}
			if (active_backend->get_name() != "Win32DirectStorage") {
				// Fallback backends complete synchronously: nothing to wait on.
				return true;
			}
			const bool slice_complete = lane_scoped
					? active_backend->wait_for_priority_completion(p_priority, slice_msec)
					: active_backend->wait_for_completion(fence_value, slice_msec);
			if (slice_complete) {
				return validate_d3d12_rendering_device_active("DirectStorage completion");
			}
			if (slice_msec == COMPLETION_WAIT_SLICE_MS) {
				// A full slice that returned early is a backend failure (device
				// removed, SetEventOnCompletion refused), not a timeout: retrying
				// would spin hot for the rest of the budget.
				const uint64_t after_msec = Time::get_singleton() ? static_cast<uint64_t>(Time::get_singleton()->get_ticks_msec()) : 0;
				if (after_msec >= now_msec && (after_msec - now_msec) < COMPLETION_WAIT_SLICE_MS / 2) {
					UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Completion fence wait failed.");
					return false;
				}
			}
		}
		if (remaining_msec == 0) {
			UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Completion fence wait timed out.");
			return false;
		}
	}
#else
	(void)lane_scoped;
	(void)fence_value;
	(void)p_priority;
#endif

	return true;
}

RID DSContext::create_destination_texture(const Ref<RDTextureFormat> &p_format, const Ref<RDTextureView> &p_view) {
	if (p_format.is_null()) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "create_destination_texture failed: format is null.");
		return RID();
	}
	RenderingServer *rs = safe_get_rendering_server();
	RenderingDevice *rd = rs ? rs->get_rendering_device() : nullptr;
	if (!rd) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "create_destination_texture failed: RenderingDevice is not available.");
		return RID();
	}
	Ref<RDTextureView> view = p_view;
	if (view.is_null()) {
		view.instantiate();
	}
	// DirectStorage writes directly to freshly created, unused RenderingDevice
	// resources without issuing custom D3D12 resource barriers (Godot does not
	// expose its internal tracked resource state via get_driver_resource()).
	// Empty rd->texture_create() allocates a fresh DEFAULT-heap texture in
	// D3D12_BARRIER_LAYOUT_UNDEFINED / D3D12_RESOURCE_STATE_COMMON (Enhanced
	// Barriers or relaxed casting) or D3D12_RESOURCE_STATE_COPY_DEST (legacy
	// fallback), before Godot's render graph transitions it. Callers must pass
	// only freshly created, unused GPU targets to DESTINATION_GPU_*.
	RID tex_rid = rd->texture_create(p_format, view, TypedArray<PackedByteArray>());
	if (!tex_rid.is_valid()) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "create_destination_texture failed: texture_create failed.");
		return RID();
	}
	return tex_rid;
}

String DSContext::get_active_backend_name() const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (active_backend) {
		return active_backend->get_name();
	}
	return "None";
}

bool DSContext::is_current_drive_supported() const {
	OS *os = OS::get_singleton();
	String path = "res://";
	if (os) {
		String exec_path = os->get_executable_path();
		if (!exec_path.is_empty()) {
			path = exec_path;
		}
	}
	return is_path_supported(path);
}

bool DSContext::is_path_supported(const String &p_path) const {
	Dictionary info = get_drive_info(p_path);
	return info.get("directstorage_supported", false);
}

Dictionary DSContext::get_drive_info(const String &p_path) const {
#ifdef _WIN32
	return Win32Backend::get_drive_info_for_path(p_path);
#else
	Dictionary res;
	res["drive"] = "";
	res["bus_type"] = "Non-Windows";
	res["file_system"] = "Unknown";
	res["directstorage_supported"] = false;
	res["reason"] = "DirectStorage hardware acceleration is only supported on Windows.";
	return res;
#endif
}

Error DSContext::initialize_ds_for_path(const String &p_path) {
	std::lock_guard<std::mutex> tick_lock(stream_tick_mutex);
	std::lock_guard<std::mutex> lock(init_mutex);
	if (p_path.strip_edges().is_empty()) {
		UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Empty path supplied; falling back to res:// initialization.");
		return initialize_ds_locked() ? OK : ERR_CANT_CREATE;
	}

#ifdef _WIN32
	if (!Win32Backend::is_path_valid(p_path)) {
		UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Path '" + p_path + "' is invalid; falling back to res:// initialization.");
		if (initialized.load(std::memory_order_acquire)) {
			shutdown_ds_locked();
		}
		bool fallback_ok = initialize_ds_locked();
		return fallback_ok ? ERR_FILE_NOT_FOUND : ERR_CANT_CREATE;
	}

	Dictionary drive_info = Win32Backend::get_drive_info_for_path(p_path);
	if (!drive_info.get("directstorage_supported", false)) {
		UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Path '" + p_path + "' is on an unsupported volume; falling back to res:// initialization.");
		if (initialized.load(std::memory_order_acquire)) {
			shutdown_ds_locked();
		}
		return initialize_ds_locked() ? OK : ERR_CANT_CREATE;
	}

	if (initialized.load(std::memory_order_acquire)) {
		shutdown_ds_locked();
	}

	initialization_path = p_path;
	bool path_initialized = initialize_ds_locked();
	initialization_path = "";
	{
		std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
		if (path_initialized && active_backend && active_backend->get_name() == "Win32DirectStorage") {
			UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "DirectStorage Context initialized for path '" + p_path + "'.");
			return OK;
		}
	}

	if (initialized.load(std::memory_order_acquire)) {
		shutdown_ds_locked();
	}
	UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Path-aware DirectStorage initialization failed; falling back to res:// initialization.");
	return initialize_ds_locked() ? OK : ERR_CANT_CREATE;
#else
	UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Path-aware initialization is unavailable on this platform; falling back to res:// initialization.");
	return initialize_ds_locked() ? OK : ERR_CANT_CREATE;
#endif
}

bool DSContext::initialize_ds() {
	if (initialized.load(std::memory_order_acquire)) {
		return true;
	}
	std::lock_guard<std::mutex> lock(init_mutex);
	return initialize_ds_locked();
}

bool DSContext::initialize_ds_locked() {
	if (initialized.load(std::memory_order_acquire)) {
		return true;
	}
	shut_down.store(false, std::memory_order_release);
	last_shutdown_clean.store(true);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Only the first backend attempt opens the test window; a Win32 failure that
	// falls back to software must not fire the hook a second time.
	bool initialization_window_opened = false;
#endif
	// Lightweight sub-timers (microseconds) around each initialization stage so
	// the startup breakdown can attribute boot CPU time. They do not gate or
	// reorder any work; the measured values are exposed on demand through
	// get_startup_timings() and DSDiagnosticsSnapshot.
	const uint64_t overall_start = ds_startup_ticks_usec();
	uint64_t stage_start = overall_start;
	StartupTimings init_timings;
	Dictionary win32_timings;
	auto mark_phase = [&init_timings, &stage_start](uint64_t &r_target) {
		const uint64_t now = ds_startup_ticks_usec();
		r_target = now >= stage_start ? now - stage_start : 0;
		stage_start = now;
	};
	auto record_timings = [this, &init_timings, &win32_timings, overall_start](bool p_ok) {
		const uint64_t now = ds_startup_ticks_usec();
		init_timings.total_usec = now >= overall_start ? now - overall_start : 0;
		init_timings.succeeded = p_ok;
		init_timings.recorded = true;
		std::lock_guard<std::mutex> lock(startup_timings_mutex);
		startup_timings = init_timings;
		win32_startup_timings = win32_timings;
	};

	// Load settings from ProjectSettings or set defaults. An explicit runtime
	// setter latches its bit and wins over ProjectSettings on re-init; callers
	// that only use ProjectSettings see exactly the previous behavior.
	const uint32_t overrides = runtime_override_mask.load(std::memory_order_acquire);
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps) {
		if (!(overrides & OVERRIDE_STAGING_BUFFER_SIZE_MB) && dsgd_settings::has_setting("staging_buffer_size_mb", "staging_buffer_size_mb")) {
			Variant v = dsgd_settings::get_setting("staging_buffer_size_mb", "staging_buffer_size_mb");
			const int64_t configured_size = static_cast<int64_t>(v);
			const uint32_t resolved_staging = clamp_staging_buffer_size_mb_signed(configured_size);
			requested_staging_buffer_size_mb.store(resolved_staging, std::memory_order_release);
			staging_buffer_size_mb.store(resolved_staging, std::memory_order_release);
		}
		if (!(overrides & OVERRIDE_DISABLE_GPU_DECOMPRESSION) && dsgd_settings::has_setting("disable_gpu_decompression", "disable_gpu_decompression")) {
			disable_gpu_decompression.store(static_cast<bool>(dsgd_settings::get_setting("disable_gpu_decompression", "disable_gpu_decompression")));
		}
		if (!(overrides & OVERRIDE_DISABLE_GPU_DECOMPRESSION_METACOMMAND) && dsgd_settings::has_setting("disable_gpu_decompression_metacommand", "disable_gpu_decompression_metacommand")) {
			disable_gpu_decompression_metacommand.store(static_cast<bool>(dsgd_settings::get_setting("disable_gpu_decompression_metacommand", "disable_gpu_decompression_metacommand")));
		}
		if (!(overrides & OVERRIDE_FORCE_DISABLE_BYPASS_IO) && dsgd_settings::has_setting("force_disable_bypass_io", "force_disable_bypass_io")) {
			force_disable_bypass_io.store(static_cast<bool>(dsgd_settings::get_setting("force_disable_bypass_io", "force_disable_bypass_io")));
		}
		if (!(overrides & OVERRIDE_FORCE_SOFTWARE_FALLBACK) && dsgd_settings::has_setting("force_software_fallback", "force_software_fallback")) {
			force_software_fallback.store(static_cast<bool>(dsgd_settings::get_setting("force_software_fallback", "force_software_fallback")));
		}
		if (!(overrides & OVERRIDE_QUEUE_CAPACITY) && dsgd_settings::has_setting("queue_capacity", "queue_capacity")) {
			Variant v = dsgd_settings::get_setting("queue_capacity", "queue_capacity");
			const int64_t configured_cap = static_cast<int64_t>(v);
			const uint16_t resolved_cap = clamp_queue_capacity_signed(configured_cap);
			requested_queue_capacity.store(resolved_cap, std::memory_order_release);
			queue_capacity.store(resolved_cap, std::memory_order_release);
		}
		if (!(overrides & OVERRIDE_AUTO_TUNE_INTEGRATED_GPU) && dsgd_settings::has_setting("auto_tune_for_integrated_gpu", "auto_tune_for_integrated_gpu")) {
			auto_tune_for_integrated_gpu.store(static_cast<bool>(dsgd_settings::get_setting("auto_tune_for_integrated_gpu", "auto_tune_for_integrated_gpu")));
		}
		if (!(overrides & OVERRIDE_AUTO_TUNE_LOW_VRAM_GPU) && dsgd_settings::has_setting("auto_tune_for_low_vram_gpu", "auto_tune_for_low_vram_gpu")) {
			auto_tune_for_low_vram_gpu.store(static_cast<bool>(dsgd_settings::get_setting("auto_tune_for_low_vram_gpu", "auto_tune_for_low_vram_gpu")));
		}
		// Per-codec routes are reloaded from ProjectSettings on every init;
		// explicit runtime set_codec_route() slots remain separate and win.
		configured_codec_routes[1].store(codec_route_setting("codec_route_gdeflate"), std::memory_order_release);
		configured_codec_routes[2].store(codec_route_setting("codec_route_zstd"), std::memory_order_release);
	}
	mark_phase(init_timings.settings_usec);

#ifdef _WIN32
	// Staging auto-tune is two independent, reduction-only policies, each with
	// its own setting so neither changes the other's scope:
	//  - auto_tune_for_integrated_gpu: integrated/UMA adapter -> staging + queue;
	//  - auto_tune_for_low_vram_gpu: DISCRETE adapter -> staging by dedicated VRAM.
	// Both run before backend creation so every consumer (queue setup, staging
	// checks, stream flush budget) observes the clamped values. Auto-tune reads
	// the requested members and lowers only the effective members; an explicit
	// runtime override stays latched in the requested members, so a later init
	// on different hardware re-derives the full value.
	//
	// The DirectStorage factory owns up to four staging buffers at the sized
	// value (system, upload heap, and two VRAM staging buffers on the
	// GPU-decompression path), so the 32 MiB default is up to ~128 MiB of
	// residency. It was lowered from 128 MiB when 8 MiB chunked imports made a
	// single 64 MiB mip fit in the default. The tiers below are reduction-only
	// guardrails: they clamp a *project-configured* larger buffer on low-VRAM
	// or integrated hardware and never raise the default.
	if (auto_tune_for_integrated_gpu.load() || auto_tune_for_low_vram_gpu.load()) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
		Dictionary adapter = get_gpu_adapter_info();
		if (g_autotune_adapter_override.load()) {
			adapter["available"] = g_autotune_adapter_available.load();
			adapter["is_uma"] = g_autotune_adapter_integrated.load();
			adapter["integrated_gpu_guess"] = g_autotune_adapter_integrated.load();
			adapter["dedicated_vram_mb"] = g_autotune_dedicated_vram_mb.load();
		}
#else
		const Dictionary adapter = get_gpu_adapter_info();
#endif
		const bool adapter_available = static_cast<bool>(adapter.get("available", false));
		const bool integrated = static_cast<bool>(adapter.get("is_uma", false)) ||
				static_cast<bool>(adapter.get("integrated_gpu_guess", false));
		const int64_t dedicated_mb = static_cast<int64_t>(adapter.get("dedicated_vram_mb", static_cast<int64_t>(0)));
		const uint32_t requested_staging = requested_staging_buffer_size_mb.load(std::memory_order_acquire);
		const uint16_t requested_queue = requested_queue_capacity.load(std::memory_order_acquire);
		uint32_t clamped_staging = requested_staging;
		uint16_t clamped_queue = requested_queue;

		if (auto_tune_for_integrated_gpu.load() && integrated) {
			clamped_staging = std::min<uint32_t>(clamped_staging, UMA_MAX_STAGING_BUFFER_SIZE_MB);
			clamped_queue = std::min<uint16_t>(clamped_queue, UMA_MAX_QUEUE_CAPACITY);
			if (clamped_staging != requested_staging || clamped_queue != requested_queue) {
				UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "Integrated/UMA GPU detected ('" +
						String(adapter.get("adapter_name", "unknown")) +
						"'): auto-tune clamped staging " + String::num_uint64(requested_staging) +
						"->" + String::num_uint64(clamped_staging) + " MiB, queue " +
						String::num_uint64(requested_queue) + "->" + String::num_uint64(clamped_queue) +
						" (dsgd_extension/auto_tune_for_integrated_gpu=true; set false to use configured values).");
			}
		} else if (auto_tune_for_low_vram_gpu.load() && adapter_available && !integrated) {
			const uint32_t cap_mb = low_vram_staging_cap_mb(dedicated_mb);
			if (cap_mb > 0 && clamped_staging > cap_mb) {
				clamped_staging = cap_mb;
				UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "Low-VRAM GPU detected ('" +
						String(adapter.get("adapter_name", "unknown")) + "', dedicated VRAM " +
						String::num_int64(dedicated_mb) + " MiB): auto-tune clamped staging " +
						String::num_uint64(requested_staging) + "->" + String::num_uint64(clamped_staging) +
						" MiB (dsgd_extension/auto_tune_for_low_vram_gpu=true; set false to use the configured value).");
			}
		}
		// Only the in-effect values shrink. The requested members keep the
		// explicit value so the next init recomputes from the full request.
		staging_buffer_size_mb.store(clamped_staging, std::memory_order_release);
		queue_capacity.store(clamped_queue, std::memory_order_release);
	}
#endif
	mark_phase(init_timings.adapter_autotune_usec);
	if (DSTextureCache *cache = DSTextureCache::get_singleton()) {
		cache->apply_vram_budget_guard();
	}
	mark_phase(init_timings.vram_guard_usec);

#ifdef _WIN32
	// Release-available override (dsgd_extension/force_software_fallback) plus the
	// debug/dev-only env seam below both suppress the Win32 attempt; the setting is
	// read from ProjectSettings earlier in this function, so it applies on this init.
	bool bench_try_win32 = !force_software_fallback.load(std::memory_order_acquire);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Benchmark seam (never bound, debug/dev only): lets the I/O-mode probe
	// compare the software fallback against DirectStorage on the same volume.
	OS *bench_os = OS::get_singleton();
	if (bench_os && bench_os->get_environment("DSGD_BENCH_FORCE_FALLBACK") == "1") {
		bench_try_win32 = false;
		UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "BENCH force-fallback override: skipping Win32Backend.");
	}
#endif
	if (bench_try_win32) {
		Win32Backend *backend = memnew(Win32Backend);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
		// Fires at the position publication used to occupy: the backend object exists
		// but has not run initialize() yet, so no reader may see it.
		initialization_window_opened = true;
		if (initialization_window_hook) {
			initialization_window_hook();
		}
#endif
		// No publication before the call: a reader that runs while initialize() is in
		// progress must not see a backend whose queues/fences do not exist yet. The
		// object is published only after it reports success, under the same unique
		// lock the shutdown paths use to clear it.
		bool backend_initialized = initialization_path.is_empty() ? backend->initialize() : backend->initialize(initialization_path);
		{
			Dictionary backend_timings = backend->get_startup_timings();
			if (!backend_timings.is_empty()) {
				win32_timings = backend_timings;
			}
		}
		mark_phase(init_timings.win32_attempt_usec);
		if (backend_initialized) {
			{
				std::unique_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
				active_backend = backend;
				backend_gpu_decompression_locked_off.store(
						active_backend->is_gpu_decompression_config_locked_off(), std::memory_order_release);
			}
			init_status.store(INIT_STATUS_DIRECTSTORAGE_D3D12, std::memory_order_release);
			initialized.store(true, std::memory_order_release);
			mark_phase(init_timings.publish_usec);
			record_timings(true);
			UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "DirectStorage Context initialized with Win32Backend.");
			return true;
		} else {
			// Never published, so there is nothing to un-publish.
			memdelete(backend);
			mark_phase(init_timings.win32_cleanup_usec);
			UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "Win32DirectStorage initialization failed or unavailable. Falling back to FallbackBackend.");
		}
	} else if (force_software_fallback.load(std::memory_order_acquire)) {
		UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "force_software_fallback=true: skipping Win32Backend (SoftwareFallback selected).");
	}
#endif

	// Fallback backend for non-Windows or if Win32 DirectStorage initialization failed
	FallbackBackend *fallback_backend = memnew(FallbackBackend);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (!initialization_window_opened && initialization_window_hook) {
		initialization_window_hook();
	}
#endif
	if (!fallback_backend->initialize()) {
		memdelete(fallback_backend);
		init_status.store(INIT_STATUS_FAILED, std::memory_order_release);
		mark_phase(init_timings.fallback_usec);
		record_timings(false);
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "DirectStorage Context initialization failed: FallbackBackend could not start.");
		return false;
	}
	{
		std::unique_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
		active_backend = fallback_backend;
		backend_gpu_decompression_locked_off.store(
				active_backend->is_gpu_decompression_config_locked_off(), std::memory_order_release);
	}
#ifdef _WIN32
	// A background-thread initialization that ends up on the software backend while
	// a D3D12 driver is active is almost always a caller that cannot serve a device
	// acquisition (see DSResourceFormatLoader::_maybe_initialize_context). Keep it
	// visible, but only once, and never on headless/non-D3D12 runs where the
	// fallback is the correct backend.
	{
		RenderingServer *warning_rs = safe_get_rendering_server();
		static std::atomic<bool> s_off_main_fallback_warned{false};
		if (!Thread::is_main_thread() && warning_rs &&
				warning_rs->get_current_rendering_driver_name().to_lower() == "d3d12" &&
				!s_off_main_fallback_warned.exchange(true)) {
			UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "DirectStorage context initialized on a background thread and fell back to the software backend. Initialize it on the main thread at startup (the DSRuntime autoload does this).");
		}
	}
#endif
	init_status.store(INIT_STATUS_SOFTWARE_FALLBACK, std::memory_order_release);
	initialized.store(true, std::memory_order_release);
	mark_phase(init_timings.fallback_usec);
	record_timings(true);
	UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "DirectStorage Context initialized with FallbackBackend.");
	return true;
}

void DSContext::shutdown_ds() {
	std::lock_guard<std::mutex> tick_lock(stream_tick_mutex);
	std::lock_guard<std::mutex> lock(init_mutex);
	shutdown_ds_locked();
}

bool DSContext::join_stream_tasks() {
	std::lock_guard<std::mutex> tick_lock(stream_tick_mutex);
	std::lock_guard<std::mutex> lock(init_mutex);
	return join_stream_tasks_locked();
}

// Caller holds stream_tick_mutex then init_mutex, so no tick_stream() call can
// be using the driver and no new tick can observe the pointer while it is freed.
bool DSContext::join_stream_tasks_locked() {
	bool all_reaped = true;
	if (stream_driver != nullptr) {
		// Each payload carries a done flag; shutdown() waits only on completed tasks
		// and deliberately leaks a payload whose worker is still inside it.
		all_reaped = stream_driver->shutdown();
		delete stream_driver;
		stream_driver = nullptr;
	}
	if (!all_reaped) {
		stream_worker_leaked = true;
	}
	// A failed join stays failed across calls: module teardown joins before
	// shutdown_ds_locked() and must not lose the false result once the driver
	// pointer has been cleared.
	return all_reaped && !stream_worker_leaked;
}

void DSContext::shutdown_ds_locked() {
	shut_down.store(true, std::memory_order_release);
	init_status.store(INIT_STATUS_UNINITIALIZED, std::memory_order_release);
	{
		// No benchmark call may block while holding codec_benchmark_mutex.
		// Abort under the lock: in-flight textures and fallback probes are
		// parked or abandoned rather than freed under a live fence.
		std::lock_guard<std::mutex> bench_lock(codec_benchmark_mutex);
		if (codec_benchmark_job.active) {
			_codec_benchmark_abort_for_shutdown_locked();
		}
	}
	if (!initialized.load(std::memory_order_acquire)) {
		return;
	}

	// Reap the stream coordinator's native tasks before the backend goes away.
	// Idempotent: module teardown may already have joined them, and a failed
	// join stays visible through the latch on later calls.
	const bool stream_tasks_reaped = join_stream_tasks_locked();

	PlatformBackend *backend_to_delete = nullptr;
	{
		std::unique_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
		backend_to_delete = active_backend;
		active_backend = nullptr;
	}

	if (backend_to_delete) {
		backend_to_delete->shutdown();
		// Record whether every in-flight request drained and every stream worker
		// was reaped. A false drain means hardware DMA may still be running; a
		// failed stream join means a native worker may still touch context state.
		// Either way teardown must leave device RIDs alone and must not free an
		// object that worker can reach.
		const bool drained = backend_to_delete->was_drain_clean();
		const bool clean = drained && stream_tasks_reaped;
		last_shutdown_clean.store(clean, std::memory_order_release);
		if (clean) {
			memdelete(backend_to_delete);
		} else {
			// Freeing the backend while a detached completion thread or a leaked
			// stream worker can still reach it would be a use-after-free, so the
			// object is parked instead - deliberately leaked for the life of the
			// process.
			abandoned_backends.push_back(backend_to_delete);
			if (!stream_tasks_reaped && !drained) {
				UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Backend left unreleased: a stream worker survived the join timeout and the shutdown drain also timed out. This is a deliberate leak; restart the application to reclaim it.");
			} else if (!stream_tasks_reaped) {
				UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Backend left unreleased: a stream worker survived the shutdown join timeout and may still touch context state. This is a deliberate leak; restart the application to reclaim it.");
			} else {
				UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) + "Backend left unreleased: the shutdown drain timed out, its completion thread is detached, and DMA may still be active. This is a deliberate leak; restart the application to reclaim it.");
			}
		}
	}

	{
		std::lock_guard<std::mutex> lock(context_mutex);
		gpu_requests_pending = false;
		completion_fence = 0;
		pending_request_count = 0;
		pending_sync_request_count = 0;
		async_batches_submitted_cache = 0;
		pending_batch_request_counts.clear();
		request_execution_reports.clear();
		tracked_requests.clear();
		pending_request_ids.clear();
		report_order.clear();
		report_order_map.clear();
	}
	{
		// Stream state: drop queued Refs, freeze tags as cancelled so any
		// late-arriving stream request with a stale tag is marked finished
		// instead of queueing against a dead backend.
		std::lock_guard<std::mutex> stream_lock(stream_mutex);
		stream_queue.clear();
		stream_pending_submit_requests.store(0, std::memory_order_release);
		stream_pending_submit_has_gpu.store(false, std::memory_order_release);
		for (std::unordered_map<uint64_t, StreamTagInfo>::iterator it = stream_tags.begin(); it != stream_tags.end(); ++it) {
			it->second.cancel_requested = true;
			// The requests themselves are going away with the backend: no
			// completion can be counted for this tag any more, so retire it
			// instead of leaving it permanently "loading".
			it->second.aborted = true;
		}
	}
	initialized.store(false, std::memory_order_release);
	UtilityFunctions::print(String(dsgd_log::EXTENSION_PREFIX) + "DirectStorage Context shut down.");
}

bool DSContext::enqueue_request(Ref<DSRequest> p_request, bool p_from_stream) {
	if (p_from_stream) {
		// Async prewarm path: queue only, never touch the sync loader path
		// (pending_request_count / pending_request_ids / gpu flags), so the
		// batch manager's stream flush cannot steal sync _load requests.
		// The Ref held in stream_queue keeps the request alive until
		// flush_stream_async() drains it or cancel_prewarm() cancels it.
		// Backend init is deferred to flush time to keep the enqueue call
		// non-blocking on the calling thread.
		if (p_request.is_null()) {
			return false;
		}
		if (shut_down) {
			p_request->set_status(DSRequest::STATUS_FAILED);
			p_request->set_error_message("DirectStorage Context is shut down.");
			return false;
		}
		uint64_t tag = p_request->get_cancellation_tag();
		std::lock_guard<std::mutex> lock(stream_mutex);
		StreamTagInfo &info = stream_tags[tag]; // auto-create ad-hoc tags
		info.tag = tag;
		if (info.cancel_requested) {
			info.cancelled++;
			info.completed++;
			p_request->set_status(DSRequest::STATUS_FAILED);
			p_request->set_error_message("Prewarm cancelled before enqueue.");
			return false;
		}
		stream_queue.push_back(p_request);
		if (!info.fixed_total) {
			info.total++;
		}
		return true;
	}
	return enqueue_request_internal(p_request);
}

bool DSContext::enqueue_request_internal(Ref<DSRequest> p_request) {
	return enqueue_request_impl(p_request, false);
}

bool DSContext::enqueue_stream_request_internal(Ref<DSRequest> p_request, PlatformBackend::EnqueueOutcome *r_outcome) {
	return enqueue_request_impl(p_request, true, r_outcome);
}

// Shared validation + tracking for the sync and stream enqueue paths.
// p_skip_maintenance=true (stream flush) omits the per-request
// collect_completed_results() / finalize+evict maintenance: the flush caller
// hoists both once per batch (see flush_stream_async), turning up to 256
// O(tracked) scans per main-thread frame into one. Report bookkeeping
// (including report_order) is identical for both paths.
// r_outcome is only consulted by the stream flush: a refusal is retryable when
// the backend says so, never because its message contains a familiar phrase.
bool DSContext::enqueue_request_impl(Ref<DSRequest> p_request, bool p_skip_maintenance, PlatformBackend::EnqueueOutcome *r_outcome) {
	if (r_outcome != nullptr) {
		*r_outcome = PlatformBackend::EnqueueOutcome::TERMINAL;
	}
	if (p_request.is_null()) {
		return false;
	}

	if (shut_down.load(std::memory_order_acquire)) {
		p_request->set_status(DSRequest::STATUS_FAILED);
		p_request->set_error_message("DirectStorage Context is shut down.");
		return false;
	}

	if (!initialized.load(std::memory_order_acquire)) {
		initialize_ds();
	}

	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		p_request->set_status(DSRequest::STATUS_FAILED);
		p_request->set_error_message("DirectStorage Context not initialized.");
		return false;
	}
	// Query the tier while the existing shared lifecycle lock is held. Calling
	// the public get_zstd_support_tier() here would re-acquire the same
	// shared_mutex and deadlock against a queued exclusive lifecycle writer.
	const int zstd_support_tier =
			p_request->get_compression_format() == DSRequest::COMPRESSION_ZSTD
					? get_zstd_support_tier_locked()
					: 0;

	bool gpu_destination = p_request->get_destination_type() == DSRequest::DESTINATION_GPU_BUFFER ||
			p_request->get_destination_type() == DSRequest::DESTINATION_GPU_TEXTURE;
	if (gpu_destination && (active_backend->get_name() != "Win32DirectStorage" || !is_d3d12_backend())) {
		String error_message = "GPU destinations require an active Win32 DirectStorage D3D12 backend.";
		p_request->set_status(DSRequest::STATUS_FAILED);
		p_request->set_error_message(error_message);
		DSErrorHandler *err_handler = DSErrorHandler::get_singleton();
		if (err_handler) {
			err_handler->report_error(error_message);
		}
		return false;
	}

	bool needs_sync = false;
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		needs_sync = gpu_destination && !gpu_requests_pending;
	}
	if (needs_sync && !validate_d3d12_rendering_device_active("DirectStorage GPU request")) {
		String error_message = "GPU destination request rejected: RenderingDevice could not be synchronized.";
		p_request->set_status(DSRequest::STATUS_FAILED);
		p_request->set_error_message(error_message);
		DSErrorHandler *err_handler = DSErrorHandler::get_singleton();
		if (err_handler) {
			err_handler->report_error(error_message);
		}
		return false;
	}

	// Sync path harvests inline so batch slots free immediately; the stream
	// flush hoists this once per batch instead (see flush_stream_async).
	if (!p_skip_maintenance && has_pending_results()) {
		collect_completed_results();
	}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (p_request->get_compression_format() == DSRequest::COMPRESSION_ZSTD) {
		s_zstd_enqueue_requests.fetch_add(1, std::memory_order_relaxed);
	}
#endif
	bool enqueued = active_backend->enqueue_request(p_request, r_outcome);
	if (enqueued) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
		if (p_request->get_destination_type() == DSRequest::DESTINATION_MEMORY) {
			s_memory_enqueue_requests.fetch_add(1, std::memory_order_relaxed);
		}
#endif
		std::lock_guard<std::mutex> lock(context_mutex);
		if (gpu_destination) {
			gpu_requests_pending = true;
		}
		pending_request_count++;
		if (!p_skip_maintenance) {
			pending_sync_request_count++;
		}
		Dictionary report;
		report["actual_destination_type"] = static_cast<int>(p_request->get_destination_type());
		report["actual_backend"] = active_backend->get_name();
		const bool gpu_decompression_pending =
				(p_request->get_compression_format() == DSRequest::COMPRESSION_GDEFLATE ||
						(p_request->get_compression_format() == DSRequest::COMPRESSION_ZSTD &&
								zstd_support_tier >= 2)) &&
				active_backend->get_name() == "Win32DirectStorage";
		// Keep the legacy pending key shape, but remember whether routing was
		// actually enabled now, while the request is being submitted. Use the
		// locked helper: the lifecycle reader lock is already held here.
		const bool submitted_with_gpu = gpu_decompression_pending &&
				is_gpu_decompression_enabled_for_locked(p_request->get_compression_format());
		report["was_gpu_decompression_used"] = false;
		report["gpu_decompression_pending"] = gpu_decompression_pending;
		report["submitted_with_gpu_decompression"] = submitted_with_gpu;
		int64_t request_id = static_cast<int64_t>(p_request->get_instance_id());
		remove_report_locked(request_id);
		request_execution_reports[request_id] = report;
		tracked_requests[request_id] = p_request;
		pending_request_ids.insert(request_id);
		report_order.push_back(request_id);
		report_order_map[request_id] = std::prev(report_order.end());
		// Per-request finalize+evict only on the sync path; the stream flush
		// runs both once after submit (see flush_stream_async).
		if (!p_skip_maintenance) {
			finalize_completed_reports_locked();
			evict_old_reports_if_needed_locked();
		}
	}
	return enqueued;
}

int DSContext::get_pending_request_count() const {
	std::lock_guard<std::mutex> lock(context_mutex);
	return pending_request_count;
}

void DSContext::flush_batch() {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return;
	}
	collect_completed_results();
	bool had_gpu_requests = false;
	int submitted_request_count = 0;
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		had_gpu_requests = gpu_requests_pending;
		submitted_request_count = pending_request_count;
	}
	bool skip_submit = false;
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only: consume the one-shot seam so the staged batch stays in the slot,
	// exactly as submit_batch()'s pre-submit early returns leave it. Everything
	// below still runs, so the pending counters move as in production.
	skip_submit = skip_next_flush_submission.exchange(false);
#endif
	if (!skip_submit) {
		active_backend->submit_batch();
	}
	uint64_t backend_fence = 0;
#ifdef _WIN32
	if (active_backend->get_name() == "Win32DirectStorage") {
		backend_fence = active_backend->get_completion_fence();
	}
#endif
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		pending_request_ids.clear();
		pending_request_count = 0;
		pending_sync_request_count = 0;
		if (submitted_request_count > 0) {
			completion_fence = backend_fence != 0 ? backend_fence : completion_fence + 1;
		}
	}
	if (had_gpu_requests) {
		std::lock_guard<std::mutex> lock(context_mutex);
		gpu_requests_pending = false;
	}

	{
		std::lock_guard<std::mutex> lock(context_mutex);
		finalize_completed_reports_locked();
		evict_old_reports_if_needed_locked();
	}
}

Error DSContext::flush_batch_async() {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return ERR_UNCONFIGURED;
	}
	int submitted_request_count = 0;
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		submitted_request_count = pending_request_count;
	}
	if (submitted_request_count == 0) {
		return OK;
	}
	if (!active_backend->is_batch_complete()) {
		// All batch slots are occupied: the caller must wait/poll
		// (is_batch_complete / batch_completed) before flushing again.
		// Non-silent busy feedback instead of silently dropping the batch.
		return ERR_BUSY;
	}
	bool is_win32_backend = active_backend->get_name() == "Win32DirectStorage";
	// The backend claims the slot atomically under its own lock; false means
	// another submitter won after the check above. The staged requests stay in
	// the backend slot and the pending counts are untouched, so the next flush
	// retries them.
	if (!active_backend->submit_async()) {
		return ERR_BUSY;
	}
	uint64_t backend_fence = 0;
#ifdef _WIN32
	if (is_win32_backend) {
		backend_fence = active_backend->get_completion_fence();
	}
#endif
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		if (!is_win32_backend && submitted_request_count > 0) {
			pending_batch_request_counts.push_back(submitted_request_count);
		}
		if (is_win32_backend && submitted_request_count > 0) {
			async_batches_submitted_cache++;
		}
		pending_request_count = 0;
		pending_sync_request_count = 0;
		if (submitted_request_count > 0) {
			completion_fence = backend_fence != 0 ? backend_fence : completion_fence + 1;
		}
		pending_request_ids.clear();
		finalize_completed_reports_locked();
		evict_old_reports_if_needed_locked();
	}
	return OK;
}

Error DSContext::flush_stream_async() {
	// Batch-manager-only entry point for the async prewarm queue.
	// Never routes through sync flush_batch(): sync pending counts, pending id
	// sets and gpu flags are untouched. Drains stream_queue into the backend
	// via the stream internal enqueue (validation + tracking + Ref holding;
	// per-request collect/finalize hoisted to once per flush),
	// then submits non-blocking via submit_async().
	// Serialize flushes non-blockingly so a worker prewarm and main-thread
	// DSRuntime._process() cannot interleave staging into Win32Backend slots
	// concurrently or split a single flush across active_batch_slot flips.
	std::unique_lock<std::mutex> flush_lock(stream_flush_mutex, std::try_to_lock);
	if (!flush_lock.owns_lock()) {
		return ERR_BUSY;
	}
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return ERR_UNCONFIGURED;
	}
	const bool memory_only = stream_flush_is_memory_only();
	std::deque<Ref<DSRequest>> to_submit;
	bool has_staged_pending = false;
	{
		std::lock_guard<std::mutex> lock(stream_mutex);
		has_staged_pending = stream_pending_submit_requests.load(std::memory_order_acquire) > 0;
		if (stream_queue.empty() && !has_staged_pending) {
			return OK;
		}
	}
	// Harvest finished batches once (outside stream_mutex: collect takes
	// context_mutex + backend locks, and the established order is
	// context -> stream, never reversed) before checking slot state, so a
	// just-completed batch frees slots immediately instead of forcing an
	// ERR_BUSY retry next frame (one wasted main-thread frame).
	collect_completed_results();
	{
		std::lock_guard<std::mutex> lock(stream_mutex);
		has_staged_pending = stream_pending_submit_requests.load(std::memory_order_acquire) > 0;
		if (stream_queue.empty() && !has_staged_pending) {
			return OK;
		}
		if (!active_backend->has_free_batch_slot()) {
			// No free staging slot: keep the queue intact so the batch manager
			// can retry next frame instead of losing requests. A sibling slot may
			// still be in flight - that is now the normal pipelined case.
			return ERR_BUSY;
		}
		uint16_t cap = get_queue_capacity();
		const bool background_pacing = stream_background_pacing.load(std::memory_order_relaxed);
		const size_t subresource_budget = dsgd_budget::per_flush_subresource_budget(cap);
		const size_t max_logical_requests = dsgd_budget::per_flush_request_budget(cap, background_pacing);
		size_t accumulated_subresources = 0;
		while (!stream_queue.empty() && to_submit.size() < max_logical_requests) {
			Ref<DSRequest> next_req = stream_queue.front();
			// A terminal entry is not GPU work: let it through so the loop below
			// discards it instead of blocking every memory request behind it.
			if (memory_only && next_req.is_valid() &&
					next_req->get_status() != DSRequest::STATUS_FAILED) {
				const DSRequest::DSDestinationType destination_type = next_req->get_destination_type();
				if (destination_type == DSRequest::DESTINATION_GPU_BUFFER ||
						destination_type == DSRequest::DESTINATION_GPU_TEXTURE) {
					// Leave GPU work (and everything behind it) queued for the
					// next main-thread or render-thread flush. Strict FIFO.
					break;
				}
			}
			uint32_t req_cost = 1;
			if (next_req.is_valid()) {
				uint32_t subs = next_req->get_subresource_count();
				req_cost = (subs > 0) ? std::min(subs, 16u) : 1u;
			}
			if (!to_submit.empty() && accumulated_subresources + req_cost > subresource_budget) {
				break;
			}
			accumulated_subresources += req_cost;
			to_submit.push_back(next_req);
			stream_queue.pop_front();
		}
	}
	int submitted_request_count = 0;
	bool staged_has_gpu = false;
	std::deque<Ref<DSRequest>> unsubmitted_requests;
	for (std::deque<Ref<DSRequest>>::iterator it = to_submit.begin(); it != to_submit.end(); ++it) {
		Ref<DSRequest> request = *it;
		if (!request.is_valid()) {
			continue;
		}
		if (request->get_status() == DSRequest::STATUS_FAILED) {
			// Cancelled while queued (terminal already counted by cancel_prewarm).
			continue;
		}
		// Stream fast path: per-request collect/finalize hoisted out of this
		// main-thread loop (see enqueue_stream_request_internal); tag-reject
		// accounting stays inline so progress cannot stall.
		PlatformBackend::EnqueueOutcome outcome = PlatformBackend::EnqueueOutcome::TERMINAL;
		if (enqueue_stream_request_internal(request, &outcome)) {
			submitted_request_count++;
			const DSRequest::DSDestinationType destination_type = request->get_destination_type();
			if (destination_type == DSRequest::DESTINATION_GPU_BUFFER ||
					destination_type == DSRequest::DESTINATION_GPU_TEXTURE) {
				staged_has_gpu = true;
			}
		} else {
			// Retryability comes from the backend's classification, never from
			// matching its human-readable message: the text is for operators.
			if (outcome == PlatformBackend::EnqueueOutcome::TRANSIENT) {
				request->set_status(DSRequest::Status(0));
				request->set_error_message(String());
				unsubmitted_requests.push_back(request);
				for (++it; it != to_submit.end(); ++it) {
					if (it->is_valid() && (*it)->get_status() != DSRequest::STATUS_FAILED) {
						unsubmitted_requests.push_back(*it);
					}
				}
				break;
			} else {
				// Backend rejected: request is terminal (FAILED); count it so tag
				// progress cannot stall waiting for a request that will never run.
				count_stream_request_terminal(request);
			}
		}
	}
	if (!unsubmitted_requests.empty()) {
		std::lock_guard<std::mutex> lock(stream_mutex);
		for (auto rit = unsubmitted_requests.rbegin(); rit != unsubmitted_requests.rend(); ++rit) {
			stream_queue.push_front(*rit);
		}
	}
	if (submitted_request_count == 0 && !has_staged_pending) {
		return unsubmitted_requests.empty() ? OK : ERR_BUSY;
	}
	bool is_win32_backend = active_backend->get_name() == "Win32DirectStorage";
	if (!active_backend->submit_async()) {
		// Another submitter claimed the slot between the check above and here.
		// The requests are already staged in the backend slot; remember how many
		// so the next flush retries the submit even with an empty stream queue.
		// Publish the GPU flag before the counter so a reader that observes a
		// non-zero count cannot miss that a staged request needs the render thread.
		if (staged_has_gpu) {
			stream_pending_submit_has_gpu.store(true, std::memory_order_release);
		}
		stream_pending_submit_requests.fetch_add(submitted_request_count, std::memory_order_acq_rel);
		return ERR_BUSY;
	}
	const int pending_before = stream_pending_submit_requests.exchange(0, std::memory_order_acq_rel);
	stream_pending_submit_has_gpu.store(false, std::memory_order_release);
	const int batch_request_count = submitted_request_count + pending_before;
	uint64_t backend_fence = 0;
#ifdef _WIN32
	if (is_win32_backend) {
		backend_fence = active_backend->get_completion_fence();
	}
#endif
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		if (!is_win32_backend && batch_request_count > 0) {
			pending_batch_request_counts.push_back(batch_request_count);
		}
		if (is_win32_backend && batch_request_count > 0) {
			async_batches_submitted_cache++;
		}
		if (batch_request_count > 0) {
			completion_fence = backend_fence != 0 ? backend_fence : completion_fence + 1;
		}
		// Stream-only: sync pending counts/ids belong to flush_batch paths.
		finalize_completed_reports_locked();
		evict_old_reports_if_needed_locked();
	}
	return OK;
}

bool DSContext::has_stream_pending() const {
	std::lock_guard<std::mutex> lock(stream_mutex);
	return !stream_queue.empty() || stream_pending_submit_requests.load(std::memory_order_acquire) > 0;
}

bool DSContext::has_stream_gpu_pending() const {
	std::lock_guard<std::mutex> lock(stream_mutex);
	// Requests staged into the backend but not yet submitted still belong to
	// this thread's enqueue path; a GPU destination there would need the render
	// thread again when the next flush retries the submit.
	if (stream_pending_submit_requests.load(std::memory_order_acquire) > 0 &&
			stream_pending_submit_has_gpu.load(std::memory_order_acquire)) {
		return true;
	}
	for (const Ref<DSRequest> &request : stream_queue) {
		if (!request.is_valid() || request->get_status() == DSRequest::STATUS_FAILED) {
			continue;
		}
		const DSRequest::DSDestinationType destination_type = request->get_destination_type();
		if (destination_type == DSRequest::DESTINATION_GPU_BUFFER ||
				destination_type == DSRequest::DESTINATION_GPU_TEXTURE) {
			return true;
		}
	}
	return false;
}

int DSContext::get_stream_pending_count() const {
	std::lock_guard<std::mutex> lock(stream_mutex);
	return static_cast<int>(stream_queue.size()) + stream_pending_submit_requests.load(std::memory_order_acquire);
}

uint64_t DSContext::prewarm_async(const PackedStringArray &p_paths) {
	// Tag issuance: allocates a fresh tag and registers the expected request
	// total for progress queries. Path remapping, dedup and actual DSRequest
	// creation/enqueue belong to the preloader, which fills this tag via
	// enqueue_request(req, true) with a matching cancellation_tag.
	std::lock_guard<std::mutex> lock(stream_mutex);
	uint64_t tag = next_stream_tag++;
	if (next_stream_tag == 0) {
		next_stream_tag = 1; // wrap guard: tag 0 stays reserved for untagged
	}
	StreamTagInfo info;
	info.tag = tag;
	info.total = p_paths.size();
	stream_tags[tag] = info;
	return tag;
}

bool DSContext::is_prewarm_complete(uint64_t p_tag) const {
	std::lock_guard<std::mutex> lock(stream_mutex);
	std::unordered_map<uint64_t, StreamTagInfo>::const_iterator it = stream_tags.find(p_tag);
	if (it == stream_tags.end()) {
		return true; // unknown tag: nothing pending
	}
	const StreamTagInfo &info = it->second;
	if (info.aborted) {
		// No request can complete this tag any more (the context was shut down,
		// or the backend that held them is gone): nothing is pending.
		return true;
	}
	if (info.cancel_requested) {
		for (std::deque<Ref<DSRequest>>::const_iterator qit = stream_queue.begin(); qit != stream_queue.end(); ++qit) {
			if (qit->is_valid() && (*qit)->get_cancellation_tag() == p_tag) {
				return false;
			}
		}
		if (info.completed < info.total) {
			return false;
		}
		return true;
	}
	if (info.completed < info.total) {
		return false;
	}
	for (std::deque<Ref<DSRequest>>::const_iterator qit = stream_queue.begin(); qit != stream_queue.end(); ++qit) {
		if (qit->is_valid() && (*qit)->get_cancellation_tag() == p_tag) {
			return false;
		}
	}
	return true;
}

Vector2i DSContext::get_prewarm_progress(uint64_t p_tag) const {
	std::lock_guard<std::mutex> lock(stream_mutex);
	std::unordered_map<uint64_t, StreamTagInfo>::const_iterator it = stream_tags.find(p_tag);
	if (it == stream_tags.end()) {
		return Vector2i(0, 0);
	}
	int done = MIN(it->second.completed, it->second.total);
	return Vector2i(done, it->second.total);
}

void DSContext::set_prewarm_total(uint64_t p_tag, int p_total) {
	std::lock_guard<std::mutex> lock(stream_mutex);
	StreamTagInfo &info = stream_tags[p_tag];
	info.tag = p_tag;
	info.total = MAX(0, p_total);
	info.fixed_total = true;
}

void DSContext::count_stream_terminal_failure(uint64_t p_tag) {
	std::lock_guard<std::mutex> lock(stream_mutex);
	std::unordered_map<uint64_t, StreamTagInfo>::iterator it = stream_tags.find(p_tag);
	if (it != stream_tags.end()) {
		it->second.completed++;
	}
}

void DSContext::cancel_prewarm(uint64_t p_tag) {
	// Cancel semantics: DSRequest has no cancelled status value, so cancelled
	// requests are marked finished FAILED with a "cancelled" message.
	// Completion threads treat non-pending requests as dropped: buffers are
	// released and freed RIDs are never written. Refs stay held
	// (stream_queue until drained here, tracked_requests until finalize)
	// so there is no use-after-free.
	const String cancel_message = "Prewarm cancelled (tag " + String::num_uint64(p_tag) + ").";
	{
		std::lock_guard<std::mutex> lock(stream_mutex);
		StreamTagInfo &info = stream_tags[p_tag];
		info.tag = p_tag;
		info.cancel_requested = true;
		std::deque<Ref<DSRequest>> remaining;
		for (std::deque<Ref<DSRequest>>::iterator it = stream_queue.begin(); it != stream_queue.end(); ++it) {
			Ref<DSRequest> request = *it;
			if (request.is_valid() && request->get_cancellation_tag() == p_tag &&
					request->get_status() != DSRequest::STATUS_COMPLETED &&
					request->get_status() != DSRequest::STATUS_FAILED) {
				request->set_status(DSRequest::STATUS_FAILED);
				request->set_error_message(cancel_message);
				info.cancelled++;
				info.completed++;
			} else {
				remaining.push_back(request);
			}
		}
		stream_queue.swap(remaining);
	}
	{
		bool backend_gone = false;
		{
			std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
			backend_gone = !initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend;
		}
		if (backend_gone) {
			// The requests already handed to the backend can no longer be
			// accounted: the backend that would report them is gone. Retire the
			// tag so the cancellation does not leave it "loading" forever.
			std::lock_guard<std::mutex> stream_lock(stream_mutex);
			StreamTagInfo &stale = stream_tags[p_tag];
			stale.tag = p_tag;
			stale.cancel_requested = true;
			stale.aborted = true;
			return;
		}
		active_backend->cancel_requests_with_tag(p_tag);
	}
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		for (std::unordered_map<int64_t, Ref<DSRequest>>::iterator it = tracked_requests.begin(); it != tracked_requests.end(); ++it) {
			Ref<DSRequest> request = it->second;
			if (request.is_valid() && request->get_cancellation_tag() == p_tag) {
				DSRequest::Status status = request->get_status();
				if (status != DSRequest::STATUS_COMPLETED && status != DSRequest::STATUS_FAILED) {
					request->set_status(DSRequest::STATUS_FAILED);
					request->set_error_message(cancel_message);
				}
			}
		}
		finalize_completed_reports_locked(); // releases terminal Refs; hook bumps per-tag completed
		evict_old_reports_if_needed_locked();
	}
}

bool DSContext::is_tag_cancelled(uint64_t p_tag) const {
	if (p_tag == 0) {
		return false;
	}
	std::lock_guard<std::mutex> lock(stream_mutex);
	std::unordered_map<uint64_t, StreamTagInfo>::const_iterator it = stream_tags.find(p_tag);
	return it != stream_tags.end() && it->second.cancel_requested;
}

bool DSContext::is_resource_in_flight(const RID &p_rid) const {
	if (!p_rid.is_valid()) {
		return false;
	}
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return false;
	}
	return active_backend->is_resource_in_flight(p_rid);
}

void DSContext::set_stream_background_pacing(bool p_enabled) {
	// The atomic is the whole request. The tick thread is the only writer of
	// DSStreamDriver's plain pacing fields; it consumes this value at the next
	// tick start in tick_stream(), so callers on any thread cannot race tick().
	stream_background_pacing.store(p_enabled, std::memory_order_relaxed);
}

bool DSContext::is_stream_background_pacing() const {
	return stream_background_pacing.load(std::memory_order_relaxed);
}

bool DSContext::tick_stream(double p_delta, bool p_streaming_active) {
	// Hold the tick guard across tick() so join_stream_tasks_locked() cannot
	// delete the driver mid-tick. init_mutex is released before tick() starts
	// so pacing setters and getters are not blocked for the whole slice.
	std::lock_guard<std::mutex> tick_lock(stream_tick_mutex);
	DSStreamDriver *driver = nullptr;
	{
		std::lock_guard<std::mutex> lock(init_mutex);
		if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire)) {
			return false;
		}
		if (stream_driver == nullptr) {
			stream_driver = new DSStreamDriver();
			stream_driver->set_slice_debug(stream_slice_debug);
			stream_driver->apply_pacing_config(stream_pacing_config);
			stream_pacing_config_pending = false;
			stream_slice_debug_pending = false;
			stream_reset_stats_pending = false;
		} else {
			if (stream_pacing_config_pending) {
				stream_driver->apply_pacing_config(stream_pacing_config);
				stream_pacing_config_pending = false;
			}
			if (stream_slice_debug_pending) {
				stream_driver->set_slice_debug(stream_slice_debug);
				stream_slice_debug_pending = false;
			}
		}
		// Consume the pacing request on the tick thread, under init_mutex and
		// before tick() begins. A fresh driver already starts in the default
		// false mode, so this also seeds the mode set at driver creation.
		const bool requested_bg = is_stream_background_pacing();
		if (stream_driver->get_pacing().background_pacing != requested_bg) {
			stream_driver->set_background_pacing(requested_bg);
		}
		if (stream_reset_stats_pending) {
			stream_driver->reset_stats();
			stream_reset_stats_pending = false;
		}
		driver = stream_driver;
	}
	return driver->tick(p_delta, p_streaming_active || has_stream_pending());
}

String DSContext::get_stream_pressure_label() const {
	std::lock_guard<std::mutex> lock(init_mutex);
	if (stream_driver == nullptr) {
		return String();
	}
	return stream_driver->get_slice_label();
}

double DSContext::get_stream_slice_ema_ms() const {
	std::lock_guard<std::mutex> lock(init_mutex);
	if (stream_driver == nullptr) {
		return 0.0;
	}
	return stream_driver->get_slice_ema_ms();
}

Dictionary DSContext::get_stream_slice_stats() const {
	std::lock_guard<std::mutex> lock(init_mutex);
	if (stream_driver == nullptr) {
		return Dictionary();
	}
	return stream_driver->get_slice_stats();
}

void DSContext::set_stream_pacing_config(const Dictionary &p_config) {
	std::lock_guard<std::mutex> lock(init_mutex);
	stream_pacing_config = p_config.duplicate(true);
	stream_pacing_config_pending = true;
}

Dictionary DSContext::get_stream_pacing_config() const {
	std::lock_guard<std::mutex> lock(init_mutex);
	if (stream_driver != nullptr) {
		return stream_driver->get_pacing_config();
	}
	return stream_pacing_config;
}

void DSContext::set_stream_slice_debug(bool p_enabled) {
	std::lock_guard<std::mutex> lock(init_mutex);
	stream_slice_debug = p_enabled;
	stream_slice_debug_pending = true;
}

bool DSContext::is_stream_slice_debug() const {
	std::lock_guard<std::mutex> lock(init_mutex);
	return stream_slice_debug;
}

void DSContext::reset_stream_slice_stats() {
	std::lock_guard<std::mutex> lock(init_mutex);
	stream_reset_stats_pending = true;
}

int64_t DSContext::queue_scene_prep(int64_t p_scene_tag, const PackedStringArray &p_paths,
		int p_chunk_size, bool p_prefer_gpu, int64_t p_max_chunk_bytes, bool p_paced_cpu,
		const String &p_scene_path) {
	return DSPreloader::queue_scene_prep(p_scene_tag, p_paths, p_chunk_size,
			p_prefer_gpu, p_max_chunk_bytes, p_paced_cpu, p_scene_path);
}

Array DSContext::take_completed_scene_preps() {
	return DSPreloader::take_completed_scene_preps();
}

void DSContext::cancel_scene_prep(int64_t p_scene_tag) {
	DSPreloader::cancel_scene_prep(p_scene_tag);
}

bool DSContext::is_batch_complete() const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!active_backend) {
		return true;
	}
#ifdef _WIN32
	if (active_backend->get_name() == "Win32DirectStorage") {
		return active_backend->is_batch_complete();
	}
#endif
	// For fallback backend, completion is determined by backend state; guard pending counts.
	std::lock_guard<std::mutex> lock(context_mutex);
	return active_backend->is_batch_complete();
}

bool DSContext::has_pending_results() const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return false;
	}
#ifdef _WIN32
	if (active_backend->get_name() == "Win32DirectStorage") {
		return static_cast<Win32Backend *>(active_backend)->has_pending_results();
	}
#endif
	std::lock_guard<std::mutex> lock(context_mutex);
	return active_backend->is_batch_complete() && !pending_batch_request_counts.empty();
}

bool DSContext::has_harvestable_results() const {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return false;
	}
#ifdef _WIN32
	if (active_backend->get_name() == "Win32DirectStorage") {
		// Win32Backend checks both slots for completion_ready; a finished sibling
		// can be harvested while the other slot is still in flight.
		return static_cast<Win32Backend *>(active_backend)->has_pending_results();
	}
#endif
	std::lock_guard<std::mutex> lock(context_mutex);
	return active_backend->is_batch_complete() && !pending_batch_request_counts.empty();
}

void DSContext::collect_completed_results() {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return;
	}

	#ifdef _WIN32
	if (active_backend->get_name() == "Win32DirectStorage") {
		Win32Backend *backend = static_cast<Win32Backend *>(active_backend);
		if (backend->has_pending_results()) {
			bool has_gpu_pending = false;
			{
				std::lock_guard<std::mutex> lock(context_mutex);
				has_gpu_pending = gpu_requests_pending;
			}
			if (has_gpu_pending && !validate_d3d12_rendering_device_active("DirectStorage async completion")) {
				return;
			}
			uint64_t fence_value = 0;
			int completed_count = 0;
			int error_code = 0;
			String error_message;
			while (backend->collect_completed_batch(fence_value, completed_count, error_code, error_message)) {
				if (error_code != 0) {
					call_deferred("emit_signal", "batch_failed", error_code, error_message);
				} else {
					call_deferred("emit_signal", "batch_completed", static_cast<int64_t>(fence_value), completed_count);
				}
			}
		}
		{
			std::lock_guard<std::mutex> lock(context_mutex);
			finalize_completed_reports_locked();
			evict_old_reports_if_needed_locked();
			if (gpu_requests_pending && backend->is_batch_complete()) {
				gpu_requests_pending = false;
			}
		}
		return;
	}
	#endif

	{
		std::lock_guard<std::mutex> lock(context_mutex);
		if (!active_backend->is_batch_complete() || pending_batch_request_counts.empty()) {
			return;
		}
	}
	active_backend->collect_completed_results();
	int completed_count = 0;
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		if (pending_batch_request_counts.empty()) {
			return;
		}
		int submitted_count = pending_batch_request_counts.front();
		pending_batch_request_counts.pop_front();
		// Report actual succeeded requests, not merely submitted ones:
		// failed requests carry STATUS_FAILED and must not inflate the count.
		int succeeded_count = 0;
		for (std::unordered_map<int64_t, Ref<DSRequest>>::const_iterator it = tracked_requests.begin(); it != tracked_requests.end(); ++it) {
			if (it->second.is_valid() && it->second->get_status() == DSRequest::STATUS_COMPLETED) {
				succeeded_count++;
			}
		}
		completed_count = succeeded_count <= submitted_count ? succeeded_count : submitted_count;
		finalize_completed_reports_locked();
		evict_old_reports_if_needed_locked();
	}
	bool has_gpu_pending = false;
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		has_gpu_pending = gpu_requests_pending;
	}
	if (has_gpu_pending) {
		if (!validate_d3d12_rendering_device_active("DirectStorage async completion")) {
			return;
		}
		std::lock_guard<std::mutex> lock(context_mutex);
		gpu_requests_pending = false;
	}
	call_deferred("emit_signal", "batch_completed", static_cast<int64_t>(get_completion_fence()), completed_count);
}

void DSContext::cancel_requests_with_tag(uint64_t p_tag) {
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return;
	}
	std::unordered_set<int64_t> cancelled_pending_request_ids;
	{
		std::lock_guard<std::mutex> lock(context_mutex);
		for (std::unordered_set<int64_t>::const_iterator it = pending_request_ids.begin(); it != pending_request_ids.end(); ++it) {
			std::unordered_map<int64_t, Ref<DSRequest>>::const_iterator request_it = tracked_requests.find(*it);
			if (request_it != tracked_requests.end() && request_it->second.is_valid() &&
					request_it->second->get_cancellation_tag() == p_tag) {
				cancelled_pending_request_ids.insert(*it);
			}
		}
	}
	active_backend->cancel_requests_with_tag(p_tag);
	std::lock_guard<std::mutex> lock(context_mutex);
	for (std::unordered_set<int64_t>::const_iterator it = cancelled_pending_request_ids.begin(); it != cancelled_pending_request_ids.end(); ++it) {
		pending_request_ids.erase(*it);
		// Mark finished (FAILED + message) so completion threads drop buffers
		// and never write freed RIDs. There is no cancelled status on
		// DSRequest; FAILED is the finished-dropped state. Refs stay held
		// in tracked_requests until finalize below: no use-after-free.
		std::unordered_map<int64_t, Ref<DSRequest>>::const_iterator request_it = tracked_requests.find(*it);
		if (request_it != tracked_requests.end() && request_it->second.is_valid()) {
			DSRequest::Status status = request_it->second->get_status();
			if (status != DSRequest::STATUS_COMPLETED && status != DSRequest::STATUS_FAILED) {
				request_it->second->set_status(DSRequest::STATUS_FAILED);
				request_it->second->set_error_message("Request cancelled (tag " + String::num_uint64(p_tag) + ").");
			}
		}
	}
	if (cancelled_pending_request_ids.size() >= static_cast<size_t>(pending_request_count)) {
		pending_request_count = 0;
	} else {
		pending_request_count -= static_cast<int>(cancelled_pending_request_ids.size());
	}
	if (static_cast<int>(cancelled_pending_request_ids.size()) >= pending_sync_request_count) {
		pending_sync_request_count = 0;
	} else {
		pending_sync_request_count -= static_cast<int>(cancelled_pending_request_ids.size());
	}
	if (!pending_batch_request_counts.empty()) {
		pending_batch_request_counts.clear();
	}
	finalize_completed_reports_locked();
	evict_old_reports_if_needed_locked();
}

void DSContext::set_staging_buffer_size_mb(int64_t p_size_mb) {
	const uint32_t resolved = clamp_staging_buffer_size_mb_signed(p_size_mb);
	requested_staging_buffer_size_mb.store(resolved, std::memory_order_release);
	staging_buffer_size_mb.store(resolved, std::memory_order_release);
	runtime_override_mask.fetch_or(OVERRIDE_STAGING_BUFFER_SIZE_MB, std::memory_order_release);
}

uint32_t DSContext::get_staging_buffer_size_mb() const {
	return staging_buffer_size_mb.load();
}

void DSContext::set_disable_gpu_decompression(bool p_disable) {
	disable_gpu_decompression.store(p_disable);
	runtime_override_mask.fetch_or(OVERRIDE_DISABLE_GPU_DECOMPRESSION, std::memory_order_release);
	if (!p_disable) {
		// Re-enabling is live only when the SDK instance was configured with GPU
		// support. A locked-off instance needs a fresh initialize() cycle.
		bool locked_off = false;
		{
			std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
			locked_off = initialized.load(std::memory_order_acquire) &&
					!shut_down.load(std::memory_order_acquire) && active_backend &&
					active_backend->is_gpu_decompression_config_locked_off();
		}
		if (locked_off && !s_gpu_reenable_warned.exchange(true)) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
			s_live_gpu_reenable_warning_count.fetch_add(1, std::memory_order_release);
#endif
			UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) +
					"GPU decompression was locked off when the DirectStorage runtime was configured. "
					"Set dsgd_extension/disable_gpu_decompression=false before startup, then call "
					"shutdown_ds() + initialize_ds() to re-enable it for this runtime instance.");
		}
	}
}

bool DSContext::get_disable_gpu_decompression() const {
	return disable_gpu_decompression.load();
}

void DSContext::set_disable_gpu_decompression_metacommand(bool p_disable) {
	disable_gpu_decompression_metacommand.store(p_disable);
	runtime_override_mask.fetch_or(OVERRIDE_DISABLE_GPU_DECOMPRESSION_METACOMMAND, std::memory_order_release);
}

bool DSContext::get_disable_gpu_decompression_metacommand() const {
	return disable_gpu_decompression_metacommand.load();
}

void DSContext::set_force_disable_bypass_io(bool p_disable) {
	force_disable_bypass_io.store(p_disable);
	runtime_override_mask.fetch_or(OVERRIDE_FORCE_DISABLE_BYPASS_IO, std::memory_order_release);
}

bool DSContext::get_force_disable_bypass_io() const {
	return force_disable_bypass_io.load();
}

void DSContext::set_force_software_fallback(bool p_force) {
	force_software_fallback.store(p_force, std::memory_order_release);
	runtime_override_mask.fetch_or(OVERRIDE_FORCE_SOFTWARE_FALLBACK, std::memory_order_release);
}

bool DSContext::get_force_software_fallback() const {
	return force_software_fallback.load(std::memory_order_acquire);
}

void DSContext::set_auto_tune_for_integrated_gpu(bool p_enable) {
	auto_tune_for_integrated_gpu.store(p_enable);
	runtime_override_mask.fetch_or(OVERRIDE_AUTO_TUNE_INTEGRATED_GPU, std::memory_order_release);
}

bool DSContext::get_auto_tune_for_integrated_gpu() const {
	return auto_tune_for_integrated_gpu.load();
}

void DSContext::set_auto_tune_for_low_vram_gpu(bool p_enable) {
	auto_tune_for_low_vram_gpu.store(p_enable);
	runtime_override_mask.fetch_or(OVERRIDE_AUTO_TUNE_LOW_VRAM_GPU, std::memory_order_release);
}

bool DSContext::get_auto_tune_for_low_vram_gpu() const {
	return auto_tune_for_low_vram_gpu.load();
}

void DSContext::set_queue_capacity(int64_t p_capacity) {
	const uint16_t resolved = clamp_queue_capacity_signed(p_capacity);
	requested_queue_capacity.store(resolved, std::memory_order_release);
	queue_capacity.store(resolved, std::memory_order_release);
	runtime_override_mask.fetch_or(OVERRIDE_QUEUE_CAPACITY, std::memory_order_release);
}

uint16_t DSContext::get_queue_capacity() const {
	return queue_capacity.load();
}

void DSContext::set_max_cpu_threads(int p_threads) {
	(void)ds_set_max_cpu_threads(static_cast<int64_t>(p_threads));
	runtime_override_mask.fetch_or(OVERRIDE_MAX_CPU_THREADS, std::memory_order_release);
}

int DSContext::get_max_cpu_threads() const {
	return ds_get_max_cpu_threads();
}

void DSContext::reset_runtime_overrides() {
	// Clears the source-of-truth latch only. Current values stay as they are;
	// the next initialize_ds() re-reads ProjectSettings for these fields.
	// max_cpu_threads is the exception: it has no initialize_ds() read, so
	// clearing its latch recomputes the budget from ProjectSettings at once.
	runtime_override_mask.store(0, std::memory_order_release);
	ds_reset_max_cpu_threads_override();
}

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
void DSContext::_debug_set_initialization_window_hook_for_testing(const std::function<void()> &p_hook) {
	// Deliberately unlocked: callers install the hook before the initializing
	// thread starts and clear it after joining, so there is no concurrent access.
	// Taking init_mutex here would deadlock against initialize_ds(), which holds it
	// for the whole window the hook is designed to hold open.
	initialization_window_hook = p_hook;
}

void DSContext::_debug_skip_next_flush_submission_for_testing() {
	// Test-only seam, see the header. Atomic because a stream flush on another
	// thread may be the one that consumes it.
	skip_next_flush_submission.store(true, std::memory_order_release);
}

int64_t DSContext::_debug_last_finalized_gpu_attribution_for_testing() const {
	return last_finalized_gpu_attribution.load(std::memory_order_acquire);
}

int64_t DSContext::_get_live_gpu_reenable_warning_count_for_testing() const {
	return s_live_gpu_reenable_warning_count.load(std::memory_order_acquire);
}

void DSContext::_debug_reset_gpu_reenable_warning_for_testing() {
	s_gpu_reenable_warned.store(false, std::memory_order_release);
}

void DSContext::_debug_set_zstd_support_tier_override_for_testing(int p_tier) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_zstd_support_tier_override.store(p_tier, std::memory_order_release);
#else
	(void)p_tier;
#endif
}

void DSContext::_debug_reset_zstd_tier_public_lock_calls_for_testing() {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_zstd_tier_public_lock_calls.store(0, std::memory_order_release);
#endif
}

int64_t DSContext::_debug_zstd_tier_public_lock_calls_for_testing() const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	return s_zstd_tier_public_lock_calls.load(std::memory_order_acquire);
#else
	return 0;
#endif
}

void DSContext::_debug_set_zstd_request_path_disallowed_for_testing(bool p_disallowed) {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_zstd_request_path_forced_disallowed.store(p_disallowed, std::memory_order_release);
#else
	(void)p_disallowed;
#endif
}

void DSContext::_debug_reset_zstd_enqueue_request_count_for_testing() {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_zstd_enqueue_requests.store(0, std::memory_order_release);
#endif
}

int64_t DSContext::_debug_zstd_enqueue_request_count_for_testing() const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	return s_zstd_enqueue_requests.load(std::memory_order_acquire);
#else
	return 0;
#endif
}

void DSContext::_debug_reset_memory_enqueue_request_count_for_testing() {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	s_memory_enqueue_requests.store(0, std::memory_order_release);
#endif
}

int64_t DSContext::_debug_memory_enqueue_request_count_for_testing() const {
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	return s_memory_enqueue_requests.load(std::memory_order_acquire);
#else
	return 0;
#endif
}

void DSContext::_debug_set_codec_benchmark_editor_host_override_for_testing(int p_value) {
	_debug_codec_benchmark_editor_host_override_for_testing = p_value;
}

void DSContext::_debug_reset_codec_benchmark_upload_rid_counts_for_testing() {
	_debug_codec_benchmark_upload_created_for_testing = 0;
	_debug_codec_benchmark_upload_freed_for_testing = 0;
}

int64_t DSContext::_debug_codec_benchmark_upload_rids_created_for_testing() const {
	return _debug_codec_benchmark_upload_created_for_testing;
}

int64_t DSContext::_debug_codec_benchmark_upload_rids_freed_for_testing() const {
	return _debug_codec_benchmark_upload_freed_for_testing;
}

void DSContext::_debug_set_gpu_decompression_config_locked_off_for_testing(bool p_value) {
#ifdef _WIN32
	// Test-only seam, see the header. Takes the reader lock so the forced state
	// cannot be installed while shutdown_ds_locked() retires the backend.
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return;
	}
	if (active_backend->get_name() != "Win32DirectStorage") {
		return;
	}
	static_cast<Win32Backend *>(active_backend)->_debug_set_gpu_decompression_config_locked_off_for_testing(p_value);
#else
	(void)p_value;
#endif
}

int64_t DSContext::_get_gpu_decompression_support_cache_reset_count_for_testing() const {
#if defined(_WIN32) && (defined(DEBUG_ENABLED) || defined(DEV_ENABLED))
	return s_support_cache_reset_count.load(std::memory_order_acquire);
#else
	return 0;
#endif
}

bool DSContext::_debug_config_fields_are_atomic_for_testing() const {
	return ds_is_atomic_type<decltype(staging_buffer_size_mb)>::value &&
			ds_is_atomic_type<decltype(disable_gpu_decompression)>::value &&
			ds_is_atomic_type<decltype(disable_gpu_decompression_metacommand)>::value &&
			ds_is_atomic_type<decltype(force_disable_bypass_io)>::value &&
			ds_is_atomic_type<decltype(force_software_fallback)>::value &&
			ds_is_atomic_type<decltype(auto_tune_for_integrated_gpu)>::value &&
			ds_is_atomic_type<decltype(auto_tune_for_low_vram_gpu)>::value &&
			ds_is_atomic_type<decltype(queue_capacity)>::value;
}

void DSContext::_debug_set_backend_fence_counters_for_testing(int p_queue_index, uint64_t p_completion_value, uint64_t p_completed_value) {
#ifdef _WIN32
	// Test-only seam, see the header. Takes the reader lock so it cannot pin
	// counters while shutdown_ds_locked() is retiring the backend.
	std::shared_lock<std::shared_mutex> backend_lock(backend_lifecycle_mutex);
	if (!initialized.load(std::memory_order_acquire) || shut_down.load(std::memory_order_acquire) || !active_backend) {
		return;
	}
	if (active_backend->get_name() != "Win32DirectStorage") {
		return;
	}
	static_cast<Win32Backend *>(active_backend)->_debug_set_queue_fence_counters_for_testing(p_queue_index, p_completion_value, p_completed_value);
#else
	(void)p_queue_index;
	(void)p_completion_value;
	(void)p_completed_value;
#endif
}

int DSContext::_debug_abandoned_backend_count_for_testing() const {
	// The vector is written only from shutdown_ds_locked(), under this same lock.
	std::lock_guard<std::mutex> lock(init_mutex);
	return static_cast<int>(abandoned_backends.size());
}

void DSContext::_debug_reset_stream_worker_leak_for_testing() {
	std::lock_guard<std::mutex> lock(init_mutex);
	stream_worker_leaked = false;
}

void DSContext::_debug_set_autotune_adapter_for_testing(bool p_available, bool p_integrated, int64_t p_dedicated_vram_mb) {
	g_autotune_adapter_available.store(p_available, std::memory_order_release);
	g_autotune_adapter_integrated.store(p_integrated, std::memory_order_release);
	g_autotune_dedicated_vram_mb.store(p_dedicated_vram_mb, std::memory_order_release);
	g_autotune_adapter_override.store(true, std::memory_order_release);
}

void DSContext::_debug_clear_autotune_adapter_for_testing() {
	g_autotune_adapter_override.store(false, std::memory_order_release);
}
#endif

// ---------------------------------------------------------------------------
// Editor codec benchmark probe
//
// Measures decompression routes on generated .dstex fixtures (512x512 RGBA8,
// one mip, blocky compressible pattern) without touching routing state,
// DSTextureCache, ResourceCache, or ProjectSettings. Fixture creation stays in
// start_codec_benchmark(); the fresh-fixture NVMe settle probe and every leg
// iteration are driven by poll_codec_benchmark() as bounded non-blocking state
// transitions: submissions use flush_batch_async()/FallbackBackend::submit_async(),
// completion is observed by polling without a fence wait, and cancellation stops
// new work and drains or abandons in-flight ownership safely. Fixtures are
// persisted under <target_dir>/bench_fixtures/v2 and reused across runs to avoid
// paying the post-write NVMe settle cliff on every run; pass clean_fixtures=true
// to delete them on completion.
// ---------------------------------------------------------------------------

static int64_t codec_benchmark_now_msec() {
	const Time *time = Time::get_singleton();
	return time != nullptr ? static_cast<int64_t>(time->get_ticks_msec()) : 0;
}

static uint64_t codec_benchmark_now_usec() {
	const Time *time = Time::get_singleton();
	return time != nullptr ? static_cast<uint64_t>(time->get_ticks_usec()) : 0;
}

static double codec_benchmark_terminal_elapsed_ms(const Vector<Ref<DSRequest>> &p_requests,
		uint64_t p_submit_usec, int64_t p_submit_msec, int64_t p_now_msec) {
	uint64_t latest_usec = 0;
	for (int i = 0; i < p_requests.size(); i++) {
		if (p_requests[i].is_valid()) {
			const uint64_t stamp = p_requests[i]->get_terminal_timestamp_usec();
			if (stamp > latest_usec) {
				latest_usec = stamp;
			}
		}
	}
	if (latest_usec > p_submit_usec) {
		return static_cast<double>(latest_usec - p_submit_usec) / 1000.0;
	}
	return static_cast<double>(std::max<int64_t>(0, p_now_msec - p_submit_msec));
}

static int64_t codec_benchmark_chunk_value(const std::vector<int64_t> &p_values, size_t p_index,
		int64_t p_fallback, bool p_chunked) {
	return p_chunked ? p_values[p_index] : p_fallback;
}

static bool codec_benchmark_validate_fixture_file(const Ref<DSTex> &p_tex, const String &p_path, int p_codec,
		int64_t p_expected_uncompressed, bool &r_zstd_validated, int64_t &r_mip_offset, int64_t &r_mip_size,
		int64_t &r_mip_uncompressed, int64_t &r_file_size, std::vector<int64_t> &r_chunk_offsets,
		std::vector<int64_t> &r_chunk_sizes, std::vector<int64_t> &r_chunk_uncompressed, String &r_note) {
	static const char *codec_names[3] = { "none", "gdeflate", "zstd" };
	r_zstd_validated = false;
	r_chunk_offsets.clear();
	r_chunk_sizes.clear();
	r_chunk_uncompressed.clear();
	Dictionary header = p_tex->read_header(p_path);
	if (header.is_empty()) {
		r_note = "fixture header unreadable";
		return false;
	}
	const int64_t stored_format = static_cast<int64_t>(header.get("compression_format", int64_t(-1)));
	PackedInt64Array mip_offsets = header.get("mip_offsets", PackedInt64Array());
	PackedInt32Array mip_sizes = header.get("mip_sizes", PackedInt32Array());
	PackedInt32Array mip_uncompressed = header.get("mip_uncompressed_sizes", PackedInt32Array());
	if (stored_format != p_codec || mip_offsets.is_empty() || mip_sizes.is_empty() || mip_uncompressed.is_empty()) {
		// The writer stores incompressible payloads verbatim as NONE and
		// template_release has no Zstd compressor; either way this leg
		// would measure the wrong codec, so it is skipped honestly.
		r_note = "fixture stored as format " + String::num_int64(stored_format) + ", not " + codec_names[p_codec];
		return false;
	}
	const int64_t mip_uncomp = static_cast<int64_t>(mip_uncompressed[0]);
	if (p_expected_uncompressed > 0 && mip_uncomp != p_expected_uncompressed) {
		r_note = "fixture uncompressed size mismatch";
		return false;
	}
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		r_note = "fixture reopen failed";
		return false;
	}
	r_mip_offset = static_cast<int64_t>(mip_offsets[0]);
	r_mip_size = static_cast<int64_t>(mip_sizes[0]);
	r_mip_uncompressed = mip_uncomp;
	r_file_size = static_cast<int64_t>(file->get_length());
	{
		const PackedInt64Array chunk_offsets = header.get("chunk_offsets", PackedInt64Array());
		const PackedInt32Array chunk_sizes = header.get("chunk_compressed_sizes", PackedInt32Array());
		const PackedInt32Array chunk_uncompressed = header.get("chunk_uncompressed_sizes", PackedInt32Array());
		const PackedInt32Array chunk_counts = header.get("mip_chunk_counts", PackedInt32Array());
		const int64_t chunk_count = !chunk_counts.is_empty() ? static_cast<int64_t>(chunk_counts[0]) : 0;
		if (chunk_count > 1 && chunk_offsets.size() >= chunk_count && chunk_sizes.size() >= chunk_count && chunk_uncompressed.size() >= chunk_count) {
			for (int64_t c = 0; c < chunk_count; c++) {
				r_chunk_offsets.push_back(static_cast<int64_t>(chunk_offsets[c]));
				r_chunk_sizes.push_back(static_cast<int64_t>(chunk_sizes[c]));
				r_chunk_uncompressed.push_back(static_cast<int64_t>(chunk_uncompressed[c]));
			}
		}
	}
	if (r_mip_size <= 0 || r_mip_uncompressed <= 0 || r_file_size <= 0) {
		r_note = "fixture payload sizes are zero";
		file->close();
		return false;
	}
	if (p_codec == static_cast<int>(DSRequest::COMPRESSION_ZSTD)) {
		// Validate each Zstd frame once here (untimed setup) so benchmark
		// requests can stamp prevalidated instead of paying a synchronous
		// validate_file_frame() walk inside every enqueue_request().
		bool ok = true;
		String validation_error;
		if (r_chunk_offsets.size() > 1) {
			for (size_t c = 0; c < r_chunk_offsets.size() && ok; c++) {
				ok = zstd_codec::validate_file_frame(file, static_cast<uint64_t>(r_chunk_offsets[c]),
						static_cast<uint64_t>(r_chunk_sizes[c]), static_cast<uint64_t>(r_chunk_uncompressed[c]), &validation_error) == OK;
			}
		} else {
			ok = zstd_codec::validate_file_frame(file, static_cast<uint64_t>(r_mip_offset),
					static_cast<uint64_t>(r_mip_size), static_cast<uint64_t>(r_mip_uncompressed), &validation_error) == OK;
		}
		if (!ok) {
			r_note = "fixture Zstd validation failed: " + validation_error;
			file->close();
			return false;
		}
		r_zstd_validated = true;
	}
	file->close();
	return true;
}

static String codec_benchmark_normalize_target_dir(const String &p_raw) {
	String dir = p_raw.strip_edges();
	while (dir.length() > 1 &&
			(dir.ends_with("/") || dir.ends_with("\\")) &&
			!dir.ends_with("://") &&
			!(dir.length() == 3 && dir[1] == ':' && (dir[2] == '/' || dir[2] == '\\'))) {
		dir = dir.substr(0, dir.length() - 1);
	}
	return dir;
}

bool DSContext::_codec_benchmark_setup_fixtures(const PackedByteArray &p_payload, String &r_error, bool &r_any_created) {
	r_any_created = false;
	CodecBenchmarkJob &job = codec_benchmark_job;
	Ref<DSTex> tex;
	tex.instantiate();
	ProjectSettings *ps = ProjectSettings::get_singleton();
	static const char *codec_names[3] = { "none", "gdeflate", "zstd" };
	for (int codec = 0; codec < 3; codec++) {
		CodecBenchmarkFixture &fx = job.fixtures[codec];
		fx = CodecBenchmarkFixture();
		if (job.temp_dir.is_empty()) {
			fx.note = "benchmark temp directory unavailable";
			continue;
		}
		String path = job.temp_dir + "/fixture_" + codec_names[codec] + ".dstex";
		if (FileAccess::file_exists(path)) {
			String reuse_note;
			if (codec_benchmark_validate_fixture_file(tex, path, codec, static_cast<int64_t>(p_payload.size()),
					fx.zstd_validated, fx.mip_offset, fx.mip_size, fx.mip_uncompressed, fx.file_size,
					fx.chunk_offsets, fx.chunk_sizes, fx.chunk_uncompressed, reuse_note)) {
				fx.path = path;
				fx.available = true;
				continue;
			}
			// Stale or mismatched fixture: remove before rewriting.
			const String abs_file = ps != nullptr ? ps->globalize_path(path) : path;
			const Error rm_err = DirAccess::remove_absolute(abs_file);
			if (rm_err != OK) {
				UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) +
						"Codec benchmark could not remove stale fixture '" + path + "' (error " + String::num_int64(rm_err) + ").");
			}
		}
		Error err = tex->write_to_file(path, p_payload, 512, 512, static_cast<int>(Image::FORMAT_RGBA8), 1, 3, false, false, 0, 0, 0, 0, codec);
		r_any_created = true;
		if (err != OK) {
			fx.note = "fixture write failed (error " + String::num_int64(err) + ")";
			continue;
		}
		if (codec_benchmark_validate_fixture_file(tex, path, codec, static_cast<int64_t>(p_payload.size()),
				fx.zstd_validated, fx.mip_offset, fx.mip_size, fx.mip_uncompressed, fx.file_size,
				fx.chunk_offsets, fx.chunk_sizes, fx.chunk_uncompressed, fx.note)) {
			fx.path = path;
			fx.available = true;
		}
	}
	return true;
}

void DSContext::_codec_benchmark_begin_settle_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	job.phase = CodecBenchmarkJob::Phase::SETTLE;
	job.settle_probe_inflight = false;
	job.settle_probe_staged = false;
	job.settle_has_prev = false;
	job.settle_prev_ms = 0.0;
	job.settle_start_msec = codec_benchmark_now_msec();
	job.settle_next_probe_msec = job.settle_start_msec;
	job.settle_requests.clear();
}

void DSContext::_codec_benchmark_settle_step_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	CodecBenchmarkIterationState &iter = job.iteration;
	const int64_t now = codec_benchmark_now_msec();
	if (job.phase != CodecBenchmarkJob::Phase::SETTLE) {
		return;
	}
	if (job.settle_probe_staged) {
		const Error err = flush_batch_async();
		if (err == ERR_BUSY) {
			return;
		}
		if (err != OK) {
			job.settle_probe_staged = false;
			job.settle_requests.clear();
			job.fixture_settle_ms = static_cast<double>(std::max<int64_t>(0, now - job.settle_start_msec));
			job.fingerprint["fixture_settle_ms"] = job.fixture_settle_ms;
			job.phase = CodecBenchmarkJob::Phase::ITERATION;
			return;
		}
		job.settle_probe_staged = false;
		job.settle_probe_inflight = true;
		job.settle_probe_submit_msec = now;
		return;
	}
	if (!job.settle_probe_inflight) {
		if (now < job.settle_next_probe_msec) {
			return;
		}
		job.settle_requests.clear();
		const int probe_frames = std::max(1, std::min(8, job.payload_frames));
		bool enqueued_any = false;
		for (int codec = 0; codec < 3; codec++) {
			const CodecBenchmarkFixture &fx = job.fixtures[codec];
			if (!fx.available) {
				continue;
			}
			for (int i = 0; i < probe_frames; i++) {
				Ref<DSRequest> req;
				req.instantiate();
				req->set_file_path(fx.path);
				req->set_offset(static_cast<uint64_t>(fx.mip_offset));
				req->set_size(fx.mip_size);
				req->set_uncompressed_size(fx.mip_size);
				req->set_compression_format(DSRequest::COMPRESSION_NONE);
				req->set_destination_type(DSRequest::DESTINATION_MEMORY);
				req->set_destination_buffer(PackedByteArray());
				req->set_priority(DSRequest::PRIORITY_NORMAL);
				if (!enqueue_request(req)) {
					break;
				}
				job.settle_requests.push_back(req);
				enqueued_any = true;
			}
		}
		if (!enqueued_any) {
			job.fixture_settle_ms = 0.0;
			job.fingerprint["fixture_settle_ms"] = 0.0;
			job.phase = CodecBenchmarkJob::Phase::ITERATION;
			return;
		}
		job.settle_probe_submit_usec = codec_benchmark_now_usec();
		const Error err = flush_batch_async();
		if (err == ERR_BUSY) {
			job.settle_probe_staged = true;
			return;
		}
		if (err != OK) {
			job.settle_requests.clear();
			job.fixture_settle_ms = static_cast<double>(std::max<int64_t>(0, now - job.settle_start_msec));
			job.fingerprint["fixture_settle_ms"] = job.fixture_settle_ms;
			job.phase = CodecBenchmarkJob::Phase::ITERATION;
			return;
		}
		job.settle_probe_inflight = true;
		job.settle_probe_submit_msec = now;
		return;
	}
	if (has_pending_results()) {
		collect_completed_results();
	}
	if (!is_batch_complete()) {
		if (now - job.settle_probe_submit_msec >= CODEC_BENCHMARK_BATCH_TIMEOUT_MS) {
			job.settle_probe_inflight = false;
			job.settle_requests.clear();
			job.fixture_settle_ms = static_cast<double>(std::max<int64_t>(0, now - job.settle_start_msec));
			job.fingerprint["fixture_settle_ms"] = job.fixture_settle_ms;
			job.phase = CodecBenchmarkJob::Phase::ITERATION;
		}
		return;
	}
	const double cur_ms = codec_benchmark_terminal_elapsed_ms(job.settle_requests,
			job.settle_probe_submit_usec, job.settle_probe_submit_msec, now);
	job.settle_probe_inflight = false;
	job.settle_requests.clear();
	const int64_t elapsed_ms = std::max<int64_t>(0, now - job.settle_start_msec);
	if (!job.settle_has_prev) {
		if (cur_ms <= 0.0) {
			job.fixture_settle_ms = 0.0;
			job.fingerprint["fixture_settle_ms"] = 0.0;
			job.phase = CodecBenchmarkJob::Phase::ITERATION;
			return;
		}
		job.settle_prev_ms = cur_ms;
		job.settle_has_prev = true;
		job.settle_next_probe_msec = now + CODEC_BENCHMARK_SETTLE_STEP_MS;
		return;
	}
	const bool stabilized = elapsed_ms >= CODEC_BENCHMARK_SETTLE_MIN_MS &&
			cur_ms > 0.0 && job.settle_prev_ms > 0.0 &&
			cur_ms >= job.settle_prev_ms * 0.85;
	if (stabilized || elapsed_ms >= CODEC_BENCHMARK_SETTLE_MAX_MS) {
		job.fixture_settle_ms = static_cast<double>(elapsed_ms);
		job.fingerprint["fixture_settle_ms"] = job.fixture_settle_ms;
		job.phase = CodecBenchmarkJob::Phase::ITERATION;
		return;
	}
	job.settle_prev_ms = cur_ms;
	job.settle_next_probe_msec = now + CODEC_BENCHMARK_SETTLE_STEP_MS;
	(void)iter;
}

void DSContext::_codec_benchmark_cleanup_temp_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	if (job.temp_dir.is_empty()) {
		return;
	}
	if (job.cleanup_skipped) {
		UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) +
				"Codec benchmark temp fixtures left in place because a request may still be in flight.");
		job.temp_dir = String();
		return;
	}
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const String absolute_dir = ps != nullptr ? ps->globalize_path(job.temp_dir) : job.temp_dir;
	if (job.clean_fixtures) {
		Ref<DirAccess> dir = DirAccess::open(job.temp_dir);
		if (dir.is_valid()) {
			PackedStringArray files = dir->get_files();
			for (int i = 0; i < files.size(); i++) {
				const String file_path = absolute_dir.path_join(files[i]);
				const Error rm_err = DirAccess::remove_absolute(file_path);
				if (rm_err != OK) {
					UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) +
							"Codec benchmark could not remove temp file '" + file_path + "' (error " + String::num_int64(rm_err) + ").");
				}
			}
		}
		const Error dir_err = DirAccess::remove_absolute(absolute_dir);
		if (dir_err != OK && DirAccess::dir_exists_absolute(absolute_dir)) {
			UtilityFunctions::push_warning(String(dsgd_log::EXTENSION_PREFIX) +
					"Codec benchmark could not remove temp dir '" + absolute_dir + "' (error " + String::num_int64(dir_err) + ").");
		}
	}
	job.temp_dir = String();
}

bool DSContext::_codec_benchmark_context_idle_locked() const {
	if (has_stream_pending() || has_stream_gpu_pending()) {
		return false;
	}
	if (!is_batch_complete() || has_pending_results()) {
		return false;
	}
	std::lock_guard<std::mutex> lock(context_mutex);
	return pending_sync_request_count == 0 && pending_batch_request_counts.empty() && !gpu_requests_pending;
}

void DSContext::_codec_benchmark_begin_iteration_locked(const String &p_route, int p_format, bool p_warmup, int p_frames) {
	CodecBenchmarkJob &job = codec_benchmark_job;
	const CodecBenchmarkFixture &fx = job.fixtures[p_format];
	CodecBenchmarkIterationState &it = job.iteration;
	it = CodecBenchmarkIterationState();
	it.route = p_route;
	it.format = p_format;
	it.warmup = p_warmup;
	it.frames = std::max(0, p_frames);
	it.chunked = fx.chunk_offsets.size() > 1;
	it.chunk_count = it.chunked ? fx.chunk_offsets.size() : 1;
	it.rows_per_chunk = it.chunked ? std::max<int64_t>(1, fx.chunk_uncompressed[0] / 2048) : 512;
	it.upload_enabled = (p_route == "cpu" || p_route == "software_fallback") && job.include_vram_upload;
	if (it.upload_enabled) {
		it.completed_buffers.resize(static_cast<size_t>(it.frames) * it.chunk_count);
	}
	it.stage = CodecBenchmarkIterationState::Stage::BEGIN;
}

bool DSContext::_codec_benchmark_create_iteration_textures_locked() {
	CodecBenchmarkIterationState &it = codec_benchmark_job.iteration;
	if (it.route != "gpu" && !it.upload_enabled) {
		return true;
	}
	RenderingServer *rs = safe_get_rendering_server();
	RenderingDevice *rd = rs != nullptr ? rs->get_rendering_device() : nullptr;
	if (rd == nullptr) {
		it.any_failed = true;
		it.error = "RenderingDevice unavailable";
		return false;
	}
	Ref<RDTextureFormat> texture_format;
	texture_format.instantiate();
	texture_format->set_format(RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
	texture_format->set_width(512);
	texture_format->set_height(512);
	texture_format->set_mipmaps(1);
	const uint32_t usage_bits = it.upload_enabled
			? (static_cast<uint32_t>(RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT) |
					static_cast<uint32_t>(RenderingDevice::TEXTURE_USAGE_CAN_UPDATE_BIT))
			: static_cast<uint32_t>(RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT);
	texture_format->set_usage_bits(usage_bits);
	Ref<RDTextureView> texture_view;
	texture_view.instantiate();
	for (int i = 0; i < it.frames; i++) {
		RID tex = rd->texture_create(texture_format, texture_view, TypedArray<PackedByteArray>());
		if (!tex.is_valid()) {
			for (int t = 0; t < it.textures.size(); t++) {
				rd->free_rid(it.textures[t]);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
				if (it.upload_enabled) {
					_debug_codec_benchmark_upload_freed_for_testing++;
				}
#endif
			}
			it.textures.clear();
			it.any_failed = true;
			it.error = "GPU texture creation failed";
			return false;
		}
		it.textures.push_back(tex);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
		if (it.upload_enabled) {
			_debug_codec_benchmark_upload_created_for_testing++;
		}
#endif
	}
	it.textures_created = true;
	return true;
}

void DSContext::_codec_benchmark_release_iteration_resources_locked(bool p_abandon) {
	CodecBenchmarkIterationState &it = codec_benchmark_job.iteration;
	if (p_abandon) {
		if (it.textures_created || !it.textures.is_empty()) {
			UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) +
					"Codec benchmark probe textures abandoned after drain timeout; leaking probe RIDs rather than freeing under an active fence.");
		}
		it.textures.clear();
		it.textures_created = false;
		return;
	}
	if (!it.textures_created && it.textures.is_empty()) {
		it.textures_created = false;
		return;
	}
	RenderingServer *rs = safe_get_rendering_server();
	RenderingDevice *rd = rs != nullptr ? rs->get_rendering_device() : nullptr;
	if (rd != nullptr) {
		for (int i = 0; i < it.textures.size(); i++) {
			if (it.textures[i].is_valid()) {
				rd->free_rid(it.textures[i]);
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
				if (it.upload_enabled) {
					_debug_codec_benchmark_upload_freed_for_testing++;
				}
#endif
			}
		}
	}
	it.textures.clear();
	it.textures_created = false;
}

void DSContext::_codec_benchmark_submit_step_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	CodecBenchmarkIterationState &it = job.iteration;
	if (it.stage != CodecBenchmarkIterationState::Stage::SUBMIT) {
		return;
	}
	if (it.any_failed) {
		it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
		return;
	}
	const int64_t now = codec_benchmark_now_msec();
	const CodecBenchmarkFixture &fx = job.fixtures[it.format];
	auto chunk_value = [&it](const std::vector<int64_t> &p_values, size_t p_index, int64_t p_fallback) -> int64_t {
		return codec_benchmark_chunk_value(p_values, p_index, p_fallback, it.chunked);
	};
	auto build_request = [&](int p_frame, size_t p_chunk) -> Ref<DSRequest> {
		Ref<DSRequest> req;
		req.instantiate();
		req->set_file_path(fx.path);
		if (it.route == "gpu" && !it.chunked) {
			req->set_size(fx.file_size);
			req->set_uncompressed_size(fx.mip_uncompressed);
			req->set_destination_type(DSRequest::DESTINATION_GPU_TEXTURE);
			req->set_destination_resource(it.textures[p_frame]);
			req->set_first_subresource(0);
			req->set_subresource_count(1);
		} else if (it.route == "gpu") {
			req->set_offset(static_cast<uint64_t>(fx.chunk_offsets[p_chunk]));
			req->set_size(fx.chunk_sizes[p_chunk]);
			req->set_uncompressed_size(fx.chunk_uncompressed[p_chunk]);
			req->set_destination_type(DSRequest::DESTINATION_GPU_TEXTURE);
			req->set_destination_resource(it.textures[p_frame]);
			req->set_first_subresource(0);
			req->set_subresource_count(1);
			const int64_t top = static_cast<int64_t>(p_chunk) * it.rows_per_chunk;
			const int64_t bottom = std::min<int64_t>(512, top + it.rows_per_chunk);
			req->set_texture_region(static_cast<uint32_t>(top), static_cast<uint32_t>(bottom));
		} else {
			req->set_offset(static_cast<uint64_t>(chunk_value(fx.chunk_offsets, p_chunk, fx.mip_offset)));
			req->set_size(chunk_value(fx.chunk_sizes, p_chunk, fx.mip_size));
			req->set_uncompressed_size(chunk_value(fx.chunk_uncompressed, p_chunk, fx.mip_uncompressed));
			req->set_destination_type(DSRequest::DESTINATION_MEMORY);
			req->set_destination_buffer(PackedByteArray());
		}
		req->set_compression_format(static_cast<DSRequest::CompressionFormat>(it.format));
		req->set_priority(DSRequest::PRIORITY_NORMAL);
		if (it.format == static_cast<int>(DSRequest::COMPRESSION_ZSTD) && fx.zstd_validated &&
				!(it.route == "gpu" && !it.chunked)) {
			req->set_zstd_stream_prevalidated(fx.path,
					static_cast<uint64_t>(chunk_value(fx.chunk_offsets, p_chunk, fx.mip_offset)),
					static_cast<uint32_t>(chunk_value(fx.chunk_sizes, p_chunk, fx.mip_size)),
					static_cast<uint32_t>(chunk_value(fx.chunk_uncompressed, p_chunk, fx.mip_uncompressed)));
		}
		return req;
	};

	if (it.route == "software_fallback") {
		if (it.sub_staged) {
			return;
		}
		if (job.fallback_probe == nullptr) {
			FallbackBackend *probe = memnew(FallbackBackend);
			if (!probe->initialize()) {
				memdelete(probe);
				it.any_failed = true;
				it.error = "FallbackBackend initialize failed";
				it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
				return;
			}
			job.fallback_probe = probe;
		}
		it.sub_requests.clear();
		it.sub_indices.clear();
		bool enqueue_ok = true;
		for (int frame = 0; frame < it.frames && enqueue_ok; frame++) {
			for (size_t chunk = 0; chunk < it.chunk_count; chunk++) {
				Ref<DSRequest> req = build_request(frame, chunk);
				if (!job.fallback_probe->enqueue_request(req)) {
					it.any_failed = true;
					it.error = req->get_error_message();
					if (it.error.is_empty()) {
						it.error = "FallbackBackend enqueue failed";
					}
					enqueue_ok = false;
					break;
				}
				it.sub_requests.push_back(req);
				it.sub_indices.emplace_back(frame, chunk);
			}
		}
		if (!enqueue_ok) {
			FallbackBackend *probe = static_cast<FallbackBackend *>(job.fallback_probe);
			probe->shutdown();
			memdelete(probe);
			job.fallback_probe = nullptr;
			it.sub_requests.clear();
			it.sub_indices.clear();
			it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
			return;
		}
		it.fallback_started = true;
		it.fallback_submitted = true;
		it.sub_submit_usec = codec_benchmark_now_usec();
		job.fallback_probe->submit_async();
		it.sub_submit_msec = now;
		it.sub_deadline_msec = now + CODEC_BENCHMARK_BATCH_TIMEOUT_MS;
		it.stage = CodecBenchmarkIterationState::Stage::WAIT;
		return;
	}

	if (it.sub_staged) {
		it.sub_submit_usec = codec_benchmark_now_usec();
		const Error err = flush_batch_async();
		if (err == ERR_BUSY) {
			return;
		}
		if (err != OK) {
			it.sub_staged = false;
			it.any_failed = true;
			if (it.error.is_empty()) {
				it.error = "Codec benchmark async submit failed (error " + String::num_int64(static_cast<int64_t>(err)) + ")";
			}
			it.sub_requests.clear();
			it.sub_indices.clear();
			it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
			return;
		}
		it.sub_staged = false;
		it.sub_inflight = true;
		it.sub_submit_msec = now;
		it.sub_deadline_msec = now + CODEC_BENCHMARK_BATCH_TIMEOUT_MS;
		it.stage = CodecBenchmarkIterationState::Stage::WAIT;
		return;
	}
	if (it.next_frame >= it.frames) {
		it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
		return;
	}
	const size_t max_requests_per_batch =
			std::max<size_t>(1, dsgd_budget::per_slot_request_ceiling(get_queue_capacity()));
	while (it.next_frame < it.frames && it.sub_requests.size() < max_requests_per_batch) {
		const int frame = it.next_frame;
		const size_t chunk = it.next_chunk;
		Ref<DSRequest> req = build_request(frame, chunk);
		if (!enqueue_request(req)) {
			it.any_failed = true;
			it.error = req->get_error_message();
			if (it.error.is_empty()) {
				it.error = "enqueue_request failed";
			}
			break;
		}
		it.sub_requests.push_back(req);
		it.sub_indices.emplace_back(frame, chunk);
		it.next_chunk++;
		if (it.next_chunk >= it.chunk_count) {
			it.next_chunk = 0;
			it.next_frame++;
		}
	}
	if (it.sub_requests.is_empty()) {
		if (it.any_failed || it.next_frame >= it.frames) {
			it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
		}
		return;
	}
	it.sub_submit_usec = codec_benchmark_now_usec();
	const Error err = flush_batch_async();
	if (err == ERR_BUSY) {
		it.sub_staged = true;
		return;
	}
	if (err != OK) {
		it.any_failed = true;
		if (it.error.is_empty()) {
			it.error = "Codec benchmark async submit failed (error " + String::num_int64(static_cast<int64_t>(err)) + ")";
		}
		it.sub_requests.clear();
		it.sub_indices.clear();
		it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
		return;
	}
	it.sub_staged = false;
	it.sub_inflight = true;
	it.sub_submit_msec = now;
	it.sub_deadline_msec = now + CODEC_BENCHMARK_BATCH_TIMEOUT_MS;
	it.stage = CodecBenchmarkIterationState::Stage::WAIT;
}

void DSContext::_codec_benchmark_wait_step_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	CodecBenchmarkIterationState &it = job.iteration;
	if (it.stage != CodecBenchmarkIterationState::Stage::WAIT) {
		return;
	}
	const int64_t now = codec_benchmark_now_msec();
	const CodecBenchmarkFixture &fx = job.fixtures[it.format];
	auto abandon_inflight = [&]() {
		job.cleanup_skipped = true;
		if (job.fallback_probe != nullptr) {
			abandoned_benchmark_probes.push_back(job.fallback_probe);
			job.fallback_probe = nullptr;
		}
		_codec_benchmark_release_iteration_resources_locked(true);
		it.sub_requests.clear();
		it.sub_indices.clear();
		it.sub_inflight = false;
		it.sub_staged = false;
		it.fallback_submitted = false;
		it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
	};
	auto check_and_copy_buffers = [&]() {
		for (int i = 0; i < it.sub_requests.size(); i++) {
			if (!it.sub_requests[i].is_valid()) {
				continue;
			}
			if (it.sub_requests[i]->get_status() != DSRequest::STATUS_COMPLETED) {
				it.any_failed = true;
				if (it.error.is_empty()) {
					it.error = it.sub_requests[i]->get_error_message();
					if (it.error.is_empty()) {
						it.error = "request finished with status " +
								String::num_int64(static_cast<int64_t>(it.sub_requests[i]->get_status()));
					}
				}
				break;
			}
		}
		if (it.any_failed || !it.upload_enabled) {
			return;
		}
		for (int i = 0; i < it.sub_requests.size(); i++) {
			const int frame = it.sub_indices[i].first;
			const size_t chunk = it.sub_indices[i].second;
			const PackedByteArray buffer = it.sub_requests[i]->get_destination_buffer();
			const int64_t expected = codec_benchmark_chunk_value(fx.chunk_uncompressed, chunk,
					fx.mip_uncompressed, it.chunked);
			if (buffer.size() != expected) {
				it.any_failed = true;
				if (it.error.is_empty()) {
					it.error = "benchmark destination buffer size mismatch";
				}
				return;
			}
			if (frame >= 0 && frame < it.frames && chunk < it.chunk_count) {
				it.completed_buffers[static_cast<size_t>(frame) * it.chunk_count + chunk] = buffer;
			}
		}
	};

	if (it.route == "software_fallback") {
		FallbackBackend *probe = job.fallback_probe != nullptr
				? static_cast<FallbackBackend *>(job.fallback_probe)
				: nullptr;
		if (probe == nullptr || !it.fallback_submitted) {
			it.any_failed = true;
			if (it.error.is_empty()) {
				it.error = "FallbackBackend probe missing";
			}
			it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
			return;
		}
		probe->collect_completed_results();
		if (!probe->is_batch_complete()) {
			if (!it.draining) {
				if (now >= it.sub_deadline_msec) {
					it.draining = true;
					it.any_failed = true;
					if (it.error.is_empty()) {
						it.error = "Codec benchmark timed out waiting for completion.";
					}
					it.abandon_deadline_msec = now + CODEC_BENCHMARK_DRAIN_ABANDON_MS;
				}
				return;
			}
			if (now >= it.abandon_deadline_msec) {
				abandon_inflight();
			}
			return;
		}
		it.io_ms += codec_benchmark_terminal_elapsed_ms(it.sub_requests, it.sub_submit_usec,
				it.sub_submit_msec, now);
		check_and_copy_buffers();
		it.sub_requests.clear();
		it.sub_indices.clear();
		it.fallback_submitted = false;
		it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
		return;
	}

	if (has_pending_results()) {
		collect_completed_results();
	}
	if (!is_batch_complete()) {
		if (!it.draining) {
			if (now >= it.sub_deadline_msec) {
				it.draining = true;
				it.any_failed = true;
				if (it.error.is_empty()) {
					it.error = "Codec benchmark timed out waiting for batch completion.";
				}
				it.abandon_deadline_msec = now + CODEC_BENCHMARK_DRAIN_ABANDON_MS;
			}
			return;
		}
		if (now >= it.abandon_deadline_msec) {
			abandon_inflight();
		}
		return;
	}
	it.io_ms += codec_benchmark_terminal_elapsed_ms(it.sub_requests, it.sub_submit_usec,
			it.sub_submit_msec, now);
	check_and_copy_buffers();
	it.sub_requests.clear();
	it.sub_indices.clear();
	it.sub_inflight = false;
	it.sub_staged = false;
	it.draining = false;
	if (it.any_failed) {
		it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
		return;
	}
	if (it.next_frame >= it.frames) {
		it.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
		return;
	}
	it.stage = CodecBenchmarkIterationState::Stage::SUBMIT;
}

void DSContext::_codec_benchmark_finalize_step_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	CodecBenchmarkIterationState &it = job.iteration;
	if (it.stage != CodecBenchmarkIterationState::Stage::FINALIZE) {
		return;
	}
	const CodecBenchmarkFixture &fx = job.fixtures[it.format];
	if (it.upload_enabled && !it.any_failed) {
		RenderingServer *rs = safe_get_rendering_server();
		RenderingDevice *rd = rs != nullptr ? rs->get_rendering_device() : nullptr;
		if (rd == nullptr || !it.textures_created) {
			it.any_failed = true;
			if (it.error.is_empty()) {
				it.error = "RenderingDevice unavailable";
			}
		} else {
			const int64_t frame_bytes = static_cast<int64_t>(512) * 512 * 4;
			PackedByteArray scratch;
			if (it.chunked) {
				scratch.resize(frame_bytes);
			}
			bool all_uploaded = true;
			const auto upload_start = std::chrono::steady_clock::now();
			for (int frame = 0; frame < it.frames && all_uploaded; frame++) {
				const PackedByteArray *upload_bytes = nullptr;
				if (it.chunked) {
					uint8_t *dst = scratch.ptrw();
					int64_t offset = 0;
					for (size_t chunk = 0; chunk < it.chunk_count; chunk++) {
						const PackedByteArray &part = it.completed_buffers[
								static_cast<size_t>(frame) * it.chunk_count + chunk];
						const int64_t part_size = codec_benchmark_chunk_value(
								fx.chunk_uncompressed, chunk, fx.mip_uncompressed, it.chunked);
						if (part.size() != part_size || offset > frame_bytes ||
								part_size > frame_bytes - offset) {
							it.any_failed = true;
							if (it.error.is_empty()) {
								it.error = "benchmark chunk buffer size mismatch during upload";
							}
							all_uploaded = false;
							break;
						}
						std::memcpy(dst + offset, part.ptr(), static_cast<size_t>(part_size));
						offset += part_size;
					}
					if (!all_uploaded) {
						break;
					}
					if (offset != frame_bytes) {
						it.any_failed = true;
						if (it.error.is_empty()) {
							it.error = "benchmark chunk stitching did not produce a full frame";
						}
						all_uploaded = false;
						break;
					}
					upload_bytes = &scratch;
				} else {
					const PackedByteArray &frame_buffer =
							it.completed_buffers[static_cast<size_t>(frame)];
					if (frame_buffer.size() != frame_bytes) {
						it.any_failed = true;
						if (it.error.is_empty()) {
							it.error = "benchmark frame buffer size mismatch during upload";
						}
						all_uploaded = false;
						break;
					}
					upload_bytes = &frame_buffer;
				}
				const Error upload_err = rd->texture_update(it.textures[frame], 0, *upload_bytes);
				if (upload_err != OK) {
					it.any_failed = true;
					if (it.error.is_empty()) {
						it.error = "texture_update failed (error " +
								String::num_int64(static_cast<int64_t>(upload_err)) + ")";
					}
					all_uploaded = false;
					break;
				}
			}
			it.upload_ms = std::chrono::duration<double, std::milli>(
					std::chrono::steady_clock::now() - upload_start).count();
		}
	}
	if (job.fallback_probe != nullptr) {
		FallbackBackend *probe = static_cast<FallbackBackend *>(job.fallback_probe);
		if (probe->is_batch_complete()) {
			probe->shutdown();
			memdelete(probe);
			job.fallback_probe = nullptr;
		} else {
			abandoned_benchmark_probes.push_back(job.fallback_probe);
			job.fallback_probe = nullptr;
			job.cleanup_skipped = true;
			UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) +
					"Codec benchmark FallbackBackend probe did not drain; parked for process lifetime.");
		}
	}
	_codec_benchmark_release_iteration_resources_locked(false);
	_codec_benchmark_record_iteration_locked();
	_codec_benchmark_clear_iteration_locked();
}

void DSContext::_codec_benchmark_record_iteration_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	const CodecBenchmarkIterationState &it = job.iteration;
	if (job.leg_index < 0 || job.leg_index >= job.legs.size()) {
		return;
	}
	Dictionary leg = job.legs[job.leg_index];
	if (it.any_failed) {
		leg["status"] = "failed";
		leg["error"] = it.error.is_empty()
				? String(it.warmup ? "GPU warmup pass failed" : "leg did not complete")
				: it.error;
		job.legs[job.leg_index] = leg;
		job.leg_index++;
		job.warmup_done = false;
		return;
	}
	if (it.warmup) {
		job.warmup_done = true;
		return;
	}
	Array times = leg.get("times_ms", Array());
	times.push_back(it.io_ms + it.upload_ms);
	leg["times_ms"] = times;
	Array io_times = leg.get("io_times_ms", Array());
	io_times.push_back(it.io_ms);
	leg["io_times_ms"] = io_times;
	Array upload_times = leg.get("upload_times_ms", Array());
	upload_times.push_back(it.upload_ms);
	leg["upload_times_ms"] = upload_times;
	const int64_t iterations_done = static_cast<int64_t>(leg.get("iterations_done", int64_t(0)));
	leg["iterations_done"] = iterations_done + 1;
	leg["status"] = iterations_done + 1 >= job.iterations ? "done" : "running";
	job.legs[job.leg_index] = leg;
	if (iterations_done + 1 >= job.iterations) {
		job.leg_index++;
		job.warmup_done = false;
	}
}

void DSContext::_codec_benchmark_clear_iteration_locked() {
	codec_benchmark_job.iteration = CodecBenchmarkIterationState();
}

bool DSContext::_codec_benchmark_iteration_has_inflight_locked() const {
	const CodecBenchmarkJob &job = codec_benchmark_job;
	if (job.phase == CodecBenchmarkJob::Phase::SETTLE) {
		return job.settle_probe_staged || job.settle_probe_inflight;
	}
	if (job.phase != CodecBenchmarkJob::Phase::ITERATION) {
		return false;
	}
	const CodecBenchmarkIterationState &it = job.iteration;
	if (it.sub_staged) {
		return true;
	}
	if (it.route == "software_fallback" && it.fallback_submitted && job.fallback_probe != nullptr) {
		return !static_cast<const FallbackBackend *>(job.fallback_probe)->is_batch_complete();
	}
	return it.sub_inflight && !is_batch_complete();
}

bool DSContext::_codec_benchmark_cancel_step_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	const int64_t now = codec_benchmark_now_msec();
	bool in_flight = false;

	if (job.phase == CodecBenchmarkJob::Phase::SETTLE) {
		if (job.settle_probe_staged) {
			const Error err = flush_batch_async();
			if (err == OK) {
				job.settle_probe_staged = false;
				job.settle_probe_inflight = true;
				job.settle_probe_submit_msec = now;
			} else if (err == ERR_BUSY) {
				in_flight = true;
			} else {
				job.cleanup_skipped = true;
				job.settle_probe_staged = false;
				job.settle_requests.clear();
			}
		}
		if (job.settle_probe_inflight) {
			if (has_pending_results()) {
				collect_completed_results();
			}
			if (!is_batch_complete()) {
				in_flight = true;
			}
		}
	} else if (job.phase == CodecBenchmarkJob::Phase::ITERATION) {
		CodecBenchmarkIterationState &it = job.iteration;
		if (it.route == "software_fallback") {
			if (it.fallback_submitted && job.fallback_probe != nullptr) {
				FallbackBackend *probe = static_cast<FallbackBackend *>(job.fallback_probe);
				probe->collect_completed_results();
				if (!probe->is_batch_complete()) {
					in_flight = true;
				}
			}
		} else {
			if (it.sub_staged) {
				const Error err = flush_batch_async();
				if (err == OK) {
					it.sub_staged = false;
					it.sub_inflight = true;
					it.sub_submit_msec = now;
					it.sub_deadline_msec = now + CODEC_BENCHMARK_BATCH_TIMEOUT_MS;
				} else if (err == ERR_BUSY) {
					in_flight = true;
				} else {
					job.cleanup_skipped = true;
					it.sub_staged = false;
					it.sub_requests.clear();
					it.sub_indices.clear();
				}
			}
			if (it.sub_staged) {
				in_flight = true;
			} else if (it.sub_inflight) {
				if (has_pending_results()) {
					collect_completed_results();
				}
				if (!is_batch_complete()) {
					in_flight = true;
				}
			}
		}
	}

	if (in_flight) {
		if (now >= job.cancel_deadline_msec) {
			job.cleanup_skipped = true;
			if (job.fallback_probe != nullptr) {
				abandoned_benchmark_probes.push_back(job.fallback_probe);
				job.fallback_probe = nullptr;
			}
			_codec_benchmark_release_iteration_resources_locked(true);
			job.settle_requests.clear();
			job.iteration.sub_requests.clear();
			job.iteration.sub_indices.clear();
			job.iteration.sub_inflight = false;
			job.iteration.sub_staged = false;
			job.iteration.fallback_submitted = false;
			_codec_benchmark_finish_locked(true);
			return true;
		}
		return false;
	}

	if (job.fallback_probe != nullptr) {
		FallbackBackend *probe = static_cast<FallbackBackend *>(job.fallback_probe);
		if (probe->is_batch_complete()) {
			probe->shutdown();
			memdelete(probe);
		} else {
			abandoned_benchmark_probes.push_back(job.fallback_probe);
			job.cleanup_skipped = true;
		}
		job.fallback_probe = nullptr;
	}
	_codec_benchmark_release_iteration_resources_locked(false);
	job.settle_probe_inflight = false;
	job.settle_probe_staged = false;
	job.settle_requests.clear();
	job.iteration.sub_requests.clear();
	job.iteration.sub_indices.clear();
	_codec_benchmark_clear_iteration_locked();
	_codec_benchmark_finish_locked(true);
	return true;
}

void DSContext::_codec_benchmark_abort_for_shutdown_locked() {
	CodecBenchmarkJob &job = codec_benchmark_job;
	if (!job.active) {
		return;
	}
	const bool in_flight = _codec_benchmark_iteration_has_inflight_locked();
	job.cancel_requested = true;
	if (in_flight) {
		job.cleanup_skipped = true;
	}
	if (job.fallback_probe != nullptr) {
		FallbackBackend *probe = static_cast<FallbackBackend *>(job.fallback_probe);
		if (in_flight || !probe->is_batch_complete()) {
			abandoned_benchmark_probes.push_back(job.fallback_probe);
		} else {
			probe->shutdown();
			memdelete(probe);
		}
		job.fallback_probe = nullptr;
	}
	_codec_benchmark_release_iteration_resources_locked(in_flight);
	job.settle_requests.clear();
	job.iteration.sub_requests.clear();
	job.iteration.sub_indices.clear();
	job.iteration.sub_inflight = false;
	job.iteration.sub_staged = false;
	job.iteration.fallback_submitted = false;
	_codec_benchmark_finish_locked(true);
}

Dictionary DSContext::_codec_benchmark_snapshot_locked(const String &p_status) const {
	const CodecBenchmarkJob &job = codec_benchmark_job;
	auto array_median = [](const Array &p_values) -> double {
		if (p_values.is_empty()) {
			return 0.0;
		}
		std::vector<double> values;
		values.reserve(static_cast<size_t>(p_values.size()));
		for (int i = 0; i < p_values.size(); i++) {
			values.push_back(static_cast<double>(p_values[i]));
		}
		std::sort(values.begin(), values.end());
		return values[values.size() / 2];
	};
	Dictionary out;
	out["job_id"] = job.id;
	out["status"] = p_status;
	out["fingerprint"] = job.fingerprint;
	out["warnings"] = job.warnings;
	out["payload_frames"] = static_cast<int64_t>(job.payload_frames);
	out["iterations"] = static_cast<int64_t>(job.iterations);
	out["temp_dir"] = job.temp_dir;

	Array legs_out;
	int64_t total_units = 0;
	int64_t done_units = 0;
	for (int li = 0; li < job.legs.size(); li++) {
		Dictionary leg = job.legs[li];
		const int format = static_cast<int>(static_cast<int64_t>(leg.get("format", int64_t(0))));
		const String status = String(leg.get("status", "pending"));
		const String route = String(leg.get("route", ""));
		Array times = leg.get("times_ms", Array());
		std::vector<double> sorted;
		for (int i = 0; i < times.size(); i++) {
			sorted.push_back(static_cast<double>(times[i]));
		}
		std::sort(sorted.begin(), sorted.end());
		double median_ms = 0.0;
		double min_ms = 0.0;
		double max_ms = 0.0;
		if (!sorted.empty()) {
			median_ms = sorted[sorted.size() / 2];
			min_ms = sorted.front();
			max_ms = sorted.back();
		}
		const bool upload_timed_for_leg = (route == "cpu" || route == "software_fallback") && job.include_vram_upload;
		const double io_median_ms = upload_timed_for_leg
				? array_median(static_cast<Array>(leg.get("io_times_ms", Array())))
				: median_ms;
		const double upload_ms = upload_timed_for_leg
				? array_median(static_cast<Array>(leg.get("upload_times_ms", Array())))
				: 0.0;
		const CodecBenchmarkFixture &fx = job.fixtures[format];
		const int64_t payload_bytes = static_cast<int64_t>(job.payload_frames) * fx.mip_uncompressed;
		const int64_t compressed_bytes = static_cast<int64_t>(job.payload_frames) * fx.mip_size;
		double throughput = 0.0;
		if (median_ms > 0.0 && payload_bytes > 0) {
			throughput = (static_cast<double>(payload_bytes) / 1048576.0) / (median_ms / 1000.0);
		}
		Dictionary entry;
		entry["codec"] = leg.get("codec", String());
		entry["route"] = route;
		entry["tier"] = route == "software_fallback" ? int64_t(1) : static_cast<int64_t>(get_compression_support_tier(format));
		entry["status"] = status;
		entry["error"] = leg.get("error", String());
		entry["iterations_done"] = leg.get("iterations_done", int64_t(0));
		entry["times_ms"] = leg.get("times_ms", Array());
		entry["median_ms"] = median_ms;
		entry["min_ms"] = min_ms;
		entry["max_ms"] = max_ms;
		entry["io_median_ms"] = io_median_ms;
		entry["upload_ms"] = upload_ms;
		entry["payload_bytes"] = payload_bytes;
		entry["compressed_bytes"] = compressed_bytes;
		entry["throughput_mibps"] = throughput;
		legs_out.push_back(entry);
		total_units += job.iterations;
		if (status == "done" || status == "skipped" || status == "failed") {
			done_units += job.iterations;
		} else {
			done_units += static_cast<int64_t>(leg.get("iterations_done", int64_t(0)));
		}
	}
	out["legs"] = legs_out;
	out["progress"] = total_units > 0 ? static_cast<double>(done_units) / static_cast<double>(total_units) : 1.0;

	String current_leg;
	if (p_status == "running" && job.leg_index >= 0 && job.leg_index < job.legs.size()) {
		Dictionary leg = job.legs[job.leg_index];
		current_leg = String(leg.get("codec", String())) + "/" + String(leg.get("route", String())) + " iteration " +
				String::num_int64(static_cast<int64_t>(leg.get("iterations_done", int64_t(0))) + 1) + "/" + String::num_int64(job.iterations);
	}
	out["current_leg"] = current_leg;

	Dictionary recommendations;
	if (p_status == "done") {
		static const char *codec_names[3] = { "none", "gdeflate", "zstd" };
		for (int codec = 0; codec < 3; codec++) {
			double gpu_ms = 0.0;
			double cpu_ms = 0.0;
			for (int li = 0; li < legs_out.size(); li++) {
				Dictionary entry = legs_out[li];
				if (String(entry.get("codec", String())) != codec_names[codec]) {
					continue;
				}
				if (String(entry.get("status", String())) != "done") {
					continue;
				}
				if (String(entry.get("route", String())) == "gpu") {
					gpu_ms = static_cast<double>(entry.get("median_ms", 0.0));
				} else if (String(entry.get("route", String())) == "cpu") {
					cpu_ms = static_cast<double>(entry.get("median_ms", 0.0));
				}
			}
			const double margin_pct = 15.0;
			Dictionary rec;
			if (gpu_ms > 0.0 && cpu_ms > 0.0) {
				const bool gpu_wins = gpu_ms < cpu_ms;
				const double ratio = gpu_wins ? cpu_ms / gpu_ms : gpu_ms / cpu_ms;
				rec["route"] = gpu_wins ? "gpu" : "cpu";
				rec["speedup_ratio"] = ratio;
				rec["margin_met"] = ratio >= 1.0 + margin_pct / 100.0;
			} else {
				rec["route"] = "unavailable";
				rec["speedup_ratio"] = 0.0;
				rec["margin_met"] = false;
			}
			rec["margin_pct"] = margin_pct;
			rec["cpu_tradeoff_note"] = job.include_vram_upload
					? String("DS CPU median includes CPU-side chunk stitching and RenderingDevice::texture_update() submission; it is not a GPU DMA completion fence.")
					: String("DS CPU median omits RAM-to-VRAM upload; RenderingDevice::texture_update() submission was not timed.");
			recommendations[codec_names[codec]] = rec;
		}
	}
	out["recommendations"] = recommendations;
	return out;
}

void DSContext::_codec_benchmark_finish_locked(bool p_cancelled) {
	CodecBenchmarkJob &job = codec_benchmark_job;
	job.cancelled = p_cancelled;
	job.finished = true;
	job.active = false;
	job.cancel_requested = false;
	job.phase = CodecBenchmarkJob::Phase::FINISHED;
	if (job.fallback_probe != nullptr) {
		abandoned_benchmark_probes.push_back(job.fallback_probe);
		job.fallback_probe = nullptr;
		job.cleanup_skipped = true;
	}
	job.settle_requests.clear();
	job.settle_probe_inflight = false;
	job.settle_probe_staged = false;
	job.iteration.sub_requests.clear();
	job.iteration.sub_indices.clear();
	_codec_benchmark_cleanup_temp_locked();
}

int64_t DSContext::start_codec_benchmark(const Dictionary &p_options) {
	std::lock_guard<std::mutex> lock(codec_benchmark_mutex);
	CodecBenchmarkJob &job = codec_benchmark_job;
	if (job.active) {
		return 0;
	}
	if (!is_initialized()) {
		initialize_ds();
	}
	if (!is_initialized()) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Codec benchmark unavailable: DSContext is not initialized.");
		return 0;
	}
	collect_completed_results();
	if (!_codec_benchmark_context_idle_locked()) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) +
				"Codec benchmark refused while other requests, streaming/prewarm work, or a pending batch is in flight.");
		return 0;
	}

	if (!p_options.has("target_dir")) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) +
				"Codec benchmark requires an explicit target_dir option (for example res://.godot/dsgd or a folder on the benchmark volume).");
		return 0;
	}
	String target_dir = codec_benchmark_normalize_target_dir(String(p_options["target_dir"]));
	if (target_dir.is_empty()) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Codec benchmark target_dir must not be empty.");
		return 0;
	}
	bool editor_host = false;
	Engine *engine = Engine::get_singleton();
	if (engine != nullptr) {
		editor_host = engine->is_editor_hint();
	}
#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	if (_debug_codec_benchmark_editor_host_override_for_testing >= 0) {
		editor_host = _debug_codec_benchmark_editor_host_override_for_testing != 0;
	}
#endif
	if (!editor_host && target_dir.begins_with("res://")) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) +
				"Codec benchmark target_dir cannot use res:// outside the editor; use user:// or an absolute path: " + target_dir);
		return 0;
	}
	int64_t payload_mb = 16;
	if (p_options.has("payload_mb")) {
		payload_mb = static_cast<int64_t>(p_options["payload_mb"]);
	}
	payload_mb = std::clamp<int64_t>(payload_mb, 1, 64);
	int64_t iterations = 3;
	if (p_options.has("iterations")) {
		iterations = static_cast<int64_t>(p_options["iterations"]);
	}
	iterations = std::clamp<int64_t>(iterations, 1, 5);
	bool include_fallback = false;
	if (p_options.has("include_fallback")) {
		include_fallback = static_cast<bool>(p_options["include_fallback"]);
	}
	bool clean_fixtures = false;
	if (p_options.has("clean_fixtures")) {
		clean_fixtures = static_cast<bool>(p_options["clean_fixtures"]);
	}
	bool include_vram_upload = true;
	if (p_options.has("include_vram_upload")) {
		include_vram_upload = static_cast<bool>(p_options["include_vram_upload"]);
	}
	Array codec_filter;
	if (p_options.has("codecs")) {
		codec_filter = p_options["codecs"];
	}

	const String sep = (target_dir.ends_with("/") || target_dir.ends_with("\\")) ? String() : String("/");
	job = CodecBenchmarkJob();
	job.id = next_codec_benchmark_job_id++;
	job.payload_frames = static_cast<int>(payload_mb);
	job.iterations = static_cast<int>(iterations);
	job.include_fallback = include_fallback;
	job.clean_fixtures = clean_fixtures;
	job.temp_dir = target_dir + sep + "bench_fixtures" + sep + "v2";

	ProjectSettings *ps = ProjectSettings::get_singleton();
	const String absolute_dir = ps != nullptr ? ps->globalize_path(job.temp_dir) : job.temp_dir;
	if (DirAccess::make_dir_recursive_absolute(absolute_dir) != OK) {
		UtilityFunctions::push_error(String(dsgd_log::EXTENSION_PREFIX) + "Codec benchmark could not create temp dir: " + job.temp_dir);
		job = CodecBenchmarkJob();
		return 0;
	}

	// Smooth 2D wave gradients plus fine 2x2 hashed detail: matches real
	// game texture compressibility (~2.0x) with GDeflate and Zstd close
	// together at importer default level 3 (GDeflate ~1.95x, Zstd ~2.01x).
	PackedByteArray payload;
	payload.resize(512 * 512 * 4);
	uint8_t *dst = payload.ptrw();
	for (int y = 0; y < 512; y++) {
		for (int x = 0; x < 512; x++) {
			const int wave_x = static_cast<int>(128.0 + 96.0 * std::sin(static_cast<double>(x) * 0.049) * std::cos(static_cast<double>(y) * 0.031));
			const int wave_y = static_cast<int>(128.0 + 96.0 * std::cos(static_cast<double>(x) * 0.027 + static_cast<double>(y) * 0.053));
			uint32_t detail = static_cast<uint32_t>(x >> 1) * 374761393u + static_cast<uint32_t>(y >> 1) * 668265263u;
			detail ^= detail >> 13;
			detail *= 1274126177u;
			detail ^= detail >> 16;
			const size_t offset = (static_cast<size_t>(y) * 512 + static_cast<size_t>(x)) * 4;
			dst[offset] = static_cast<uint8_t>((wave_x & 0xF8) + static_cast<int>(detail & 0x0Fu));
			dst[offset + 1] = static_cast<uint8_t>((wave_y & 0xF8) + static_cast<int>((detail >> 8) & 0x0Fu));
			dst[offset + 2] = static_cast<uint8_t>((((wave_x + wave_y) >> 1) & 0xF8) + static_cast<int>((detail >> 16) & 0x0Fu));
			dst[offset + 3] = 255;
		}
	}
	String fixture_error;
	bool any_created = false;
	_codec_benchmark_setup_fixtures(payload, fixture_error, any_created);
	job.fixtures_reused = !any_created;
	if (any_created && is_d3d12_backend()) {
		_codec_benchmark_begin_settle_locked();
	} else {
		job.fixture_settle_ms = 0.0;
		job.phase = CodecBenchmarkJob::Phase::ITERATION;
	}

	RenderingDevice *bench_rd = nullptr;
	{
		RenderingServer *rs = safe_get_rendering_server();
		bench_rd = rs != nullptr ? rs->get_rendering_device() : nullptr;
	}
	const bool is_d3d12 = is_d3d12_backend();
	const String active_name = get_active_backend_name();
	job.include_vram_upload = include_vram_upload && is_d3d12 && bench_rd != nullptr;

	job.warnings.push_back("warm_cache_probe");
	if (bench_rd == nullptr) {
		job.warnings.push_back("no_rendering_device");
	}

	const bool gdeflate_gpu_enabled = is_gpu_decompression_enabled_for(DSRequest::COMPRESSION_GDEFLATE);
	const bool zstd_gpu_enabled = is_gpu_decompression_enabled_for(DSRequest::COMPRESSION_ZSTD);
	const bool raw_gpu_enabled = is_gpu_decompression_enabled() || zstd_gpu_enabled;

	static const char *codec_names[3] = { "none", "gdeflate", "zstd" };
	for (int codec = 0; codec < 3; codec++) {
		if (!codec_filter.is_empty()) {
			bool wanted = false;
			for (int i = 0; i < codec_filter.size(); i++) {
				if (String(codec_filter[i]) == codec_names[codec]) {
					wanted = true;
					break;
				}
			}
			if (!wanted) {
				continue;
			}
		}
		const char *routes[3] = { "gpu", "cpu", "software_fallback" };
		const int route_count = include_fallback ? 3 : 2;
		for (int r = 0; r < route_count; r++) {
			CodecBenchmarkLegState leg;
			leg.codec = codec_names[codec];
			leg.route = routes[r];
			leg.format = codec;
			if (!job.fixtures[codec].available) {
				leg.status = "skipped";
				leg.error = job.fixtures[codec].note;
			} else if (String(routes[r]) == "gpu" && !is_d3d12) {
				leg.status = "skipped";
				leg.error = "GPU route requires the D3D12 backend";
			} else if (String(routes[r]) == "gpu" && bench_rd == nullptr) {
				leg.status = "skipped";
				leg.error = "RenderingDevice unavailable";
			} else if (String(routes[r]) == "gpu" && codec == static_cast<int>(DSRequest::COMPRESSION_GDEFLATE) && !gdeflate_gpu_enabled) {
				leg.status = "skipped";
				leg.error = "GDeflate GPU decompression is disabled or unavailable (requires tier >= 2 and enabled GPU path)";
			} else if (String(routes[r]) == "gpu" && codec == static_cast<int>(DSRequest::COMPRESSION_ZSTD) && !zstd_gpu_enabled) {
				leg.status = "skipped";
				leg.error = "Zstd GPU decompression is disabled or unavailable (requires tier >= 2 and use_gpu_zstd_decompression enabled)";
			} else if (String(routes[r]) == "gpu" && codec == static_cast<int>(DSRequest::COMPRESSION_NONE) && !raw_gpu_enabled) {
				leg.status = "skipped";
				leg.error = "GPU upload path is disabled (GPU decompression disabled or unavailable)";
			} else if (String(routes[r]) == "software_fallback" && active_name == "SoftwareFallback") {
				leg.status = "skipped";
				leg.error = "active backend is already SoftwareFallback (see the cpu leg)";
			} else if (String(routes[r]) == "software_fallback" && codec == static_cast<int>(DSRequest::COMPRESSION_NONE)) {
				leg.status = "skipped";
				leg.error = "Unmeasurable: buffered OS page-cache read (measures RAM memcpy, not disk)";
			}
			Dictionary leg_dict;
			leg_dict["codec"] = leg.codec;
			leg_dict["route"] = leg.route;
			leg_dict["format"] = static_cast<int64_t>(leg.format);
			leg_dict["iterations_done"] = int64_t(0);
			leg_dict["times_ms"] = leg.times_ms;
			leg_dict["io_times_ms"] = Array();
			leg_dict["upload_times_ms"] = Array();
			leg_dict["status"] = leg.status;
			leg_dict["error"] = leg.error;
			job.legs.push_back(leg_dict);
		}
	}
	job.leg_index = 0;

	Dictionary capability = get_capability_report();
	Dictionary fingerprint;
	fingerprint["active_backend"] = active_name;
	fingerprint["runtime_version"] = capability.get("runtime_version", "Unavailable");
	fingerprint["adapter_name"] = capability.get("adapter_name", "unknown");
	fingerprint["dedicated_vram_mb"] = capability.get("dedicated_vram_mb", int64_t(0));
	fingerprint["is_uma"] = capability.get("is_uma", false);
	fingerprint["gdeflate_tier"] = static_cast<int64_t>(get_compression_support_tier(DSRequest::COMPRESSION_GDEFLATE));
	fingerprint["zstd_tier"] = static_cast<int64_t>(get_compression_support_tier(DSRequest::COMPRESSION_ZSTD));
	OS *os = OS::get_singleton();
	fingerprint["cpu_name"] = os != nullptr ? os->get_processor_name() : String();
	fingerprint["cpu_count"] = os != nullptr ? static_cast<int64_t>(os->get_processor_count()) : int64_t(0);
	fingerprint["target_dir"] = target_dir;
	fingerprint["drive"] = get_drive_info(target_dir);
	fingerprint["payload_mb"] = payload_mb;
	fingerprint["iterations"] = iterations;
	fingerprint["fixtures_reused"] = job.fixtures_reused;
	fingerprint["fixture_settle_ms"] = job.fixture_settle_ms;
	fingerprint["include_vram_upload"] = job.include_vram_upload;
	job.fingerprint = fingerprint;
	job.active = true;
	job.finished = false;
	job.cancelled = false;
	return job.id;
}

Dictionary DSContext::poll_codec_benchmark(int64_t p_job_id) {
	std::lock_guard<std::mutex> lock(codec_benchmark_mutex);
	CodecBenchmarkJob &job = codec_benchmark_job;
	if (job.id != p_job_id || (!job.active && !job.finished)) {
		Dictionary unknown;
		unknown["job_id"] = p_job_id;
		unknown["status"] = "unknown";
		unknown["legs"] = Array();
		unknown["warnings"] = Array();
		unknown["recommendations"] = Dictionary();
		unknown["progress"] = 0.0;
		unknown["current_leg"] = String();
		return unknown;
	}
	if (job.finished) {
		return _codec_benchmark_snapshot_locked(job.cancelled ? "cancelled" : "done");
	}
	if (job.cancel_requested) {
		if (_codec_benchmark_cancel_step_locked()) {
			return _codec_benchmark_snapshot_locked("cancelled");
		}
		return _codec_benchmark_snapshot_locked("running");
	}
	if (job.phase == CodecBenchmarkJob::Phase::SETTLE) {
		_codec_benchmark_settle_step_locked();
		if (job.phase == CodecBenchmarkJob::Phase::SETTLE) {
			return _codec_benchmark_snapshot_locked("running");
		}
	}
	if (job.phase != CodecBenchmarkJob::Phase::ITERATION) {
		return _codec_benchmark_snapshot_locked("running");
	}

	while (job.leg_index >= 0 && job.leg_index < job.legs.size()) {
		Dictionary leg = job.legs[job.leg_index];
		const String status = String(leg.get("status", "pending"));
		bool advance = status == "skipped" || status == "failed";
		if (!advance) {
			const int64_t iterations_done = static_cast<int64_t>(leg.get("iterations_done", int64_t(0)));
			if (iterations_done >= job.iterations) {
				leg["status"] = "done";
				job.legs[job.leg_index] = leg;
				advance = true;
			}
		}
		if (!advance) {
			break;
		}
		job.leg_index++;
		job.warmup_done = false;
	}
	if (job.leg_index >= job.legs.size()) {
		_codec_benchmark_finish_locked(false);
		return _codec_benchmark_snapshot_locked("done");
	}

	CodecBenchmarkIterationState &iter = job.iteration;
	if (iter.stage == CodecBenchmarkIterationState::Stage::NONE) {
		const Dictionary leg = job.legs[job.leg_index];
		const int64_t iterations_done = static_cast<int64_t>(leg.get("iterations_done", int64_t(0)));
		const String route = String(leg.get("route", "cpu"));
		const int format = static_cast<int>(static_cast<int64_t>(leg.get("format", int64_t(0))));
		if (iterations_done == 0 && route == "gpu" && !job.warmup_done) {
			const int warmup_frames = std::max(1, std::min(4, job.payload_frames));
			_codec_benchmark_begin_iteration_locked(route, format, true, warmup_frames);
		} else {
			_codec_benchmark_begin_iteration_locked(route, format, false, job.payload_frames);
		}
		return _codec_benchmark_snapshot_locked("running");
	}

	switch (iter.stage) {
		case CodecBenchmarkIterationState::Stage::BEGIN: {
			_codec_benchmark_create_iteration_textures_locked();
			if (iter.any_failed) {
				iter.stage = CodecBenchmarkIterationState::Stage::FINALIZE;
			} else {
				iter.stage = CodecBenchmarkIterationState::Stage::SUBMIT;
			}
			return _codec_benchmark_snapshot_locked("running");
		}
		case CodecBenchmarkIterationState::Stage::SUBMIT:
			_codec_benchmark_submit_step_locked();
			return _codec_benchmark_snapshot_locked("running");
		case CodecBenchmarkIterationState::Stage::WAIT:
			_codec_benchmark_wait_step_locked();
			return _codec_benchmark_snapshot_locked("running");
		case CodecBenchmarkIterationState::Stage::FINALIZE:
			_codec_benchmark_finalize_step_locked();
			if (job.leg_index >= job.legs.size()) {
				_codec_benchmark_finish_locked(false);
				return _codec_benchmark_snapshot_locked("done");
			}
			return _codec_benchmark_snapshot_locked("running");
		case CodecBenchmarkIterationState::Stage::NONE:
			break;
	}
	return _codec_benchmark_snapshot_locked("running");
}

void DSContext::cancel_codec_benchmark(int64_t p_job_id) {
	std::lock_guard<std::mutex> lock(codec_benchmark_mutex);
	CodecBenchmarkJob &job = codec_benchmark_job;
	if (job.id != p_job_id || !job.active) {
		return;
	}
	job.cancel_requested = true;
	job.cancel_deadline_msec = codec_benchmark_now_msec() + CODEC_BENCHMARK_DRAIN_ABANDON_MS;
}

void DSContext::_bind_methods() {
	ClassDB::bind_method(D_METHOD("is_supported"), &DSContext::is_supported);
	ClassDB::bind_method(D_METHOD("is_d3d12_backend"), &DSContext::is_d3d12_backend);
	ClassDB::bind_method(D_METHOD("is_initialized"), &DSContext::is_initialized);
	ClassDB::bind_method(D_METHOD("get_init_status"), &DSContext::get_init_status);
	ClassDB::bind_method(D_METHOD("get_active_backend_name"), &DSContext::get_active_backend_name);
	ClassDB::bind_method(D_METHOD("is_gpu_decompression_available"), &DSContext::is_gpu_decompression_available);
	ClassDB::bind_method(D_METHOD("is_gpu_decompression_enabled"), &DSContext::is_gpu_decompression_enabled);
	ClassDB::bind_method(D_METHOD("set_prefer_gpu", "prefer_gpu"), &DSContext::set_prefer_gpu);
	ClassDB::bind_method(D_METHOD("get_prefer_gpu"), &DSContext::get_prefer_gpu);
	ClassDB::bind_method(D_METHOD("set_codec_route", "format", "route"), &DSContext::set_codec_route);
	ClassDB::bind_method(D_METHOD("get_codec_route", "format"), &DSContext::get_codec_route);
	ClassDB::bind_method(D_METHOD("clear_codec_route", "format"), &DSContext::clear_codec_route);
	ClassDB::bind_method(D_METHOD("clear_codec_routes"), &DSContext::clear_codec_routes);
	ClassDB::bind_method(D_METHOD("get_effective_codec_route", "format"), &DSContext::get_effective_codec_route);
	ClassDB::bind_method(D_METHOD("get_gpu_decompression_support_tier"), &DSContext::get_gpu_decompression_support_tier);
	ClassDB::bind_method(D_METHOD("get_zstd_support_tier"), &DSContext::get_zstd_support_tier);
	ClassDB::bind_method(D_METHOD("get_compression_support_tier", "format"), &DSContext::get_compression_support_tier);
	ClassDB::bind_method(D_METHOD("is_gpu_decompression_enabled_for", "format"), &DSContext::is_gpu_decompression_enabled_for);
	ClassDB::bind_method(D_METHOD("get_gpu_decompression_queue_type"), &DSContext::get_gpu_decompression_queue_type);
	ClassDB::bind_method(D_METHOD("is_gpu_decompression_optimized"), &DSContext::is_gpu_decompression_optimized);
	ClassDB::bind_method(D_METHOD("get_gpu_adapter_info"), &DSContext::get_gpu_adapter_info);
	ClassDB::bind_method(D_METHOD("get_vram_budget_info"), &DSContext::get_vram_budget_info);
	ClassDB::bind_method(D_METHOD("is_integrated_gpu"), &DSContext::is_integrated_gpu);
	ClassDB::bind_method(D_METHOD("is_uma"), &DSContext::is_uma);
	ClassDB::bind_method(D_METHOD("get_capability_report"), &DSContext::get_capability_report);
	ClassDB::bind_method(D_METHOD("start_codec_benchmark", "options"), &DSContext::start_codec_benchmark, DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("poll_codec_benchmark", "job_id"), &DSContext::poll_codec_benchmark);
	ClassDB::bind_method(D_METHOD("cancel_codec_benchmark", "job_id"), &DSContext::cancel_codec_benchmark);
	ClassDB::bind_method(D_METHOD("get_startup_timings"), &DSContext::get_startup_timings);
	ClassDB::bind_method(D_METHOD("get_runtime_info"), &DSContext::get_runtime_info);
	ClassDB::bind_method(D_METHOD("is_current_drive_supported"), &DSContext::is_current_drive_supported);
	ClassDB::bind_method(D_METHOD("is_path_supported", "path"), &DSContext::is_path_supported);
	ClassDB::bind_method(D_METHOD("get_drive_info", "path"), &DSContext::get_drive_info, DEFVAL("res://"));
	ClassDB::bind_method(D_METHOD("initialize_ds"), &DSContext::initialize_ds);
	ClassDB::bind_method(D_METHOD("initialize_ds_for_path", "path"), &DSContext::initialize_ds_for_path);
	ClassDB::bind_method(D_METHOD("shutdown_ds"), &DSContext::shutdown_ds);

	ClassDB::bind_method(D_METHOD("enqueue_request", "request", "from_stream"), &DSContext::enqueue_request, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_pending_request_count"), &DSContext::get_pending_request_count);
	ClassDB::bind_method(D_METHOD("flush_batch"), &DSContext::flush_batch);
	ClassDB::bind_method(D_METHOD("flush_batch_async"), &DSContext::flush_batch_async);
	ClassDB::bind_method(D_METHOD("flush_stream_async"), &DSContext::flush_stream_async);
	ClassDB::bind_method(D_METHOD("has_stream_pending"), &DSContext::has_stream_pending);
	ClassDB::bind_method(D_METHOD("has_stream_gpu_pending"), &DSContext::has_stream_gpu_pending);
	ClassDB::bind_method(D_METHOD("get_stream_pending_count"), &DSContext::get_stream_pending_count);
	ClassDB::bind_method(D_METHOD("tick_stream", "delta", "streaming_active"), &DSContext::tick_stream, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_stream_slice_stats"), &DSContext::get_stream_slice_stats);
	ClassDB::bind_method(D_METHOD("get_stream_pressure_label"), &DSContext::get_stream_pressure_label);
	ClassDB::bind_method(D_METHOD("get_stream_slice_ema_ms"), &DSContext::get_stream_slice_ema_ms);
	ClassDB::bind_method(D_METHOD("set_stream_slice_debug", "enabled"), &DSContext::set_stream_slice_debug);
	ClassDB::bind_method(D_METHOD("is_stream_slice_debug"), &DSContext::is_stream_slice_debug);
	ClassDB::bind_method(D_METHOD("set_stream_pacing_config", "config"), &DSContext::set_stream_pacing_config);
	ClassDB::bind_method(D_METHOD("get_stream_pacing_config"), &DSContext::get_stream_pacing_config);
	ClassDB::bind_method(D_METHOD("set_stream_background_pacing", "enabled"), &DSContext::set_stream_background_pacing);
	ClassDB::bind_method(D_METHOD("is_stream_background_pacing"), &DSContext::is_stream_background_pacing);
	ClassDB::bind_method(D_METHOD("reset_stream_slice_stats"), &DSContext::reset_stream_slice_stats);
	ClassDB::bind_method(D_METHOD("queue_scene_prep", "scene_tag", "paths", "chunk_size", "prefer_gpu", "max_chunk_bytes", "paced_cpu", "scene_path"), &DSContext::queue_scene_prep, DEFVAL(String()));
	ClassDB::bind_method(D_METHOD("take_completed_scene_preps"), &DSContext::take_completed_scene_preps);
	ClassDB::bind_method(D_METHOD("cancel_scene_prep", "scene_tag"), &DSContext::cancel_scene_prep);
	ClassDB::bind_method(D_METHOD("prewarm_async", "paths"), &DSContext::prewarm_async);
	ClassDB::bind_method(D_METHOD("is_prewarm_complete", "tag"), &DSContext::is_prewarm_complete);
	ClassDB::bind_method(D_METHOD("get_prewarm_progress", "tag"), &DSContext::get_prewarm_progress);
	ClassDB::bind_method(D_METHOD("set_prewarm_total", "tag", "total"), &DSContext::set_prewarm_total);
	ClassDB::bind_method(D_METHOD("count_stream_terminal_failure", "tag"), &DSContext::count_stream_terminal_failure);
	ClassDB::bind_method(D_METHOD("cancel_prewarm", "tag"), &DSContext::cancel_prewarm);
	ClassDB::bind_method(D_METHOD("is_tag_cancelled", "tag"), &DSContext::is_tag_cancelled);
	ClassDB::bind_method(D_METHOD("is_batch_complete"), &DSContext::is_batch_complete);
	ClassDB::bind_method(D_METHOD("has_pending_results"), &DSContext::has_pending_results);
	ClassDB::bind_method(D_METHOD("has_harvestable_results"), &DSContext::has_harvestable_results);
	ClassDB::bind_method(D_METHOD("collect_completed_results"), &DSContext::collect_completed_results);
	ClassDB::bind_method(D_METHOD("get_completion_fence"), &DSContext::get_completion_fence);
	ClassDB::bind_method(D_METHOD("wait_for_completion", "timeout_msec"), &DSContext::wait_for_completion);
	ClassDB::bind_method(D_METHOD("wait_for_priority_completion", "priority", "timeout_msec"), &DSContext::wait_for_priority_completion);
	ClassDB::bind_method(D_METHOD("cancel_requests_with_tag", "tag"), &DSContext::cancel_requests_with_tag);
	ClassDB::bind_method(D_METHOD("create_destination_texture", "format", "view"), &DSContext::create_destination_texture, DEFVAL(Ref<RDTextureView>()));
	ClassDB::bind_method(D_METHOD("get_async_batches_submitted"), &DSContext::get_async_batches_submitted);
	ClassDB::bind_method(D_METHOD("get_in_flight_async_batch_count"), &DSContext::get_in_flight_async_batch_count);
	ClassDB::bind_method(D_METHOD("get_request_execution_report", "request"), &DSContext::get_request_execution_report);
	ClassDB::bind_method(D_METHOD("get_actual_destination_type", "request"), &DSContext::get_actual_destination_type);
	ClassDB::bind_method(D_METHOD("get_actual_backend", "request"), &DSContext::get_actual_backend);
	ClassDB::bind_method(D_METHOD("was_gpu_decompression_used", "request"), &DSContext::was_gpu_decompression_used);

	ClassDB::bind_method(D_METHOD("set_staging_buffer_size_mb", "size_mb"), &DSContext::set_staging_buffer_size_mb);
	ClassDB::bind_method(D_METHOD("get_staging_buffer_size_mb"), &DSContext::get_staging_buffer_size_mb);

	ClassDB::bind_method(D_METHOD("set_disable_gpu_decompression", "disable"), &DSContext::set_disable_gpu_decompression);
	ClassDB::bind_method(D_METHOD("get_disable_gpu_decompression"), &DSContext::get_disable_gpu_decompression);

	ClassDB::bind_method(D_METHOD("set_disable_gpu_decompression_metacommand", "disable"), &DSContext::set_disable_gpu_decompression_metacommand);
	ClassDB::bind_method(D_METHOD("get_disable_gpu_decompression_metacommand"), &DSContext::get_disable_gpu_decompression_metacommand);

	ClassDB::bind_method(D_METHOD("set_force_disable_bypass_io", "disable"), &DSContext::set_force_disable_bypass_io);
	ClassDB::bind_method(D_METHOD("get_force_disable_bypass_io"), &DSContext::get_force_disable_bypass_io);

	ClassDB::bind_method(D_METHOD("set_force_software_fallback", "force"), &DSContext::set_force_software_fallback);
	ClassDB::bind_method(D_METHOD("get_force_software_fallback"), &DSContext::get_force_software_fallback);

	ClassDB::bind_method(D_METHOD("set_auto_tune_for_integrated_gpu", "enable"), &DSContext::set_auto_tune_for_integrated_gpu);
	ClassDB::bind_method(D_METHOD("get_auto_tune_for_integrated_gpu"), &DSContext::get_auto_tune_for_integrated_gpu);

	ClassDB::bind_method(D_METHOD("set_auto_tune_for_low_vram_gpu", "enable"), &DSContext::set_auto_tune_for_low_vram_gpu);
	ClassDB::bind_method(D_METHOD("get_auto_tune_for_low_vram_gpu"), &DSContext::get_auto_tune_for_low_vram_gpu);

	ClassDB::bind_method(D_METHOD("set_queue_capacity", "capacity"), &DSContext::set_queue_capacity);
	ClassDB::bind_method(D_METHOD("get_queue_capacity"), &DSContext::get_queue_capacity);

	ClassDB::bind_method(D_METHOD("set_max_cpu_threads", "threads"), &DSContext::set_max_cpu_threads);
	ClassDB::bind_method(D_METHOD("get_max_cpu_threads"), &DSContext::get_max_cpu_threads);

	ClassDB::bind_method(D_METHOD("reset_runtime_overrides"), &DSContext::reset_runtime_overrides);

	ADD_PROPERTY(PropertyInfo(Variant::INT, "staging_buffer_size_mb"), "set_staging_buffer_size_mb", "get_staging_buffer_size_mb");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "disable_gpu_decompression"), "set_disable_gpu_decompression", "get_disable_gpu_decompression");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "disable_gpu_decompression_metacommand"), "set_disable_gpu_decompression_metacommand", "get_disable_gpu_decompression_metacommand");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "force_disable_bypass_io"), "set_force_disable_bypass_io", "get_force_disable_bypass_io");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "force_software_fallback"), "set_force_software_fallback", "get_force_software_fallback");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "auto_tune_for_integrated_gpu"), "set_auto_tune_for_integrated_gpu", "get_auto_tune_for_integrated_gpu");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "auto_tune_for_low_vram_gpu"), "set_auto_tune_for_low_vram_gpu", "get_auto_tune_for_low_vram_gpu");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "queue_capacity"), "set_queue_capacity", "get_queue_capacity");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_cpu_threads", PROPERTY_HINT_RANGE, "0,32,1"), "set_max_cpu_threads", "get_max_cpu_threads");

	BIND_ENUM_CONSTANT(INIT_STATUS_UNINITIALIZED);
	BIND_ENUM_CONSTANT(INIT_STATUS_DIRECTSTORAGE_D3D12);
	BIND_ENUM_CONSTANT(INIT_STATUS_SOFTWARE_FALLBACK);
	BIND_ENUM_CONSTANT(INIT_STATUS_FAILED);

	BIND_ENUM_CONSTANT(CODEC_ROUTE_DEFAULT);
	BIND_ENUM_CONSTANT(CODEC_ROUTE_GPU);
	BIND_ENUM_CONSTANT(CODEC_ROUTE_CPU);

	ADD_SIGNAL(MethodInfo("batch_completed",
		PropertyInfo(Variant::INT, "fence_value"),
		PropertyInfo(Variant::INT, "completed_count")));
	ADD_SIGNAL(MethodInfo("batch_failed",
		PropertyInfo(Variant::INT, "error_code"),
		PropertyInfo(Variant::STRING, "error_message")));
}

} // namespace godot
