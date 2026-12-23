// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_RESOURCE_FORMAT_LOADER_H
#define DS_RESOURCE_FORMAT_LOADER_H

#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/resource_format_loader.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <functional>
#include <mutex>
#include <vector>

namespace godot {

class DSContext;
class DSPkg;

class DSResourceFormatLoader : public ResourceFormatLoader {
	GDCLASS(DSResourceFormatLoader, ResourceFormatLoader);

	// Thread affinity & GPU Direct alignment:
	// - Direct GPU decompression (DESTINATION_GPU_TEXTURE via DirectStorage)
	//   requires the render thread because RenderingDevice::get_driver_resource()
	//   and free_rid() assert is_on_render_thread(). Off-render-thread callers
	//   (main thread, ResourceLoader worker threads / p_use_sub_threads) cleanly
	//   fall back to memory destination + CPU GDeflate + ImageTexture without
	//   asserting or spamming D3D12 mapping errors.
	// - On the render thread with D3D12, the loader creates a Texture2DRD via
	//   RenderingDevice::texture_create() and submits a GPU texture destination
	//   request through DSContext.
	// - v2 textures carry D3D12 footprint alignment (256-byte row pitch,
	//   512-byte placement); the GPU path uploads padded footprints directly,
	//   while the CPU fallback unpads via DSTex::get_mip_layout().
private:
	mutable std::mutex archive_mutex;
	mutable String cached_archive_path;
	mutable Ref<DSPkg> cached_dspkg;
	// Identity of the file the cached TOC was parsed from. A replaced archive
	// must be re-read instead of serving the previous entries.
	mutable uint64_t cached_archive_size = 0;
	mutable uint64_t cached_archive_write_time = 0;

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only observations of the failed-GPU-upload cleanup (see the public
	// accessors below). Mutable because _load_texture_payload is const.
	mutable RID debug_last_failed_gpu_rid;
	mutable bool debug_last_failed_gpu_rid_in_flight = false;
	// Opt-in capture of decoded layered CPU buffers for headless pixel checks:
	// Texture2DArray::get_layer_data() returns null under the dummy renderer.
	// Disabled by default so normal loads do not retain extra copies.
	mutable std::mutex debug_layered_capture_mutex;
	mutable bool debug_capture_layered_bytes = false;
	mutable std::vector<PackedByteArray> debug_last_layered_bytes;
	// Test-only parking hook, called immediately before each archive I/O site so a
	// test can park a worker there and ask another thread whether archive_mutex is
	// free. The invariant it proves: no kernel I/O runs under the lock that lookups
	// need. Installed and cleared with no worker running. Never bound to GDScript.
	// The int argument is an ArchiveIoSite, declared in the public block below.
	std::function<void(int)> debug_archive_io_hook;
#endif

	// Logical res:// path of the currently configured dsgd_extension/archive_name.
	// Read live so a runtime rename is observed by every archive probe.
	String _configured_archive_logical() const;
	String _resolve_archive_path(const String &p_logical_path) const;
	Ref<DSPkg> _get_or_open_archive(const String &p_archive_path) const;
	// Opens p_archive_path into a caller-owned instance. Never reads or writes
	// the shared cached_dspkg: the resource system must not hand out a mutable
	// handle into the loader's archive view, because a failed DSPkg::open()
	// clears the entry tables and would break every in-archive load for the
	// rest of the process.
	Ref<DSPkg> _open_archive_instance(const String &p_archive_path) const;
	// Size and whole-second write time of the file a TOC is parsed from, read with
	// no lock held. Identity, not membership: the cached members it is compared
	// against are only safe to touch under archive_mutex, so they are passed in.
	struct ArchiveIdentity {
		bool valid = false;
		uint64_t size = 0;
		uint64_t write_time = 0;
	};
	ArchiveIdentity _probe_archive_identity(const String &p_path) const;
	bool _cached_archive_is_current(const String &p_path, uint64_t p_size, uint64_t p_write_time) const;
	bool _is_texture_archive_entry(const String &p_path) const;

	// Initializes the DirectStorage context for a load, without ever waiting for a
	// device acquisition the calling thread cannot serve. Main-thread and
	// render-thread callers initialize inline; a background caller posts one
	// deferred initialization for the main thread and returns true so the load
	// takes the CPU path instead of publishing the software fallback.
	bool _maybe_initialize_context(DSContext *p_ctx) const;

	// Shared GPU source gate for 2D and layered loads. `is_physical_source`
	// rejects PCK-embedded sources; `use_sub_threads` preserves the caller's
	// thread contract. `ok()` is source-only; other GPU gates are checked
	// separately by each loader.
	struct GpuSourceGate {
		bool is_physical_source = true;
		bool use_sub_threads = false;
		bool ok() const { return is_physical_source && !use_sub_threads; }
	};
	static GpuSourceGate _check_gpu_source(const String &p_file_path, bool p_use_sub_threads);

	Variant _load_texture_payload(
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
			bool p_as_image_texture = false,
			uint32_t p_logical_width = 0,
			uint32_t p_logical_height = 0,
			uint32_t p_array_layers = 1,
			bool p_is_layered = false,
			bool p_gdeflate_prevalidated = false,
			bool p_zstd_prevalidated = false) const;

	// Layered (2D_ARRAY) variant. Kept separate so the mature 2D path above
	// stays byte-for-byte unchanged for standard textures.
	Variant _load_layered_texture_payload(
			const String &p_file_path,
			uint64_t p_offset,
			uint64_t p_compressed_size,
			uint64_t p_original_size,
			uint32_t p_width,
			uint32_t p_height,
			uint32_t p_pixel_format,
			uint32_t p_array_layers,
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
			bool p_gdeflate_prevalidated = false,
			bool p_prewarmed_at_entry = false,
			bool p_pending_at_entry = false,
			bool p_zstd_prevalidated = false) const;

protected:
	static void _bind_methods();

public:
	DSResourceFormatLoader();
	~DSResourceFormatLoader();

	virtual PackedStringArray _get_recognized_extensions() const override;
	virtual bool _recognize_path(const String &p_path, const StringName &p_type) const override;
	virtual bool _handles_type(const StringName &p_type) const override;
	virtual String _get_resource_type(const String &p_path) const override;
	virtual bool _exists(const String &p_path) const override;
	virtual Variant _load(const String &p_path, const String &p_original_path, bool p_use_sub_threads, int32_t p_cache_mode) const override;

#if defined(DEBUG_ENABLED) || defined(DEV_ENABLED)
	// Test-only seams, deliberately NEVER bound to GDScript: run the lazy-init
	// decision on the calling thread, and run a pending deferred initialization
	// synchronously (what the main thread does when it drains the call).
	bool _debug_loader_init_decision_for_testing() const;
	void _debug_run_pending_loader_init_for_testing();

	// Which device RID the failed-GPU-upload cleanup handed to the release path,
	// and whether the backend still reported it in flight at that instant.
	RID _debug_last_failed_gpu_rid_for_testing() const;
	bool _debug_last_failed_gpu_rid_was_in_flight_for_testing() const;
	void _debug_set_layered_capture_for_testing(bool p_enabled) const;
	PackedByteArray _debug_layered_bytes_for_testing(int p_layer) const;

	// Which archive I/O site the parking hook reports.
	enum ArchiveIoSite {
		ARCHIVE_IO_PROBE = 0, // size + mtime of the archive file (per lookup)
		ARCHIVE_IO_OPEN = 1,  // TOC read and decrypt (DSPkg::open)
	};
	void _debug_set_archive_io_hook_for_testing(const std::function<void(int)> &p_hook);
	// True when archive_mutex is free, i.e. the caller is not inside the loader's
	// critical section. try_lock only probes: it releases at once. A spurious
	// try_lock failure reads as "held", so this oracle can produce a false red but
	// never a false green.
	bool _debug_archive_mutex_is_free_for_testing() const;
#endif
};

} // namespace godot

#endif // DS_RESOURCE_FORMAT_LOADER_H
